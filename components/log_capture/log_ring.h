// Platform-independent core of log_capture: a byte ring and a reboot-surviving tail.
// No allocation, no logging, no locking here; the caller serialises writers.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef LC_TAIL_IRAM
#define LC_TAIL_IRAM
#endif

// --- Ring (PSRAM, task context only) ---------------------------------------------------------
typedef struct {
    char* buf;
    uint32_t size;
    uint32_t total;  // Bytes ever written; position p lives at buf[p % size] while p >= total - size.
} lc_ring_t;

void lc_ring_init(lc_ring_t* ring, char* buf, uint32_t size);
void lc_ring_write(lc_ring_t* ring, const char* data, uint32_t len);
// Oldest absolute position still held by the ring.
uint32_t lc_ring_oldest(const lc_ring_t* ring);
// Copies up to max bytes from absolute position *pos (clamped forward to the oldest byte still
// held) but never past end. Advances *pos. Returns the number of bytes copied.
uint32_t lc_ring_read(const lc_ring_t* ring, uint32_t* pos, uint32_t end, char* out, uint32_t max);

// --- Tail (RTC_NOINIT, survives panic / watchdog / software reset) --------------------------
#define LC_TAIL_MAGIC 0x4C4F4754u  // "LOGT"
#define LC_TAIL_SIZE 2048u

typedef struct {
    uint32_t magic;
    uint32_t boot_seq;
    uint32_t head;     // Next write index into data.
    uint32_t wrapped;  // 1 once data has wrapped.
    uint32_t crc;      // CRC32 over the four fields above.
    char data[LC_TAIL_SIZE];
} lc_tail_t;

typedef uint32_t (*lc_crc_fn)(uint32_t crc, const uint8_t* buf, uint32_t len);

void lc_tail_reset(lc_tail_t* tail, uint32_t boot_seq, lc_crc_fn crc);
// Appends bytes; safe to call with the cache disabled when the platform places it in IRAM.
void lc_tail_write(lc_tail_t* tail, const char* data, uint32_t len, lc_crc_fn crc);
// 1 if header magic/CRC/bounds check out (i.e. the tail was written by a previous boot).
int lc_tail_valid(const lc_tail_t* tail, lc_crc_fn crc);
// Linearises a valid tail into out (oldest first), replacing non-text bytes with '?'.
// Returns bytes written (<= LC_TAIL_SIZE).
uint32_t lc_tail_copy(const lc_tail_t* tail, char* out, uint32_t max);

#ifdef __cplusplus
}
#endif
