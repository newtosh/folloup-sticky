#ifndef TODOIST_SERVICE_H_
#define TODOIST_SERVICE_H_

#include <cstdint>
#include <string>
#include <vector>

#include "cJSON.h"
#include "esp_err.h"
#include "esp_http_server.h"

namespace todoist_service {

struct Settings {
    bool enabled = false;
    bool has_url = false;
    bool has_key = false;
    std::string url = {};
    std::string key_last4 = {};
};

struct InboxItem {
    std::string id = {};
    std::string content = {};
    std::string due = {};
    int priority = 1;
};

struct InboxView {
    bool have_cache = false;
    int64_t synced_unix = 0;
    std::vector<InboxItem> tasks = {};
};

struct Status {
    bool enabled = false;
    int64_t last_sync_unix = 0;
    int pending = 0;
    std::string last_error = {};
};

enum class PromoteOutcome : uint8_t {
    kNone = 0,
    kSent,
    kOffline,
    kFailed,
};

struct Event {
    bool test_finished = false;
    bool inbox_changed = false;
    PromoteOutcome promote = PromoteOutcome::kNone;
    std::string message = {};
};

struct DueCounts {
    bool have_cache = false;
    int due_today = 0;
    int overdue = 0;
};

// Home task-tracker slot. No strings: the page maps this to a fixed label.
enum class LinkState : uint8_t {
    kNotSetUp = 0,
    kOffline,
    kSyncing,
    kReady,
};

LinkState TodoistLinkState();

using EventHandler = void (*)(const Event& event, void* context);

void Init();
// Reads the SD queue and inbox cache on a one-shot PSRAM task. Call after the
// first screen is up. Boot does not wait for it.
void LoadDiskAsync();
void SetEventHandler(EventHandler handler, void* context);
void SetNetworkUp(bool connected);
// While the setup AP is up, HTTP sync is held and resumed when it drops.
void SetPortalActive(bool active);
Settings GetSettings();
Status GetStatus();
void AppendStatusJson(cJSON* root);
InboxView CopyInbox();
// Counts from the cached inbox only. `today` is YYYY-MM-DD.
DueCounts CountDue(const char* today);
// True when `todoist_id` is waiting on a close retry or was just closed locally.
bool IsClosePending(const std::string& todoist_id);

esp_err_t ApplySettings(const std::string* url, const std::string* key, const bool* enabled,
                        bool clear_key);
void RequestTest();
void RequestRefresh();
void RequestRefreshIfStale();
// After a Task transcript is on the SD card. No-op unless Todoist is enabled.
void OnTranscriptSaved(const std::string& recording_id, const std::string& transcript);
void EnqueueClose(const std::string& todoist_id);
// One-shot quick-add of a local todo. Does not queue a retry. Result arrives on the event.
void RequestPromote(const std::string& recording_id, const std::string& text);

void RegisterPortalRoutes(httpd_handle_t server);

}  // namespace todoist_service

#endif  // TODOIST_SERVICE_H_
