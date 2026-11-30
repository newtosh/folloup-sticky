// Networking helpers for the captive-portal HTTP server:
//  - a robust per-session send function (bounded, chunked, non-blocking with short yields, and
//    an abortive close when a response cannot be delivered), and
//  - zero-allocation heap diagnostics (internal vs DMA-capable free/largest, and a count of
//    failed heap allocations recorded by a heap_caps failed-alloc hook).
#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "esp_http_server.h"

namespace portal_net {

// Install the heap_caps failed-allocation hook (counters only; never allocates or logs).
// Call once, early in app_main.
void InstallAllocFailHook();

// Route every send on this httpd session through the robust sender. Call from httpd open_fn.
esp_err_t AttachRobustSend(httpd_handle_t server, int sockfd);

// Writes a one-line heap summary (no allocation):
// "int_free=.. int_largest=.. dma_free=.. dma_largest=.. int_min=.. psram_free=.. alloc_fail=..
//  (dma=.. last=..B caps=.. max=..B at=..ms by=<task>)"
int FormatHeap(char* out, size_t out_len);

struct SendCounters {
    uint32_t responses_failed;  // sends that gave up and reset the connection
    uint32_t slow_sends;        // sends that completed but waited > 1 s at some point
    uint32_t last_fail_sent;
    uint32_t last_fail_total;
};
SendCounters GetSendCounters();

}  // namespace portal_net
