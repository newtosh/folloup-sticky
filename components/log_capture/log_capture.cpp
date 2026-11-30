#include "log_capture.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "log_ring.h"
#include "portal_net.h"

#include "esp_cpu.h"
#include "esp_cpu_utils.h"
#include "esp_debug_helpers.h"
#include "esp_private/panic_internal.h"
#include "xtensa_context.h"

extern "C" void __real_esp_system_abort(const char* details) __attribute__((noreturn));
extern "C" void __wrap_esp_system_abort(const char* details) __attribute__((noreturn));
extern "C" void __real_esp_panic_handler(panic_info_t* info);
extern "C" void __wrap_esp_panic_handler(panic_info_t* info);

namespace log_capture {
namespace {

constexpr const char* kTag = "LogCapture";
constexpr uint32_t kRingSize = 64 * 1024;  // PSRAM
constexpr uint32_t kSlotCount = 4;          // Concurrent formatters (one per logging task at once)
constexpr uint32_t kSlotSize = 384;         // PSRAM; longer lines are truncated in the capture only
constexpr int32_t kLockTimeoutCycles = 50000;  // ~0.2 ms at 240 MHz; drop rather than wait longer
constexpr size_t kChunk = 512;              // Ring bytes copied per lock hold for /api/logs

// The tail lives in RTC slow memory (CONFIG_ESP32S3_RTCDATA_IN_FAST_MEM is off), not DIRAM.
RTC_NOINIT_ATTR lc_tail_t s_tail;

// Internal DRAM: a few words only.
DRAM_ATTR portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
lc_ring_t s_ring = {};
char* s_slots = nullptr;
std::atomic<uint32_t> s_slot_busy{0};
std::atomic<uint32_t> s_dropped{0};
vprintf_like_t s_prev_vprintf = nullptr;
char* s_previous = nullptr;  // PSRAM copy of the previous boot's tail
uint32_t s_previous_len = 0;
uint32_t s_previous_seq = 0;
bool s_previous_valid = false;
esp_reset_reason_t s_reset_reason = ESP_RST_UNKNOWN;

uint32_t IRAM_ATTR Crc(uint32_t crc, const uint8_t* buf, uint32_t len)
{
    return esp_rom_crc32_le(crc, buf, len);  // ROM: safe with the cache disabled
}

const char* ResetReasonName(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON: return "POWERON";
    case ESP_RST_EXT: return "EXT";
    case ESP_RST_SW: return "SW";
    case ESP_RST_PANIC: return "PANIC";
    case ESP_RST_INT_WDT: return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT: return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_SDIO: return "SDIO";
    case ESP_RST_USB: return "USB";
    case ESP_RST_JTAG: return "JTAG";
    case ESP_RST_EFUSE: return "EFUSE";
    case ESP_RST_PWR_GLITCH: return "PWR_GLITCH";
    case ESP_RST_CPU_LOCKUP: return "CPU_LOCKUP";
    default: return "UNKNOWN";
    }
}

// Writers never block for long: if the lock is held (e.g. by a core stopped mid-panic) the
// bytes are dropped and counted.
void IRAM_ATTR TailAppend(const char* data, uint32_t len)
{
    if (portTRY_ENTER_CRITICAL_SAFE(&s_lock, kLockTimeoutCycles) != pdPASS) {
        s_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    lc_tail_write(&s_tail, data, len, Crc);
    portEXIT_CRITICAL_SAFE(&s_lock);
}

// ROM printf channel 2: catches esp_rom_printf / ESP_EARLY_LOG / ESP_DRAM_LOG output such as
// "ESP_ERROR_CHECK failed: ..." and task-watchdog reports. Runs in any context, cache may be off.
void IRAM_ATTR RomPutc(char c)
{
    TailAppend(&c, 1);
}

int ClaimSlot()
{
    uint32_t busy = s_slot_busy.load(std::memory_order_relaxed);
    for (;;) {
        int free_slot = -1;
        for (uint32_t i = 0; i < kSlotCount; ++i) {
            if ((busy & (1u << i)) == 0) {
                free_slot = static_cast<int>(i);
                break;
            }
        }
        if (free_slot < 0) {
            return -1;
        }
        if (s_slot_busy.compare_exchange_weak(busy, busy | (1u << free_slot),
                                              std::memory_order_acquire,
                                              std::memory_order_relaxed)) {
            return free_slot;
        }
    }
}

void ReleaseSlot(int slot)
{
    s_slot_busy.fetch_and(~(1u << slot), std::memory_order_release);
}

// esp_log vprintf hook. Must not log, allocate, or block. ISR callers pass straight through.
int Tee(const char* format, va_list args)
{
    if (s_slots != nullptr && !xPortInIsrContext()) {
        const int slot = ClaimSlot();
        if (slot >= 0) {
            char* line = s_slots + slot * kSlotSize;
            va_list copy;
            va_copy(copy, args);
            int n = std::vsnprintf(line, kSlotSize, format, copy);
            va_end(copy);
            if (n > 0) {
                uint32_t len = static_cast<uint32_t>(n);
                if (len >= kSlotSize) {
                    len = kSlotSize - 1;
                    line[len - 1] = '\n';
                }
                if (portTRY_ENTER_CRITICAL(&s_lock, kLockTimeoutCycles) == pdPASS) {
                    lc_ring_write(&s_ring, line, len);
                    lc_tail_write(&s_tail, line, len, Crc);
                    portEXIT_CRITICAL(&s_lock);
                } else {
                    s_dropped.fetch_add(1, std::memory_order_relaxed);
                }
            }
            ReleaseSlot(slot);
        } else {
            s_dropped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return s_prev_vprintf != nullptr ? s_prev_vprintf(format, args) : std::vprintf(format, args);
}

bool QueryFlag(httpd_req_t* req, const char* key, char* value, size_t value_len)
{
    char query[64];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return false;
    }
    return httpd_query_key_value(query, key, value, value_len) == ESP_OK;
}

esp_err_t BeginText(httpd_req_t* req, const char* filename)
{
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    char flag[4];
    if (QueryFlag(req, "download", flag, sizeof(flag))) {
        httpd_resp_set_hdr(req, "Content-Disposition", filename);
    }
    return ESP_OK;
}

// /api/logs responses are assembled in one PSRAM buffer, [header][log bytes], and sent with a
// Content-Length through httpd_resp_send, which goes out via the session's robust sender
// (portal_net: MSS-sized non-blocking writes, bounded waits, reset on failure). Formatting
// straight into PSRAM keeps both internal RAM and the 4 KB httpd stack out of it.
constexpr size_t kHeaderMax = 768;

size_t AppendF(char* buf, size_t at, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
size_t AppendF(char* buf, size_t at, const char* fmt, ...)
{
    if (at >= kHeaderMax - 1) {
        return at;
    }
    va_list args;
    va_start(args, fmt);
    const int n = std::vsnprintf(buf + at, kHeaderMax - at, fmt, args);
    va_end(args);
    if (n < 0) {
        return at;
    }
    return (at + static_cast<size_t>(n) < kHeaderMax) ? at + n : kHeaderMax - 1;
}

size_t AppendHeap(char* buf, size_t at)
{
    at = AppendF(buf, at, "# heap: ");
    if (at < kHeaderMax - 1) {
        const int n = portal_net::FormatHeap(buf + at, kHeaderMax - at);
        if (n > 0) {
            at = (at + static_cast<size_t>(n) < kHeaderMax) ? at + n : kHeaderMax - 1;
        }
    }
    return AppendF(buf, at, "\n");
}

// buf holds the header at [0, header_len) and the body at [kHeaderMax, kHeaderMax + body_len).
esp_err_t SendAssembled(httpd_req_t* req, const char* what, char* buf, size_t header_len,
                        size_t body_len)
{
    if (body_len > 0) {
        std::memmove(buf + header_len, buf + kHeaderMax, body_len);
    }
    const esp_err_t err = httpd_resp_send(req, buf, static_cast<ssize_t>(header_len + body_len));
    ESP_LOGI(kTag, "Served %s bytes=%u (header %u + log %u) send=%s", what,
             static_cast<unsigned>(header_len + body_len), static_cast<unsigned>(header_len),
             static_cast<unsigned>(body_len), esp_err_to_name(err));
    return err == ESP_OK ? ESP_OK : ESP_FAIL;  // ESP_FAIL makes httpd close the socket
}

esp_err_t SendNoMemory(httpd_req_t* req, const char* what)
{
    static const char kNoMem[] =
        "# folloup log: no PSRAM for a response buffer right now; retry, or use ?tail=4096\n";
    const esp_err_t err = httpd_resp_send(req, kNoMem, sizeof(kNoMem) - 1);
    ESP_LOGW(kTag, "Served %s without log data (PSRAM alloc failed) send=%s", what,
             esp_err_to_name(err));
    return err == ESP_OK ? ESP_OK : ESP_FAIL;
}

esp_err_t HandleLogs(httpd_req_t* req)
{
    BeginText(req, "attachment; filename=\"folloup-log.txt\"");

    uint32_t pos = 0;
    uint32_t end = 0;
    portENTER_CRITICAL(&s_lock);
    end = s_ring.total;
    pos = lc_ring_oldest(&s_ring);
    portEXIT_CRITICAL(&s_lock);

    char value[12];
    if (QueryFlag(req, "tail", value, sizeof(value))) {
        const unsigned long tail = std::strtoul(value, nullptr, 10);
        if (tail > 0 && tail < end - pos) {
            pos = end - static_cast<uint32_t>(tail);
        }
    }
    const uint32_t want = s_ring.buf != nullptr ? end - pos : 0;

    char* buf = static_cast<char*>(
        heap_caps_malloc(kHeaderMax + want, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (buf == nullptr) {
        return SendNoMemory(req, "/api/logs");
    }
    // Snapshot the ring in small pieces so the log tee never waits long for the lock.
    uint32_t got = 0;
    while (got < want) {
        portENTER_CRITICAL(&s_lock);
        const uint32_t n = lc_ring_read(&s_ring, &pos, end, buf + kHeaderMax + got,
                                        (want - got < kChunk) ? want - got : kChunk);
        portEXIT_CRITICAL(&s_lock);
        if (n == 0) {
            break;
        }
        got += n;
    }

    size_t at = AppendF(buf, 0,
                        "# folloup log: boot_seq=%lu reset_reason=%s uptime_ms=%llu ring=%s "
                        "ring_size=%lu written=%lu dropped=%lu sending=%lu\n",
                        static_cast<unsigned long>(s_tail.boot_seq),
                        ResetReasonName(s_reset_reason),
                        static_cast<unsigned long long>(esp_timer_get_time() / 1000),
                        s_ring.buf != nullptr ? "psram" : "none",
                        static_cast<unsigned long>(s_ring.size), static_cast<unsigned long>(end),
                        static_cast<unsigned long>(s_dropped.load()),
                        static_cast<unsigned long>(got));
    at = AppendHeap(buf, at);
    if (s_ring.buf == nullptr) {
        at = AppendF(buf, at, "# no PSRAM ring this boot; see /api/logs/previous for the RTC tail\n");
    } else if (got == 0) {
        at = AppendF(buf, at, "# the ring is empty: nothing has been logged since boot\n");
    }
    const esp_err_t err = SendAssembled(req, "/api/logs", buf, at, got);
    heap_caps_free(buf);
    return err;
}

esp_err_t HandlePrevious(httpd_req_t* req)
{
    BeginText(req, "attachment; filename=\"folloup-log-previous.txt\"");
    const uint32_t body_len = s_previous != nullptr ? s_previous_len : 0;
    char* buf = static_cast<char*>(
        heap_caps_malloc(kHeaderMax + body_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (buf == nullptr) {
        return SendNoMemory(req, "/api/logs/previous");
    }
    if (body_len > 0) {
        std::memcpy(buf + kHeaderMax, s_previous, body_len);
    }
    size_t at = AppendF(buf, 0,
                        "# folloup previous boot: valid=%d previous_boot_seq=%lu this_boot_seq=%lu "
                        "reset_reason=%s (why the previous boot ended) tail_bytes=%lu\n"
                        "# RTC tail survives panic/WDT/software reset; not power loss, EN/reset "
                        "button, or esptool hard-reset. [panic]/[abort] lines carry reason, PC and "
                        "backtrace; the full register dump is not kept.\n",
                        s_previous_valid ? 1 : 0, static_cast<unsigned long>(s_previous_seq),
                        static_cast<unsigned long>(s_tail.boot_seq),
                        ResetReasonName(s_reset_reason), static_cast<unsigned long>(body_len));
    if (body_len == 0) {
        at = AppendF(buf, at,
                     "# no previous-boot tail kept (power-on boot, or the tail failed its CRC)\n");
    }
    const esp_err_t err = SendAssembled(req, "/api/logs/previous", buf, at, body_len);
    heap_caps_free(buf);
    return err;
}

}  // namespace

void Install()
{
    s_reset_reason = esp_reset_reason();
    // Count failed heap allocations from here on (shown in /api/logs and the portal heartbeat).
    portal_net::InstallAllocFailHook();

    const bool tail_valid = s_reset_reason != ESP_RST_POWERON && lc_tail_valid(&s_tail, Crc);
    uint32_t boot_seq = 1;
    if (tail_valid) {
        s_previous_valid = true;
        s_previous_seq = s_tail.boot_seq;
        boot_seq = s_tail.boot_seq + 1;
        s_previous = static_cast<char*>(heap_caps_malloc(LC_TAIL_SIZE, MALLOC_CAP_SPIRAM));
        if (s_previous != nullptr) {
            s_previous_len = lc_tail_copy(&s_tail, s_previous, LC_TAIL_SIZE);
        }
    }
    lc_tail_reset(&s_tail, boot_seq, Crc);

    char* ring = static_cast<char*>(heap_caps_malloc(kRingSize, MALLOC_CAP_SPIRAM));
    char* slots = static_cast<char*>(heap_caps_malloc(kSlotCount * kSlotSize, MALLOC_CAP_SPIRAM));
    if (ring == nullptr || slots == nullptr) {
        heap_caps_free(ring);  // Fall back: RTC tail via ROM printf only, no ring.
        heap_caps_free(slots);
        ring = nullptr;
        slots = nullptr;
    }
    lc_ring_init(&s_ring, ring, ring != nullptr ? kRingSize : 0);
    s_slots = slots;
    if (s_slots != nullptr) {
        s_prev_vprintf = esp_log_set_vprintf(Tee);
    }
    esp_rom_install_channel_putc(2, RomPutc);

    ESP_LOGI(kTag, "Log capture: ring=%lu B in PSRAM at %p, rtc_tail=%u B, boot_seq=%lu, reset_reason=%s",
             static_cast<unsigned long>(s_ring.size), ring, static_cast<unsigned>(LC_TAIL_SIZE),
             static_cast<unsigned long>(boot_seq), ResetReasonName(s_reset_reason));
    ESP_LOGI(kTag, "Previous boot tail: %s seq=%lu bytes=%lu",
             tail_valid ? "kept" : "none", static_cast<unsigned long>(s_previous_seq),
             static_cast<unsigned long>(s_previous_len));
}

void RegisterPortalRoutes(httpd_handle_t server)
{
    const httpd_uri_t logs = {
        .uri = "/api/logs",
        .method = HTTP_GET,
        .handler = HandleLogs,
        .user_ctx = nullptr,
    };
    const httpd_uri_t previous = {
        .uri = "/api/logs/previous",
        .method = HTTP_GET,
        .handler = HandlePrevious,
        .user_ctx = nullptr,
    };
    const esp_err_t a = httpd_register_uri_handler(server, &logs);
    const esp_err_t b = httpd_register_uri_handler(server, &previous);
    ESP_LOGI(kTag, "Portal log routes /api/logs=%s /api/logs/previous=%s", esp_err_to_name(a),
             esp_err_to_name(b));
}

}  // namespace log_capture

// abort() / esp_system_abort(): record the reason ("abort() was called at PC 0x... on core N")
// in the RTC tail before the panic handler prints it with panic_print_*, which bypasses both
// esp_log and ROM printf.
extern "C" void IRAM_ATTR __wrap_esp_system_abort(const char* details)
{
    log_capture::TailAppend(DRAM_STR("\n[abort] "), sizeof("\n[abort] ") - 1);
    if (details != nullptr) {
        uint32_t len = 0;
        while (len < 160 && details[len] != '\0') {
            ++len;
        }
        log_capture::TailAppend(details, len);
    }
    log_capture::TailAppend(DRAM_STR("\n"), sizeof("\n") - 1);
    __real_esp_system_abort(details);
}

namespace log_capture {
namespace {

void TailAppendStr(const char* str, uint32_t max)
{
    if (str == nullptr) {
        return;
    }
    uint32_t len = 0;
    while (len < max && str[len] != '\0') {
        ++len;
    }
    TailAppend(str, len);
}

void TailAppendHex(uint32_t value)
{
    char hex[11];
    hex[0] = '0';
    hex[1] = 'x';
    for (int i = 0; i < 8; ++i) {
        const uint32_t nibble = (value >> (28 - 4 * i)) & 0xf;
        hex[2 + i] = static_cast<char>(nibble < 10 ? '0' + nibble : 'a' + nibble - 10);
    }
    hex[10] = ' ';
    TailAppend(hex, sizeof(hex));
}

}  // namespace
}  // namespace log_capture

// Panic (exception, abort, watchdog-triggered panic): record reason, PC and a short backtrace in
// the RTC tail, then run the normal handler (which prints the full dump and reboots). Lives in
// flash like the real esp_panic_handler (CONFIG_ESP_PANIC_HANDLER_IRAM is off), so the cache is
// already usable here.
extern "C" void __wrap_esp_panic_handler(panic_info_t* info)
{
    using namespace log_capture;
    TailAppend("\n[panic] core=", sizeof("\n[panic] core=") - 1);
    const char core = static_cast<char>('0' + (info->core & 7));
    TailAppend(&core, 1);
    TailAppend(" reason=", sizeof(" reason=") - 1);
    TailAppendStr(info->reason, 64);
    TailAppend(" pc=", sizeof(" pc=") - 1);
    TailAppendHex(reinterpret_cast<uint32_t>(info->addr));
    TailAppend("\n[panic] backtrace: ", sizeof("\n[panic] backtrace: ") - 1);
    if (info->frame != nullptr) {
        const XtExcFrame* xt = static_cast<const XtExcFrame*>(info->frame);
        esp_backtrace_frame_t frame = {};
        frame.pc = xt->pc;
        frame.sp = xt->a1;
        frame.next_pc = xt->a0;
        frame.exc_frame = const_cast<XtExcFrame*>(xt);
        TailAppendHex(esp_cpu_process_stack_pc(frame.pc));
        for (int depth = 0; depth < 16 && frame.next_pc != 0 && esp_stack_ptr_is_sane(frame.sp);
             ++depth) {
            if (!esp_backtrace_get_next_frame(&frame)) {
                TailAppend("|<-CORRUPTED", sizeof("|<-CORRUPTED") - 1);
                break;
            }
            TailAppendHex(esp_cpu_process_stack_pc(frame.pc));
        }
    }
    TailAppend("\n", sizeof("\n") - 1);
    __real_esp_panic_handler(info);
}
