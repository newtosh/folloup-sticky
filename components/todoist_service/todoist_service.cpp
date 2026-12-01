#include "todoist_service.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <new>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "nvs.h"
#include "recording_archive_service.h"
#include "storage_service.h"
#include "wifi_service.h"

namespace todoist_service {
namespace {

constexpr const char* kTag = "Todoist";
constexpr const char* kNvsNamespace = "todoist";
constexpr const char* kNvsUrl = "url";
constexpr const char* kNvsKey = "key";
constexpr const char* kNvsEnabled = "en";
constexpr size_t kMaxBodyBytes = 4096;
constexpr size_t kMaxPending = 24;
constexpr size_t kMaxText = 500;
constexpr int kHttpTimeoutMs = 20000;
constexpr uint32_t kWorkerStackBytes = 8192;
constexpr int64_t kRefreshIntervalUs = 60LL * 1000 * 1000;
constexpr uint8_t kJobDrain = 1;
constexpr uint8_t kJobRefresh = 2;
constexpr uint8_t kJobTest = 4;

struct PendingItem {
    bool close = false;
    std::string recording_id;
    std::string request_id;
    std::string todoist_id;
    std::string text;
};

std::mutex s_mutex;
bool s_initialized = false;
bool s_enabled_flag = false;
bool s_network_up = false;
std::string s_url;
std::string s_key;
int64_t s_last_sync_unix = 0;
int64_t s_last_refresh_us = 0;
std::string s_last_error;
std::vector<InboxItem> s_inbox;
std::vector<PendingItem> s_pending;
std::atomic<uint8_t> s_jobs{0};
std::atomic<bool> s_worker{false};
std::atomic<bool> s_disk_loaded{false};
std::atomic<bool> s_load_started{false};
EventHandler s_handler = nullptr;
void* s_handler_context = nullptr;

std::string Trim(std::string value)
{
    while (!value.empty() && (value.front() == ' ' || value.front() == '\n' ||
                              value.front() == '\r' || value.front() == '\t')) {
        value.erase(value.begin());
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\n' ||
                              value.back() == '\r' || value.back() == '\t' ||
                              value.back() == '/')) {
        value.pop_back();
    }
    return value;
}

std::string ReadNvsString(nvs_handle_t handle, const char* key)
{
    size_t size = 0;
    if (nvs_get_str(handle, key, nullptr, &size) != ESP_OK || size == 0) {
        return {};
    }
    std::string value(size, '\0');
    if (nvs_get_str(handle, key, value.data(), &size) != ESP_OK) {
        return {};
    }
    if (!value.empty() && value.back() == '\0') {
        value.pop_back();
    }
    return value;
}

bool EnabledLocked()
{
    return s_enabled_flag && !s_url.empty() && !s_key.empty();
}

void Notify(const Event& event)
{
    EventHandler handler = nullptr;
    void* context = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        handler = s_handler;
        context = s_handler_context;
    }
    if (handler != nullptr) {
        handler(event, context);
    }
}

std::string MakeUuid()
{
    uint8_t bytes[16] = {};
    esp_fill_random(bytes, sizeof(bytes));
    bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0f) | 0x40);
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3f) | 0x80);
    char out[37] = {};
    std::snprintf(out, sizeof(out),
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
                  bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14],
                  bytes[15]);
    return out;
}

void TruncateText(const std::string& text, char* out, size_t out_len)
{
    if (out == nullptr || out_len == 0) {
        return;
    }
    size_t count = std::min(text.size(), static_cast<size_t>(30));
    if (count >= out_len) {
        count = out_len - 1;
    }
    std::memcpy(out, text.data(), count);
    out[count] = '\0';
    for (size_t i = 0; i < count; ++i) {
        if (out[i] == '\n' || out[i] == '\r') {
            out[i] = ' ';
        }
    }
}

struct HttpBody {
    char* data = nullptr;
    size_t used = 0;
    size_t cap = 0;
};

esp_err_t HttpEvent(esp_http_client_event_t* event)
{
    if (event == nullptr || event->user_data == nullptr || event->event_id != HTTP_EVENT_ON_DATA ||
        event->data == nullptr || event->data_len <= 0) {
        return ESP_OK;
    }
    auto* body = static_cast<HttpBody*>(event->user_data);
    if (body->data == nullptr) {
        return ESP_OK;
    }
    const size_t room = body->cap - body->used - 1;
    const size_t copy = std::min(room, static_cast<size_t>(event->data_len));
    if (copy > 0) {
        std::memcpy(body->data + body->used, event->data, copy);
        body->used += copy;
        body->data[body->used] = '\0';
    }
    return ESP_OK;
}

class ApPause {
public:
    ApPause() { wifi_service::SuspendAccessPointForOutbound(); }
    ~ApPause() { wifi_service::RestoreAccessPointAfterOutbound(); }
    ApPause(const ApPause&) = delete;
    ApPause& operator=(const ApPause&) = delete;
};

struct HttpResult {
    int status = 0;
    size_t bytes = 0;
    std::string body;
    std::string error;
};

HttpResult HttpRequest(const std::string& url, const std::string& key, bool post,
                       const std::string& payload, const std::string& request_id)
{
    HttpResult result = {};
    HttpBody body = {};
    body.cap = kMaxBodyBytes + 1;
    body.data = static_cast<char*>(heap_caps_malloc(body.cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (body.data == nullptr) {
        result.error = "no_mem";
        return result;
    }
    body.data[0] = '\0';

    ApPause pause;
    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.method = post ? HTTP_METHOD_POST : HTTP_METHOD_GET;
    config.timeout_ms = kHttpTimeoutMs;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.event_handler = &HttpEvent;
    config.user_data = &body;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        heap_caps_free(body.data);
        result.error = "http_init";
        return result;
    }
    if (!key.empty()) {
        esp_http_client_set_header(client, "X-Device-Key", key.c_str());
    }
    esp_http_client_set_header(client, "Accept", "application/json");
    esp_http_client_set_header(client, "User-Agent", "folloup-sticky");
    if (post) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        if (!request_id.empty()) {
            esp_http_client_set_header(client, "X-Request-Id", request_id.c_str());
        }
        esp_http_client_set_post_field(client, payload.c_str(), static_cast<int>(payload.size()));
    }
    const esp_err_t err = esp_http_client_perform(client);
    result.status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    result.bytes = body.used;
    result.body.assign(body.data, body.used);
    heap_caps_free(body.data);
    if (err != ESP_OK) {
        result.error = "transport";
        result.status = 0;
    }
    return result;
}

const char* FindKey(const char* json, const char* key)
{
    if (json == nullptr || key == nullptr) {
        return nullptr;
    }
    const std::string pattern = std::string("\"") + key + "\"";
    const char* found = std::strstr(json, pattern.c_str());
    if (found == nullptr) {
        return nullptr;
    }
    const char* colon = std::strchr(found + pattern.size(), ':');
    return colon != nullptr ? colon + 1 : nullptr;
}

bool CopyJsonString(const char* value, std::string* out, size_t max_len)
{
    if (value == nullptr || out == nullptr) {
        return false;
    }
    while (*value == ' ') {
        ++value;
    }
    if (*value != '"') {
        return false;
    }
    ++value;
    out->clear();
    while (*value != '\0' && *value != '"') {
        char ch = *value++;
        if (ch == '\\' && *value != '\0') {
            const char esc = *value++;
            ch = esc == 'n' ? ' ' : esc;
        }
        if (out->size() < max_len) {
            out->push_back(ch);
        }
    }
    return true;
}

int CopyJsonInt(const char* value, int fallback)
{
    if (value == nullptr) {
        return fallback;
    }
    while (*value == ' ') {
        ++value;
    }
    return std::atoi(value);
}

bool JsonBool(const char* json, const char* key)
{
    const char* value = FindKey(json, key);
    if (value == nullptr) {
        return false;
    }
    while (*value == ' ') {
        ++value;
    }
    return std::strncmp(value, "true", 4) == 0;
}

std::string JsonError(const std::string& body)
{
    std::string error;
    if (!CopyJsonString(FindKey(body.c_str(), "error"), &error, 48)) {
        return {};
    }
    return error;
}

void ParseInboxTasks(const std::string& body, std::vector<InboxItem>* out)
{
    out->clear();
    const char* tasks = FindKey(body.c_str(), "tasks");
    if (tasks == nullptr) {
        return;
    }
    const char* cursor = std::strchr(tasks, '[');
    if (cursor == nullptr) {
        return;
    }
    ++cursor;
    while (out->size() < 30 && (cursor = std::strchr(cursor, '{')) != nullptr) {
        const char* end = std::strchr(cursor, '}');
        if (end == nullptr) {
            break;
        }
        std::string object(cursor, static_cast<size_t>(end - cursor + 1));
        InboxItem item = {};
        CopyJsonString(FindKey(object.c_str(), "id"), &item.id, 64);
        CopyJsonString(FindKey(object.c_str(), "c"), &item.content, 120);
        CopyJsonString(FindKey(object.c_str(), "d"), &item.due, 16);
        item.priority = CopyJsonInt(FindKey(object.c_str(), "p"), 1);
        if (item.priority < 1 || item.priority > 4) {
            item.priority = 1;
        }
        if (!item.id.empty()) {
            out->push_back(std::move(item));
        }
        cursor = end + 1;
    }
}

void AppendEscaped(std::string* out, const std::string& text)
{
    for (unsigned char ch : text) {
        if (ch == '"' || ch == '\\') {
            out->push_back('\\');
            out->push_back(static_cast<char>(ch));
        } else if (ch == '\n' || ch == '\r' || ch < 0x20) {
            out->push_back(' ');
        } else {
            out->push_back(static_cast<char>(ch));
        }
    }
}

std::string SerializePending(const std::vector<PendingItem>& items)
{
    std::string json = "{\"items\":[";
    for (size_t i = 0; i < items.size(); ++i) {
        if (i != 0) {
            json.push_back(',');
        }
        const PendingItem& item = items[i];
        json += item.close ? "{\"op\":\"close\",\"tid\":\"" : "{\"op\":\"send\",\"rid\":\"";
        AppendEscaped(&json, item.close ? item.todoist_id : item.recording_id);
        if (!item.close) {
            json += "\",\"uuid\":\"";
            AppendEscaped(&json, item.request_id);
            json += "\",\"text\":\"";
            AppendEscaped(&json, item.text);
        }
        json += "\"}";
    }
    json += "]}";
    return json;
}

std::string SerializeInbox(int64_t synced, const std::vector<InboxItem>& items)
{
    std::string json = "{\"synced\":" + std::to_string(synced) + ",\"tasks\":[";
    for (size_t i = 0; i < items.size(); ++i) {
        if (i != 0) {
            json.push_back(',');
        }
        json += "{\"id\":\"";
        AppendEscaped(&json, items[i].id);
        json += "\",\"c\":\"";
        AppendEscaped(&json, items[i].content);
        json += "\",\"d\":\"";
        AppendEscaped(&json, items[i].due);
        json += "\",\"p\":";
        json += std::to_string(items[i].priority);
        json += "}";
    }
    json += "]}";
    return json;
}

struct FileIo {
    const char* path = nullptr;
    std::string payload;
    std::string loaded;
    bool write = false;
    bool ok = false;
};

esp_err_t FileIoOnMounted(const char* mount, void* raw)
{
    auto* io = static_cast<FileIo*>(raw);
    if (mount == nullptr || io == nullptr || io->path == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    const std::string dir = std::string(mount) + "/todoist";
    if (mkdir(dir.c_str(), 0775) != 0 && errno != EEXIST) {
        return ESP_FAIL;
    }
    const std::string path = dir + "/" + io->path;
    if (io->write) {
        FILE* file = std::fopen(path.c_str(), "wb");
        if (file == nullptr) {
            return ESP_FAIL;
        }
        const bool wrote =
            std::fwrite(io->payload.data(), 1, io->payload.size(), file) == io->payload.size();
        std::fclose(file);
        io->ok = wrote;
        return wrote ? ESP_OK : ESP_FAIL;
    }
    FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        io->ok = true;
        return ESP_OK;
    }
    char chunk[256];
    while (io->loaded.size() < 48 * 1024) {
        const size_t n = std::fread(chunk, 1, sizeof(chunk), file);
        if (n == 0) {
            break;
        }
        io->loaded.append(chunk, n);
    }
    std::fclose(file);
    io->ok = true;
    return ESP_OK;
}

bool SaveNamed(const char* name, const std::string& payload)
{
    FileIo io = {};
    io.path = name;
    io.payload = payload;
    io.write = true;
    (void)storage_service::RunWithMountedFilesystem(FileIoOnMounted, &io);
    return io.ok;
}

std::string LoadNamed(const char* name)
{
    FileIo io = {};
    io.path = name;
    (void)storage_service::RunWithMountedFilesystem(FileIoOnMounted, &io);
    return io.loaded;
}

void ParsePending(const std::string& body, std::vector<PendingItem>* out)
{
    out->clear();
    const char* cursor = body.c_str();
    while (out->size() < kMaxPending && (cursor = std::strchr(cursor, '{')) != nullptr) {
        const char* end = std::strchr(cursor, '}');
        if (end == nullptr) {
            break;
        }
        std::string object(cursor, static_cast<size_t>(end - cursor + 1));
        PendingItem item = {};
        std::string op;
        CopyJsonString(FindKey(object.c_str(), "op"), &op, 8);
        item.close = op == "close";
        CopyJsonString(FindKey(object.c_str(), "rid"), &item.recording_id, 64);
        CopyJsonString(FindKey(object.c_str(), "uuid"), &item.request_id, 40);
        CopyJsonString(FindKey(object.c_str(), "tid"), &item.todoist_id, 64);
        CopyJsonString(FindKey(object.c_str(), "text"), &item.text, kMaxText);
        if ((item.close && !item.todoist_id.empty()) ||
            (!item.close && !item.recording_id.empty() && !item.request_id.empty())) {
            out->push_back(std::move(item));
        }
        cursor = end + 1;
    }
}

bool PendingHasRecording(const std::string& recording_id)
{
    for (const PendingItem& item : s_pending) {
        if (!item.close && item.recording_id == recording_id) {
            return true;
        }
    }
    return false;
}

bool PendingHasClose(const std::string& todoist_id)
{
    for (const PendingItem& item : s_pending) {
        if (item.close && item.todoist_id == todoist_id) {
            return true;
        }
    }
    return false;
}

void PersistPending()
{
    std::string json;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_disk_loaded.load()) {
            return;
        }
        json = SerializePending(s_pending);
    }
    (void)SaveNamed("pending.json", json);
}

void KickWorker();

std::string EscapePayload(const std::string& text)
{
    std::string clipped = text.size() > kMaxText ? text.substr(0, kMaxText) : text;
    std::string out;
    AppendEscaped(&out, clipped);
    return out;
}

void DrainQueue(const std::string& base, const std::string& key)
{
    std::vector<PendingItem> items;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        items = s_pending;
    }
    std::vector<PendingItem> keep;
    bool stop = false;
    for (const PendingItem& item : items) {
        if (stop) {
            keep.push_back(item);
            continue;
        }
        if (item.close) {
            const HttpResult http =
                HttpRequest(base + "/v1/tasks/" + item.todoist_id + "/close", key, true, "{}", {});
            const bool gone = JsonBool(http.body.c_str(), "gone");
            const bool ok = http.status >= 200 && http.status < 300 &&
                            (JsonBool(http.body.c_str(), "ok") || gone);
            char shown[16] = {};
            std::snprintf(shown, sizeof(shown), "%.8s", item.todoist_id.c_str());
            if (ok) {
                ESP_LOGI(kTag, "Todoist close ok id=%s http=%d bytes=%u gone=%d", shown,
                         http.status, static_cast<unsigned>(http.bytes), gone ? 1 : 0);
            } else {
                const std::string error = http.error.empty() ? JsonError(http.body) : http.error;
                ESP_LOGW(kTag, "Todoist close fail id=%s http=%d bytes=%u error=%s", shown,
                         http.status, static_cast<unsigned>(http.bytes),
                         error.empty() ? "http" : error.c_str());
                {
                    std::lock_guard<std::mutex> lock(s_mutex);
                    s_last_error = error.empty() ? "close_failed" : error;
                }
                keep.push_back(item);
                if (http.status == 0 || http.status == 401) {
                    stop = true;
                }
            }
            continue;
        }
        const std::string payload = std::string("{\"text\":\"") + EscapePayload(item.text) + "\"}";
        const HttpResult http =
            HttpRequest(base + "/v1/tasks/quick", key, true, payload, item.request_id);
        std::string created;
        CopyJsonString(FindKey(http.body.c_str(), "id"), &created, 64);
        char preview[40] = {};
        TruncateText(item.text, preview, sizeof(preview));
        if (http.status >= 200 && http.status < 300 && !created.empty()) {
            (void)recording_archive_service::SetRecordingTodoistLink(item.recording_id,
                                                                     item.request_id, created);
            ESP_LOGI(kTag, "Todoist send ok http=%d bytes=%u id=%.8s text=\"%s\"", http.status,
                     static_cast<unsigned>(http.bytes), created.c_str(), preview);
        } else {
            const std::string error = http.error.empty() ? JsonError(http.body) : http.error;
            ESP_LOGW(kTag, "Todoist send fail http=%d bytes=%u error=%s text=\"%s\"", http.status,
                     static_cast<unsigned>(http.bytes), error.empty() ? "http" : error.c_str(),
                     preview);
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                s_last_error = error.empty() ? "send_failed" : error;
            }
            keep.push_back(item);
            if (http.status == 0 || http.status == 401) {
                stop = true;
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_pending = std::move(keep);
    }
    PersistPending();
}

void RefreshInbox(const std::string& base, const std::string& key, bool from_test, Event* event)
{
    const HttpResult http = HttpRequest(base + "/v1/inbox?limit=30", key, false, {}, {});
    std::vector<InboxItem> tasks;
    ParseInboxTasks(http.body, &tasks);
    const bool ok = http.status >= 200 && http.status < 300 && JsonError(http.body).empty() &&
                    http.body.find("\"tasks\"") != std::string::npos;
    if (!ok) {
        const std::string error = http.error.empty() ? JsonError(http.body) : http.error;
        ESP_LOGW(kTag, "Todoist sync fail http=%d bytes=%u error=%s", http.status,
                 static_cast<unsigned>(http.bytes), error.empty() ? "http" : error.c_str());
        std::lock_guard<std::mutex> lock(s_mutex);
        s_last_error = error.empty() ? "sync_failed" : error;
        if (from_test) {
            event->message = "Todoist: " + s_last_error;
        }
        return;
    }
    const int64_t now = static_cast<int64_t>(time(nullptr));
    (void)SaveNamed("inbox.json", SerializeInbox(now, tasks));
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_inbox = tasks;
        s_last_sync_unix = now;
        s_last_refresh_us = esp_timer_get_time();
        s_last_error.clear();
    }
    ESP_LOGI(kTag, "Todoist sync ok http=%d bytes=%u tasks=%u", http.status,
             static_cast<unsigned>(http.bytes), static_cast<unsigned>(tasks.size()));
    event->inbox_changed = true;
    if (from_test) {
        event->message = "Todoist ok: " + std::to_string(tasks.size());
    }
}

void Worker(void*)
{
    for (;;) {
        const uint8_t jobs = s_jobs.exchange(0);
        if (jobs == 0) {
            break;
        }
        std::string url;
        std::string key;
        bool enabled = false;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            url = s_url;
            key = s_key;
            enabled = EnabledLocked();
        }
        Event event = {};
        if (!enabled || !wifi_service::IsConnected()) {
            ESP_LOGI(kTag, "Todoist deferred offline_or_disabled jobs=0x%x", jobs);
            if ((jobs & kJobTest) != 0) {
                event.test_finished = true;
                event.message = enabled ? "Todoist: offline" : "Todoist: not set";
                Notify(event);
            }
            continue;
        }
        if ((jobs & kJobTest) != 0) {
            const HttpResult health = HttpRequest(url + "/v1/health", {}, false, {}, {});
            const bool health_ok = health.status >= 200 && health.status < 300 &&
                                   JsonBool(health.body.c_str(), "ok");
            ESP_LOGI(kTag, "Todoist health http=%d bytes=%u ok=%d", health.status,
                     static_cast<unsigned>(health.bytes), health_ok ? 1 : 0);
            event.test_finished = true;
            if (!health_ok) {
                event.message = "Todoist: health failed";
                std::lock_guard<std::mutex> lock(s_mutex);
                s_last_error = "health_failed";
            } else {
                RefreshInbox(url, key, true, &event);
            }
        }
        if ((jobs & kJobDrain) != 0) {
            DrainQueue(url, key);
        }
        if ((jobs & kJobRefresh) != 0) {
            RefreshInbox(url, key, false, &event);
        }
        if (event.test_finished || event.inbox_changed) {
            Notify(event);
        }
    }
    s_worker.store(false);
    if (s_jobs.load() != 0) {
        KickWorker();
    }
    vTaskDeleteWithCaps(nullptr);
}

void KickWorker()
{
    bool expected = false;
    if (!s_worker.compare_exchange_strong(expected, true)) {
        return;
    }
    const unsigned internal_free = static_cast<unsigned>(
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    const unsigned largest = static_cast<unsigned>(
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    ESP_LOGI(kTag, "Creating todoist stack %u bytes caps=SPIRAM|8BIT internal_free=%u largest=%u",
             static_cast<unsigned>(kWorkerStackBytes), internal_free, largest);
    if (xTaskCreatePinnedToCoreWithCaps(Worker, "todoist", kWorkerStackBytes, nullptr, 2, nullptr,
                                        0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_worker.store(false);
        ESP_LOGW(kTag, "Todoist task create failed internal_free=%u largest=%u", internal_free,
                 largest);
    }
}

void RequestJobs(uint8_t jobs)
{
    s_jobs.fetch_or(jobs);
    KickWorker();
}

void LoadDiskTask(void*)
{
    ESP_LOGI(kTag, "Todoist disk load start");
    const std::string pending_body = LoadNamed("pending.json");
    const std::string inbox_body = LoadNamed("inbox.json");
    std::vector<PendingItem> disk_pending;
    std::vector<InboxItem> disk_inbox;
    ParsePending(pending_body, &disk_pending);
    if (!inbox_body.empty()) {
        ParseInboxTasks(inbox_body, &disk_inbox);
    }
    int64_t synced = 0;
    const char* synced_field = FindKey(inbox_body.c_str(), "synced");
    if (synced_field != nullptr) {
        synced = std::atoll(synced_field);
    }
    bool kick = false;
    bool persist = false;
    unsigned pending_n = 0;
    unsigned inbox_n = 0;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        persist = !s_pending.empty();
        for (PendingItem& item : disk_pending) {
            const bool exists = item.close ? PendingHasClose(item.todoist_id)
                                           : PendingHasRecording(item.recording_id);
            if (!exists && s_pending.size() < kMaxPending) {
                s_pending.push_back(std::move(item));
            }
        }
        if (s_inbox.empty() && !disk_inbox.empty()) {
            s_inbox = std::move(disk_inbox);
            s_last_sync_unix = synced;
        }
        s_disk_loaded.store(true);
        pending_n = static_cast<unsigned>(s_pending.size());
        inbox_n = static_cast<unsigned>(s_inbox.size());
        kick = !s_pending.empty() && s_network_up;
    }
    if (persist) {
        PersistPending();
    }
    ESP_LOGI(kTag, "Todoist disk load end pending=%u inbox=%u", pending_n, inbox_n);
    if (kick) {
        RequestJobs(kJobDrain);
    }
    vTaskDeleteWithCaps(nullptr);
}

}  // namespace

void LoadDiskAsync()
{
    bool expected = false;
    if (!s_load_started.compare_exchange_strong(expected, true)) {
        return;
    }
    ESP_LOGI(kTag, "Todoist disk load scheduled");
    if (xTaskCreatePinnedToCoreWithCaps(LoadDiskTask, "todoist_load", kWorkerStackBytes, nullptr,
                                        2, nullptr, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_load_started.store(false);
        ESP_LOGW(kTag, "Todoist disk load task create failed");
    }
}

void Init()
{
    ESP_LOGI(kTag, "Todoist init start");
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_initialized) {
        ESP_LOGI(kTag, "Todoist init end already");
        return;
    }
    nvs_handle_t handle = 0;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) == ESP_OK) {
        s_url = Trim(ReadNvsString(handle, kNvsUrl));
        s_key = ReadNvsString(handle, kNvsKey);
        uint8_t enabled = 0;
        if (nvs_get_u8(handle, kNvsEnabled, &enabled) == ESP_OK) {
            s_enabled_flag = enabled != 0;
        }
        nvs_close(handle);
    }
    s_initialized = true;
    ESP_LOGI(kTag, "Todoist init end enabled=%d url=%d key=%d disk=deferred",
             EnabledLocked() ? 1 : 0, s_url.empty() ? 0 : 1, s_key.empty() ? 0 : 1);
}

void SetEventHandler(EventHandler handler, void* context)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_handler = handler;
    s_handler_context = context;
}

void SetNetworkUp(bool connected)
{
    bool kick = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_network_up = connected;
        kick = connected && EnabledLocked() && !s_pending.empty();
    }
    if (kick) {
        RequestJobs(kJobDrain);
    }
}

Settings GetSettings()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    Settings settings = {};
    settings.enabled = EnabledLocked();
    settings.has_url = !s_url.empty();
    settings.has_key = !s_key.empty();
    settings.url = s_url;
    if (s_key.size() >= 4) {
        settings.key_last4 = s_key.substr(s_key.size() - 4);
    }
    return settings;
}

Status GetStatus()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    Status status = {};
    status.enabled = EnabledLocked();
    status.last_sync_unix = s_last_sync_unix;
    status.pending = static_cast<int>(s_pending.size());
    status.last_error = s_last_error;
    return status;
}

void AppendStatusJson(cJSON* root)
{
    if (root == nullptr) {
        return;
    }
    const Status status = GetStatus();
    cJSON* object = cJSON_AddObjectToObject(root, "todoist");
    if (object == nullptr) {
        return;
    }
    cJSON_AddBoolToObject(object, "enabled", status.enabled);
    cJSON_AddNumberToObject(object, "last_sync", static_cast<double>(status.last_sync_unix));
    cJSON_AddNumberToObject(object, "pending", status.pending);
    cJSON_AddStringToObject(object, "last_error", status.last_error.c_str());
}

InboxView CopyInbox()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    InboxView view = {};
    view.have_cache = s_last_sync_unix != 0 || !s_inbox.empty();
    view.synced_unix = s_last_sync_unix;
    for (const InboxItem& item : s_inbox) {
        if (!PendingHasClose(item.id)) {
            view.tasks.push_back(item);
        }
    }
    return view;
}

DueCounts CountDue(const char* today)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    DueCounts counts = {};
    counts.have_cache = s_last_sync_unix != 0;
    if (!EnabledLocked() || !counts.have_cache || today == nullptr || today[0] == '\0') {
        counts.have_cache = false;
        return counts;
    }
    for (const InboxItem& item : s_inbox) {
        if (PendingHasClose(item.id) || item.due.empty()) {
            continue;
        }
        if (item.due == today) {
            counts.due_today++;
        } else if (item.due < today) {
            counts.overdue++;
        }
    }
    return counts;
}

bool IsClosePending(const std::string& todoist_id)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return PendingHasClose(todoist_id);
}

esp_err_t ApplySettings(const std::string* url, const std::string* key, const bool* enabled,
                        bool clear_key)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    nvs_handle_t handle = 0;
    const esp_err_t open = nvs_open(kNvsNamespace, NVS_READWRITE, &handle);
    if (open != ESP_OK) {
        return open;
    }
    esp_err_t err = ESP_OK;
    if (url != nullptr) {
        s_url = Trim(*url);
        err = nvs_set_str(handle, kNvsUrl, s_url.c_str());
    }
    if (err == ESP_OK && clear_key) {
        s_key.clear();
        err = nvs_erase_key(handle, kNvsKey);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    } else if (err == ESP_OK && key != nullptr && !key->empty()) {
        s_key = *key;
        err = nvs_set_str(handle, kNvsKey, s_key.c_str());
    }
    if (err == ESP_OK && enabled != nullptr) {
        s_enabled_flag = *enabled;
        err = nvs_set_u8(handle, kNvsEnabled, s_enabled_flag ? 1 : 0);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    ESP_LOGI(kTag, "Todoist settings stored enabled=%d url=%d key=%d", EnabledLocked() ? 1 : 0,
             s_url.empty() ? 0 : 1, s_key.empty() ? 0 : 1);
    return err;
}

void RequestTest()
{
    RequestJobs(kJobTest);
}

void RequestRefresh()
{
    RequestJobs(kJobRefresh | kJobDrain);
}

void RequestRefreshIfStale()
{
    bool stale = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        stale = EnabledLocked() &&
                (s_last_refresh_us == 0 ||
                 esp_timer_get_time() - s_last_refresh_us >= kRefreshIntervalUs);
    }
    if (stale && wifi_service::IsConnected()) {
        RequestJobs(kJobRefresh | kJobDrain);
    }
}

void OnTranscriptSaved(const std::string& recording_id, const std::string& transcript)
{
    if (recording_id.empty() || transcript.empty()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!EnabledLocked()) {
            return;
        }
    }
    recording_archive_service::RecordingMetadata metadata = {};
    if (!recording_archive_service::ReadRecordingMetadata(recording_id, &metadata) ||
        metadata.tag != recording_archive_service::RecordingTag::kTask ||
        !metadata.todoist_id.empty()) {
        return;
    }
    std::string request_id = metadata.request_id;
    if (request_id.empty()) {
        request_id = MakeUuid();
        if (!recording_archive_service::SetRecordingTodoistLink(recording_id, request_id, {})) {
            ESP_LOGW(kTag, "Todoist send skipped: sidecar");
            return;
        }
    }
    bool queued = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!PendingHasRecording(recording_id) && s_pending.size() < kMaxPending) {
            PendingItem item = {};
            item.recording_id = recording_id;
            item.request_id = request_id;
            item.text = transcript.size() > kMaxText ? transcript.substr(0, kMaxText) : transcript;
            s_pending.push_back(std::move(item));
            queued = true;
        }
    }
    if (queued) {
        PersistPending();
    }
    char preview[40] = {};
    TruncateText(transcript, preview, sizeof(preview));
    ESP_LOGI(kTag, "Todoist send queued=%d text=\"%s\"", queued ? 1 : 0, preview);
    if (queued) {
        RequestJobs(kJobDrain);
    }
}

void EnqueueClose(const std::string& todoist_id)
{
    if (todoist_id.empty()) {
        return;
    }
    bool queued = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!EnabledLocked()) {
            return;
        }
        if (!PendingHasClose(todoist_id) && s_pending.size() < kMaxPending) {
            PendingItem item = {};
            item.close = true;
            item.todoist_id = todoist_id;
            s_pending.push_back(std::move(item));
            queued = true;
        }
    }
    if (queued) {
        PersistPending();
    }
    ESP_LOGI(kTag, "Todoist close queued=%d id=%.8s", queued ? 1 : 0, todoist_id.c_str());
    if (queued) {
        RequestJobs(kJobDrain);
    }
}

namespace {

esp_err_t SendJson(httpd_req_t* request, int status, const std::string& body)
{
    httpd_resp_set_status(request, status == 200 ? HTTPD_200 : HTTPD_400);
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_send(request, body.c_str(), body.size());
}

std::string SettingsJson()
{
    const Settings settings = GetSettings();
    std::string url;
    AppendEscaped(&url, settings.url);
    return std::string("{\"enabled\":") + (settings.enabled ? "true" : "false") +
           ",\"has_url\":" + (settings.has_url ? "true" : "false") +
           ",\"has_key\":" + (settings.has_key ? "true" : "false") + ",\"url\":\"" + url +
           "\",\"key_last4\":\"" + settings.key_last4 + "\"}";
}

esp_err_t HandleGet(httpd_req_t* request)
{
    const std::string body = SettingsJson();
    return SendJson(request, 200, body);
}

esp_err_t HandlePatch(httpd_req_t* request)
{
    if (request == nullptr || request->content_len <= 0 || request->content_len > 1024) {
        return SendJson(request, 400, "{\"error\":\"bad_body\"}");
    }
    std::string raw(static_cast<size_t>(request->content_len), '\0');
    int received = 0;
    while (received < request->content_len) {
        const int n = httpd_req_recv(request, raw.data() + received,
                                     static_cast<size_t>(request->content_len - received));
        if (n <= 0) {
            return SendJson(request, 400, "{\"error\":\"bad_body\"}");
        }
        received += n;
    }
    cJSON* root = cJSON_ParseWithLength(raw.c_str(), raw.size());
    if (root == nullptr) {
        return SendJson(request, 400, "{\"error\":\"bad_json\"}");
    }
    const std::string* url = nullptr;
    const std::string* key = nullptr;
    const bool* enabled = nullptr;
    std::string url_value;
    std::string key_value;
    bool enabled_value = false;
    bool clear_key = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "clear_key"));
    cJSON* url_json = cJSON_GetObjectItemCaseSensitive(root, "url");
    if (cJSON_IsString(url_json) && url_json->valuestring != nullptr) {
        url_value = url_json->valuestring;
        url = &url_value;
    }
    cJSON* key_json = cJSON_GetObjectItemCaseSensitive(root, "key");
    if (cJSON_IsString(key_json) && key_json->valuestring != nullptr) {
        key_value = key_json->valuestring;
        key = &key_value;
    }
    cJSON* enabled_json = cJSON_GetObjectItemCaseSensitive(root, "enabled");
    if (cJSON_IsBool(enabled_json)) {
        enabled_value = cJSON_IsTrue(enabled_json);
        enabled = &enabled_value;
    }
    cJSON_Delete(root);
    if (ApplySettings(url, key, enabled, clear_key) != ESP_OK) {
        return SendJson(request, 400, "{\"error\":\"nvs\"}");
    }
    return SendJson(request, 200, SettingsJson());
}

esp_err_t HandleTest(httpd_req_t* request)
{
    RequestTest();
    return SendJson(request, 200, "{\"started\":true}");
}

}  // namespace

void RegisterPortalRoutes(httpd_handle_t server)
{
    if (server == nullptr) {
        return;
    }
    httpd_uri_t get = {};
    get.uri = "/api/settings/todoist";
    get.method = HTTP_GET;
    get.handler = HandleGet;
    httpd_uri_t patch = {};
    patch.uri = "/api/settings/todoist";
    patch.method = HTTP_PATCH;
    patch.handler = HandlePatch;
    httpd_uri_t test = {};
    test.uri = "/api/settings/todoist/test";
    test.method = HTTP_POST;
    test.handler = HandleTest;
    (void)httpd_register_uri_handler(server, &get);
    (void)httpd_register_uri_handler(server, &patch);
    (void)httpd_register_uri_handler(server, &test);
}

}  // namespace todoist_service
