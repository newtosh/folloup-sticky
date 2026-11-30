// Static DMA bounce buffer for SD sector transfers.
//
// FATFS keeps its window / per-file buffers in PSRAM (CONFIG_FATFS_ALLOC_PREFER_EXTRAM) and the
// ESP32-S3 SDMMC DMA cannot reach PSRAM. For such buffers ESP-IDF's sdmmc_read_sectors /
// sdmmc_write_sectors (components/sdmmc/sdmmc_cmd.c) heap_caps_malloc(512, MALLOC_CAP_DMA) a
// bounce buffer on every call, which fails with ESP_ERR_NO_MEM once Wi-Fi, lwIP and mbedTLS have
// used up internal RAM ("sdmmc_read_sectors: not enough mem, err=0x101").
//
// The linker wraps both functions (-Wl,--wrap, see CMakeLists.txt). Buffers the SDMMC DMA can use
// directly go straight through; anything else is copied through one static, DMA-capable internal
// buffer reserved in .bss, so an SD transfer never needs a heap allocation.

#include <cstdint>
#include <cstring>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdmmc_cmd.h"

extern "C" {
esp_err_t __real_sdmmc_read_sectors(sdmmc_card_t* card, void* dst, size_t start_sector,
                                    size_t sector_count);
esp_err_t __real_sdmmc_write_sectors(sdmmc_card_t* card, const void* src, size_t start_sector,
                                     size_t sector_count);
esp_err_t __wrap_sdmmc_read_sectors(sdmmc_card_t* card, void* dst, size_t start_sector,
                                    size_t sector_count);
esp_err_t __wrap_sdmmc_write_sectors(sdmmc_card_t* card, const void* src, size_t start_sector,
                                     size_t sector_count);
}

namespace {

constexpr const char* kTag = "SdDmaBounce";
constexpr size_t kBounceBytes = 2048;  // 4 x 512-byte SD sectors

// DMA_ATTR places this in internal, DMA-capable DRAM. 64-byte alignment covers any cache line.
DMA_ATTR __attribute__((aligned(64))) uint8_t s_bounce[kBounceBytes];
StaticSemaphore_t s_mutex_storage;
SemaphoreHandle_t s_mutex = nullptr;
portMUX_TYPE s_init_lock = portMUX_INITIALIZER_UNLOCKED;
uint32_t s_bounced_calls = 0;

SemaphoreHandle_t Mutex()
{
    if (s_mutex == nullptr) {
        // xSemaphoreCreateMutexStatic doesn't allocate; the critical section only makes the
        // one-time init race-free.
        portENTER_CRITICAL(&s_init_lock);
        if (s_mutex == nullptr) {
            s_mutex = xSemaphoreCreateMutexStatic(&s_mutex_storage);
        }
        portEXIT_CRITICAL(&s_init_lock);
    }
    return s_mutex;
}

bool DirectDmaOk(const sdmmc_card_t* card, const void* buf, size_t sector_count)
{
    if (card->host.check_buffer_alignment == nullptr) {
        return false;
    }
    return esp_ptr_dma_capable(buf) && !esp_ptr_external_ram(buf) &&
           card->host.check_buffer_alignment(card->host.slot, buf,
                                             card->csd.sector_size * sector_count);
}

size_t SectorsPerChunk(const sdmmc_card_t* card)
{
    const size_t sector_size = card->csd.sector_size;
    if (sector_size == 0 || sector_size > kBounceBytes) {
        return 0;
    }
    return kBounceBytes / sector_size;
}

void NoteBounce()
{
    ++s_bounced_calls;
    if (s_bounced_calls == 1) {
        ESP_LOGI(kTag, "Using static %u-byte DMA bounce buffer at %p for SD transfers",
                 static_cast<unsigned>(kBounceBytes), s_bounce);
    }
}

}  // namespace

extern "C" esp_err_t __wrap_sdmmc_read_sectors(sdmmc_card_t* card, void* dst, size_t start_sector,
                                               size_t sector_count)
{
    if (card == nullptr || dst == nullptr || sector_count == 0 || DirectDmaOk(card, dst, sector_count)) {
        return __real_sdmmc_read_sectors(card, dst, start_sector, sector_count);
    }
    const size_t per_chunk = SectorsPerChunk(card);
    if (per_chunk == 0) {
        return __real_sdmmc_read_sectors(card, dst, start_sector, sector_count);
    }
    const size_t sector_size = card->csd.sector_size;
    auto* out = static_cast<uint8_t*>(dst);
    esp_err_t err = ESP_OK;
    xSemaphoreTake(Mutex(), portMAX_DELAY);
    NoteBounce();
    for (size_t done = 0; done < sector_count && err == ESP_OK;) {
        const size_t n = (sector_count - done) < per_chunk ? (sector_count - done) : per_chunk;
        err = __real_sdmmc_read_sectors(card, s_bounce, start_sector + done, n);
        if (err == ESP_OK) {
            memcpy(out + done * sector_size, s_bounce, n * sector_size);
        }
        done += n;
    }
    xSemaphoreGive(Mutex());
    return err;
}

extern "C" esp_err_t __wrap_sdmmc_write_sectors(sdmmc_card_t* card, const void* src,
                                                size_t start_sector, size_t sector_count)
{
    if (card == nullptr || src == nullptr || sector_count == 0 || DirectDmaOk(card, src, sector_count)) {
        return __real_sdmmc_write_sectors(card, src, start_sector, sector_count);
    }
    const size_t per_chunk = SectorsPerChunk(card);
    if (per_chunk == 0) {
        return __real_sdmmc_write_sectors(card, src, start_sector, sector_count);
    }
    const size_t sector_size = card->csd.sector_size;
    const auto* in = static_cast<const uint8_t*>(src);
    esp_err_t err = ESP_OK;
    xSemaphoreTake(Mutex(), portMAX_DELAY);
    NoteBounce();
    for (size_t done = 0; done < sector_count && err == ESP_OK;) {
        const size_t n = (sector_count - done) < per_chunk ? (sector_count - done) : per_chunk;
        memcpy(s_bounce, in + done * sector_size, n * sector_size);
        err = __real_sdmmc_write_sectors(card, s_bounce, start_sector + done, n);
        done += n;
    }
    xSemaphoreGive(Mutex());
    return err;
}
