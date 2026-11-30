#ifdef ESP_PLATFORM
#include "esp_attr.h"
#define LC_TAIL_IRAM IRAM_ATTR
#endif

#include "log_ring.h"

#include <string.h>

void lc_ring_init(lc_ring_t* ring, char* buf, uint32_t size)
{
    ring->buf = buf;
    ring->size = size;
    ring->total = 0;
}

void lc_ring_write(lc_ring_t* ring, const char* data, uint32_t len)
{
    if (ring->buf == NULL || ring->size == 0 || len == 0) {
        return;
    }
    if (len > ring->size) {  // Only the newest size bytes can survive anyway.
        data += len - ring->size;
        ring->total += len - ring->size;
        len = ring->size;
    }
    const uint32_t at = ring->total % ring->size;
    const uint32_t first = (len < ring->size - at) ? len : ring->size - at;
    memcpy(ring->buf + at, data, first);
    if (len > first) {
        memcpy(ring->buf, data + first, len - first);
    }
    ring->total += len;
}

uint32_t lc_ring_oldest(const lc_ring_t* ring)
{
    return (ring->total > ring->size) ? ring->total - ring->size : 0;
}

uint32_t lc_ring_read(const lc_ring_t* ring, uint32_t* pos, uint32_t end, char* out, uint32_t max)
{
    if (ring->buf == NULL || ring->size == 0) {
        return 0;
    }
    const uint32_t oldest = lc_ring_oldest(ring);
    if (*pos < oldest) {
        *pos = oldest;
    }
    if (end > ring->total) {
        end = ring->total;
    }
    if (*pos >= end) {
        return 0;
    }
    uint32_t len = end - *pos;
    if (len > max) {
        len = max;
    }
    const uint32_t at = *pos % ring->size;
    const uint32_t first = (len < ring->size - at) ? len : ring->size - at;
    memcpy(out, ring->buf + at, first);
    if (len > first) {
        memcpy(out + first, ring->buf, len - first);
    }
    *pos += len;
    return len;
}

static LC_TAIL_IRAM uint32_t lc_tail_header_crc(const lc_tail_t* tail, lc_crc_fn crc)
{
    return crc(0, (const uint8_t*)tail, 4 * sizeof(uint32_t));
}

void lc_tail_reset(lc_tail_t* tail, uint32_t boot_seq, lc_crc_fn crc)
{
    tail->magic = LC_TAIL_MAGIC;
    tail->boot_seq = boot_seq;
    tail->head = 0;
    tail->wrapped = 0;
    tail->crc = lc_tail_header_crc(tail, crc);
}

LC_TAIL_IRAM void lc_tail_write(lc_tail_t* tail, const char* data, uint32_t len, lc_crc_fn crc)
{
    if (tail->magic != LC_TAIL_MAGIC || tail->head >= LC_TAIL_SIZE) {
        return;
    }
    if (len > LC_TAIL_SIZE) {
        data += len - LC_TAIL_SIZE;
        len = LC_TAIL_SIZE;
    }
    uint32_t head = tail->head;
    uint32_t wrapped = tail->wrapped;
    for (uint32_t i = 0; i < len; ++i) {  // Byte loop: no libc call, IRAM-safe.
        tail->data[head] = data[i];
        if (++head == LC_TAIL_SIZE) {
            head = 0;
            wrapped = 1;
        }
    }
    tail->head = head;
    tail->wrapped = wrapped;
    tail->crc = lc_tail_header_crc(tail, crc);
}

int lc_tail_valid(const lc_tail_t* tail, lc_crc_fn crc)
{
    return tail->magic == LC_TAIL_MAGIC && tail->head < LC_TAIL_SIZE && tail->wrapped <= 1 &&
           tail->crc == lc_tail_header_crc(tail, crc);
}

uint32_t lc_tail_copy(const lc_tail_t* tail, char* out, uint32_t max)
{
    const uint32_t start = tail->wrapped ? tail->head : 0;
    const uint32_t count = tail->wrapped ? LC_TAIL_SIZE : tail->head;
    uint32_t n = 0;
    for (uint32_t i = 0; i < count && n < max; ++i) {
        const unsigned char c = (unsigned char)tail->data[(start + i) % LC_TAIL_SIZE];
        out[n++] = (c == '\n' || c == '\r' || c == '\t' || (c >= 0x20 && c < 0x7f)) ? (char)c : '?';
    }
    return n;
}
