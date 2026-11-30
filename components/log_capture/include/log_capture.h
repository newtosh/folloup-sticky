#pragma once

#include "esp_http_server.h"

namespace log_capture {

// Call first thing in app_main. Tees ESP_LOG output (still printed to the console) into a
// PSRAM ring and a small RTC_NOINIT tail that survives panic/watchdog/software resets, and
// keeps the previous boot's tail. Never fails hard: without PSRAM it just keeps the RTC tail.
void Install();

// GET /api/logs[?tail=N][&download=1]  -> this boot's ring as text/plain (chunked)
// GET /api/logs/previous[?download=1]  -> previous boot's RTC tail + this boot's reset reason
void RegisterPortalRoutes(httpd_handle_t server);

}  // namespace log_capture
