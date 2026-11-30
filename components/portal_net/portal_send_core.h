// Bounded, chunked send loop for the captive-portal HTTP server. Platform-independent so the
// host harness can drive it with an emulated lwIP send buffer; portal_net.cpp supplies the
// ESP-IDF send/yield/clock.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    // Non-blocking send: returns bytes accepted (>0), or -1 with errno set.
    int (*send)(void* ctx, int fd, const char* buf, size_t len);
    // Give lwIP/Wi-Fi time to free send-buffer space (one RTOS tick on the device).
    void (*yield)(void* ctx);
    int64_t (*now_us)(void* ctx);
    void* ctx;
} ps_ops_t;

typedef struct {
    size_t chunk;            // max bytes per send() call (one TCP MSS)
    int64_t deadline_us;     // give up when the whole buffer isn't out after this long
    int64_t stall_us;        // ...or when no byte has been accepted for this long
    int64_t report_stall_us; // set stalled_report once a single wait passes this
} ps_limits_t;

typedef enum {
    PS_OK = 0,
    PS_DEADLINE = 1,  // overall deadline passed
    PS_STALLED = 2,   // no progress for stall_us
    PS_ERROR = 3,     // hard socket error (ECONNRESET, EPIPE, ENOTCONN, ...)
} ps_result_t;

typedef struct {
    size_t sent;
    size_t total;
    uint32_t waits;          // EAGAIN/ENOMEM retries
    int last_errno;          // errno of the last failed send() (0 if none)
    int64_t elapsed_us;
    int64_t longest_wait_us; // longest run of consecutive waits
    int stalled_report;      // a single wait exceeded report_stall_us
    ps_result_t result;
} ps_stats_t;

// Retryable errno values: the send buffer is full (EAGAIN/EWOULDBLOCK) or lwIP could not get a
// pbuf (ENOMEM from ERR_MEM).
int ps_errno_retryable(int err);

ps_result_t ps_send_all(const ps_ops_t* ops, const ps_limits_t* limits, int fd, const char* buf,
                        size_t len, ps_stats_t* stats);

const char* ps_result_name(ps_result_t result);

#ifdef __cplusplus
}
#endif
