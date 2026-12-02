#include "portal_net.h"

#include <atomic>
#include <cerrno>
#include <cstdio>

#include "esp_attr.h"
#include "ext_ram_bss.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "portal_send_core.h"
#include "sdkconfig.h"

#if !CONFIG_LWIP_SO_LINGER
#error "portal_net needs CONFIG_LWIP_SO_LINGER=y to abort undeliverable responses (see sdkconfig.defaults)"
#endif

namespace portal_net {
namespace {

constexpr const char* kTag = "portal_net";

// 1024 stays under the ~1.5 KB DMA hole that a full MSS pbuf (about 1630 B) would miss.
// Backoff replaces the old 6 s spin: each EAGAIN waits longer, so alloc_fail does not climb
// while the link catches up. The whole response still has to finish.
constexpr ps_limits_t kLimits = {
    .chunk = 1024,
    .deadline_us = 30 * 1000 * 1000,
    .stall_us = 20 * 1000 * 1000,
    .report_stall_us = 1 * 1000 * 1000,
};

struct SendPace {
    int streak = 0;
};

std::atomic<uint32_t> s_alloc_fail_count{0};
std::atomic<uint32_t> s_alloc_fail_dma{0};
std::atomic<uint32_t> s_alloc_fail_last_size{0};
std::atomic<uint32_t> s_alloc_fail_last_caps{0};
std::atomic<uint32_t> s_alloc_fail_max_size{0};
std::atomic<uint32_t> s_alloc_fail_last_ms{0};
// Name of the task whose allocation failed last ("isr" from an interrupt). Written without a lock
// from the hook; a torn read only garbles a diagnostic string, which is always NUL-terminated.
char s_alloc_fail_last_task[configMAX_TASK_NAME_LEN] = {};

std::atomic<uint32_t> s_responses_failed{0};
std::atomic<uint32_t> s_slow_sends{0};
std::atomic<uint32_t> s_last_fail_sent{0};
std::atomic<uint32_t> s_last_fail_total{0};

// Runs in the context of whichever task's allocation failed (Wi-Fi, lwIP, httpd, ...), possibly
// with that subsystem's locks held, so it only bumps counters.
void OnAllocFailed(size_t size, uint32_t caps, const char*)
{
    s_alloc_fail_count.fetch_add(1, std::memory_order_relaxed);
    if ((caps & MALLOC_CAP_DMA) != 0) {
        s_alloc_fail_dma.fetch_add(1, std::memory_order_relaxed);
    }
    s_alloc_fail_last_size.store(static_cast<uint32_t>(size), std::memory_order_relaxed);
    s_alloc_fail_last_caps.store(caps, std::memory_order_relaxed);
    uint32_t prev = s_alloc_fail_max_size.load(std::memory_order_relaxed);
    while (size > prev &&
           !s_alloc_fail_max_size.compare_exchange_weak(prev, static_cast<uint32_t>(size),
                                                        std::memory_order_relaxed)) {
    }
    s_alloc_fail_last_ms.store(static_cast<uint32_t>(esp_timer_get_time() / 1000),
                               std::memory_order_relaxed);
    const char* task = xPortInIsrContext() ? "isr" : pcTaskGetName(nullptr);
    size_t i = 0;
    for (; task != nullptr && task[i] != '\0' && i + 1 < sizeof(s_alloc_fail_last_task); ++i) {
        s_alloc_fail_last_task[i] = task[i];
    }
    s_alloc_fail_last_task[i] = '\0';
}

int SendNonBlocking(void* ctx, int fd, const char* buf, size_t len)
{
    // MSG_DONTWAIT: lwIP copies what fits in the send buffer and returns at once (EAGAIN when
    // full, ENOMEM when it could not get a pbuf), so SO_SNDTIMEO never blocks the httpd task.
    const int sent = lwip_send(fd, buf, len, MSG_DONTWAIT);
    if (sent > 0 && ctx != nullptr) {
        static_cast<SendPace*>(ctx)->streak = 0;
    }
    return sent;
}

void YieldTick(void* ctx)
{
    int streak = 0;
    if (ctx != nullptr) {
        streak = static_cast<SendPace*>(ctx)->streak++;
    }
    // 20, 40, 80, 160, 320 ms. ACKs free the DMA pbuf before the next attempt.
    unsigned ms = 20u << (streak > 4 ? 4 : streak);
    if (ms > 320) {
        ms = 320;
    }
    vTaskDelay(pdMS_TO_TICKS(ms));
}

int64_t NowUs(void*)
{
    return esp_timer_get_time();
}

void AbortConnection(int fd)
{
    // SO_LINGER {on, 0} + shutdown: lwIP tcp_abort()s the PCB, sends RST and frees the queued
    // pbufs right away. A plain close() would leave the PCB retransmitting the unsent data
    // (TCP_MAXRTX=12, minutes) and holding internal RAM; the client would hang instead of seeing
    // a reset. httpd notices the dead socket on its next recv and closes the session.
    linger lg = {};
    lg.l_onoff = 1;
    lg.l_linger = 0;
    lwip_setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    lwip_shutdown(fd, SHUT_RDWR);
}

int RobustSend(httpd_handle_t, int fd, const char* buf, size_t len, int)
{
    if (buf == nullptr) {
        return HTTPD_SOCK_ERR_INVALID;
    }
    if (len == 0) {
        return 0;
    }
    SendPace pace = {};
    const ps_ops_t ops = {SendNonBlocking, YieldTick, NowUs, &pace};
    ps_stats_t stats = {};
    const ps_result_t result = ps_send_all(&ops, &kLimits, fd, buf, len, &stats);
    if (result == PS_OK) {
        if (stats.stalled_report) {
            s_slow_sends.fetch_add(1, std::memory_order_relaxed);
            ESP_LOGI(kTag, "slow send fd=%d %u/%u B in %lld ms waits=%lu longest_wait=%lld ms errno=%d",
                     fd, static_cast<unsigned>(stats.sent), static_cast<unsigned>(stats.total),
                     static_cast<long long>(stats.elapsed_us / 1000),
                     static_cast<unsigned long>(stats.waits),
                     static_cast<long long>(stats.longest_wait_us / 1000), stats.last_errno);
        }
        return static_cast<int>(len);
    }

    s_responses_failed.fetch_add(1, std::memory_order_relaxed);
    s_last_fail_sent.store(static_cast<uint32_t>(stats.sent), std::memory_order_relaxed);
    s_last_fail_total.store(static_cast<uint32_t>(stats.total), std::memory_order_relaxed);
    // Only the httpd task sends, so one static line buffer in PSRAM .bss is enough and keeps
    // this off the 4 KB httpd stack (we're already deep inside httpd_resp_send here).
    EXT_RAM_BSS_ATTR static char heap[256];
    FOLLOUP_EXT_RAM_BSS_CHECK(heap);
    FormatHeap(heap, sizeof(heap));
    ESP_LOGW(kTag,
             "send gave up fd=%d sent=%u/%u B result=%s after %lld ms (longest wait %lld ms, "
             "waits=%lu) errno=%d; resetting connection | %s",
             fd, static_cast<unsigned>(stats.sent), static_cast<unsigned>(stats.total),
             ps_result_name(result), static_cast<long long>(stats.elapsed_us / 1000),
             static_cast<long long>(stats.longest_wait_us / 1000),
             static_cast<unsigned long>(stats.waits), stats.last_errno, heap);
    AbortConnection(fd);
    return result == PS_ERROR ? HTTPD_SOCK_ERR_FAIL : HTTPD_SOCK_ERR_TIMEOUT;
}

}  // namespace

void InstallAllocFailHook()
{
    heap_caps_register_failed_alloc_callback(OnAllocFailed);
}

esp_err_t AttachRobustSend(httpd_handle_t server, int sockfd)
{
    // Nagle stays on: httpd_resp_send writes each header as four tiny send() calls, and Nagle is
    // what coalesces them into one segment instead of a burst of tiny frames, each needing its own
    // Wi-Fi TX buffer. A small send buffer keeps lwIP from queueing more than about two 1 KB
    // pbufs, which is what ran the DMA pool out on AP+STA.
    const int sndbuf = 2048;
    (void)lwip_setsockopt(sockfd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    return httpd_sess_set_send_override(server, sockfd, RobustSend);
}

int FormatHeap(char* out, size_t out_len)
{
    return std::snprintf(
        out, out_len,
        "int_free=%u int_largest=%u dma_free=%u dma_largest=%u int_min=%u psram_free=%u "
        "alloc_fail=%lu(dma=%lu last=%luB caps=0x%lx max=%luB at=%lums by=%.*s)",
        static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL)),
        static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL)),
        static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
        static_cast<unsigned long>(s_alloc_fail_count.load(std::memory_order_relaxed)),
        static_cast<unsigned long>(s_alloc_fail_dma.load(std::memory_order_relaxed)),
        static_cast<unsigned long>(s_alloc_fail_last_size.load(std::memory_order_relaxed)),
        static_cast<unsigned long>(s_alloc_fail_last_caps.load(std::memory_order_relaxed)),
        static_cast<unsigned long>(s_alloc_fail_max_size.load(std::memory_order_relaxed)),
        static_cast<unsigned long>(s_alloc_fail_last_ms.load(std::memory_order_relaxed)),
        static_cast<int>(sizeof(s_alloc_fail_last_task)), s_alloc_fail_last_task);
}

SendCounters GetSendCounters()
{
    return SendCounters{
        .responses_failed = s_responses_failed.load(std::memory_order_relaxed),
        .slow_sends = s_slow_sends.load(std::memory_order_relaxed),
        .last_fail_sent = s_last_fail_sent.load(std::memory_order_relaxed),
        .last_fail_total = s_last_fail_total.load(std::memory_order_relaxed),
    };
}

}  // namespace portal_net
