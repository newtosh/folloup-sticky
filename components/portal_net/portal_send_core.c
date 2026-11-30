#include "portal_send_core.h"

#include <errno.h>

int ps_errno_retryable(int err)
{
    return err == EAGAIN || err == EWOULDBLOCK || err == ENOMEM || err == EINTR;
}

const char* ps_result_name(ps_result_t result)
{
    switch (result) {
        case PS_OK: return "ok";
        case PS_DEADLINE: return "deadline";
        case PS_STALLED: return "stalled";
        case PS_ERROR: return "error";
        default: return "?";
    }
}

ps_result_t ps_send_all(const ps_ops_t* ops, const ps_limits_t* limits, int fd, const char* buf,
                        size_t len, ps_stats_t* stats)
{
    const int64_t start = ops->now_us(ops->ctx);
    int64_t last_progress = start;
    stats->sent = 0;
    stats->total = len;
    stats->waits = 0;
    stats->last_errno = 0;
    stats->elapsed_us = 0;
    stats->longest_wait_us = 0;
    stats->stalled_report = 0;
    stats->result = PS_OK;

    while (stats->sent < len) {
        size_t n = len - stats->sent;
        if (limits->chunk > 0 && n > limits->chunk) {
            n = limits->chunk;
        }
        errno = 0;
        const int ret = ops->send(ops->ctx, fd, buf + stats->sent, n);
        const int64_t now = ops->now_us(ops->ctx);
        if (ret > 0) {
            stats->sent += (size_t)ret;
            last_progress = now;
            continue;
        }
        const int err = ret < 0 ? errno : EAGAIN;  // 0 bytes accepted: treat as "buffer full"
        stats->last_errno = err;
        if (!ps_errno_retryable(err)) {
            stats->result = PS_ERROR;
            break;
        }
        const int64_t waited = now - last_progress;
        if (waited > stats->longest_wait_us) {
            stats->longest_wait_us = waited;
        }
        if (limits->report_stall_us > 0 && waited >= limits->report_stall_us) {
            stats->stalled_report = 1;
        }
        if (now - start >= limits->deadline_us) {
            stats->result = PS_DEADLINE;
            break;
        }
        if (waited >= limits->stall_us) {
            stats->result = PS_STALLED;
            break;
        }
        ++stats->waits;
        ops->yield(ops->ctx);
    }
    stats->elapsed_us = ops->now_us(ops->ctx) - start;
    return stats->result;
}
