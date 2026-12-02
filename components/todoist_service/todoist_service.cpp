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
constexpr uint8_t kJobPromote = 8;

// Retained copies live in PSRAM. malloc() of 2048 bytes or less stays in
// internal RAM, and that region is also what lwIP's tcpip task needs for DMA.
struct PodInbox {
    char id[48];
    char content[121];
    char due[16];
    int8_t priority;
};

struct PodPending {
    uint8_t close;
    char recording_id[48];
    char request_id[40];
    char todoist_id[48];
    char text[501];
};

constexpr size_t kMaxInbox = 30;
constexpr size_t kFileBytes = 24 * 1024;
constexpr size_t kPsramCaps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;

std::mutex s_mutex;
bool s_initialized = false;
bool s_enabled_flag = false;
bool s_network_up = false;
char* s_url = nullptr;
char* s_key = nullptr;
int64_t s_last_sync_unix = 0;
int64_t s_last_refresh_us = 0;
char* s_last_error = nullptr;
PodInbox* s_inbox = nullptr;
size_t s_inbox_count = 0;
PodPending* s_pending = nullptr;
size_t s_pending_count = 0;
std::atomic<uint8_t> s_jobs{0};
std::atomic<bool> s_worker{false};

struct PromoteSlot {
    char recording_id[64] = {};
    char request_id[40] = {};
    char text[kMaxText + 1] = {};
};
PromoteSlot* s_promote = nullptr;
std::atomic<bool> s_disk_loaded{false};
std::atomic<bool> s_load_started{false};
std::atomic<bool> s_portal{false};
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
    return s_enabled_flag && s_url != nullptr && s_url[0] != '\0' && s_key != nullptr &&
           s_key[0] != '\0';
}

void SetPsramString(char** slot, const char* value)
{
    if (slot == nullptr) {
        return;
    }
    heap_caps_free(*slot);
    *slot = nullptr;
    if (value == nullptr || value[0] == '\0') {
        return;
    }
    const size_t n = std::strlen(value);
    char* copy = static_cast<char*>(heap_caps_malloc(n + 1, kPsramCaps));
    if (copy == nullptr) {
        ESP_LOGW(kTag, "Todoist PSRAM string alloc failed bytes=%u", static_cast<unsigned>(n + 1));
        return;
    }
    std::memcpy(copy, value, n + 1);
    *slot = copy;
}

bool EnsureSlabsLocked()
{
    if (s_inbox == nullptr) {
        s_inbox = static_cast<PodInbox*>(heap_caps_calloc(kMaxInbox, sizeof(PodInbox), kPsramCaps));
    }
    if (s_pending == nullptr) {
        s_pending = static_cast<PodPending*>(
            heap_caps_calloc(kMaxPending, sizeof(PodPending), kPsramCaps));
    }
    return s_inbox != nullptr && s_pending != nullptr;
}

void LogHeap(const char* where)
{
    ESP_LOGI(kTag, "Todoist heap (%s): int_free=%u int_largest=%u dma_free=%u dma_largest=%u",
             where,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(
                 heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_DMA)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA)));
}

bool PortalBlocks()
{
    return s_portal.load() || wifi_service::IsAccessPointMode();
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

void TruncateText(const char* text, char* out, size_t out_len)
{
    if (out == nullptr || out_len == 0) {
        return;
    }
    out[0] = '\0';
    if (text == nullptr) {
        return;
    }
    size_t count = 0;
    while (text[count] != '\0' && count < 30 && count + 1 < out_len) {
        const char ch = text[count];
        out[count] = (ch == '\n' || ch == '\r') ? ' ' : ch;
        ++count;
    }
    out[count] = '\0';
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
    char* body = nullptr;
    char error[24] = {};

    ~HttpResult() { heap_caps_free(body); }
    HttpResult() = default;
    HttpResult(const HttpResult&) = delete;
    HttpResult& operator=(const HttpResult&) = delete;
    HttpResult(HttpResult&& other) noexcept
        : status(other.status), bytes(other.bytes), body(other.body)
    {
        std::memcpy(error, other.error, sizeof(error));
        other.body = nullptr;
        other.error[0] = '\0';
    }
    HttpResult& operator=(HttpResult&& other) noexcept
    {
        if (this != &other) {
            heap_caps_free(body);
            status = other.status;
            bytes = other.bytes;
            body = other.body;
            std::memcpy(error, other.error, sizeof(error));
            other.body = nullptr;
        }
        return *this;
    }
};

void SetError(HttpResult* result, const char* text)
{
    if (result == nullptr) {
        return;
    }
    std::snprintf(result->error, sizeof(result->error), "%s", text != nullptr ? text : "");
}

HttpResult HttpRequest(const char* url, const char* key, bool post, const char* payload,
                       const char* request_id)
{
    HttpResult result = {};
    HttpBody body = {};
    body.cap = kMaxBodyBytes + 1;
    body.data = static_cast<char*>(heap_caps_malloc(body.cap, kPsramCaps));
    if (body.data == nullptr || url == nullptr) {
        SetError(&result, "no_mem");
        heap_caps_free(body.data);
        body.data = nullptr;
        return result;
    }
    body.data[0] = '\0';

    ApPause pause;
    esp_http_client_config_t config = {};
    config.url = url;
    config.method = post ? HTTP_METHOD_POST : HTTP_METHOD_GET;
    config.timeout_ms = kHttpTimeoutMs;
    // Larger than SPIRAM_MALLOC_ALWAYSINTERNAL so the client buffer prefers PSRAM.
    config.buffer_size = 4096;
    config.buffer_size_tx = 4096;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.event_handler = &HttpEvent;
    config.user_data = &body;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        heap_caps_free(body.data);
        SetError(&result, "http_init");
        return result;
    }
    if (key != nullptr && key[0] != '\0') {
        esp_http_client_set_header(client, "X-Device-Key", key);
    }
    esp_http_client_set_header(client, "Accept", "application/json");
    esp_http_client_set_header(client, "User-Agent", "folloup-sticky");
    if (post) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        if (request_id != nullptr && request_id[0] != '\0') {
            esp_http_client_set_header(client, "X-Request-Id", request_id);
        }
        const char* field = payload != nullptr ? payload : "";
        esp_http_client_set_post_field(client, field, static_cast<int>(std::strlen(field)));
    }
    const esp_err_t err = esp_http_client_perform(client);
    result.status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    result.bytes = body.used;
    result.body = body.data;
    if (err != ESP_OK) {
        SetError(&result, "transport");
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

bool CopyJsonStringCap(const char* value, char* out, size_t out_len, size_t max_chars)
{
    if (out == nullptr || out_len == 0) {
        return false;
    }
    out[0] = '\0';
    if (value == nullptr) {
        return false;
    }
    while (*value == ' ') {
        ++value;
    }
    if (*value != '"') {
        return false;
    }
    ++value;
    size_t n = 0;
    const size_t limit = std::min(out_len - 1, max_chars);
    while (*value != '\0' && *value != '"') {
        char ch = *value++;
        if (ch == '\\' && *value != '\0') {
            const char esc = *value++;
            ch = esc == 'n' ? ' ' : esc;
        }
        if (n < limit) {
            out[n++] = ch;
        }
    }
    out[n] = '\0';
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

void ParseInboxTasks(const char* body, PodInbox* out, size_t* count)
{
    if (count != nullptr) {
        *count = 0;
    }
    if (body == nullptr || out == nullptr || count == nullptr) {
        return;
    }
    const char* tasks = FindKey(body, "tasks");
    if (tasks == nullptr) {
        return;
    }
    const char* cursor = std::strchr(tasks, '[');
    if (cursor == nullptr) {
        return;
    }
    ++cursor;
    while (*count < kMaxInbox && (cursor = std::strchr(cursor, '{')) != nullptr) {
        const char* end = std::strchr(cursor, '}');
        if (end == nullptr) {
            break;
        }
        char object[320] = {};
        const size_t n = std::min(sizeof(object) - 1, static_cast<size_t>(end - cursor + 1));
        std::memcpy(object, cursor, n);
        PodInbox item = {};
        CopyJsonStringCap(FindKey(object, "id"), item.id, sizeof(item.id), sizeof(item.id) - 1);
        CopyJsonStringCap(FindKey(object, "c"), item.content, sizeof(item.content), 120);
        CopyJsonStringCap(FindKey(object, "d"), item.due, sizeof(item.due), sizeof(item.due) - 1);
        item.priority = static_cast<int8_t>(CopyJsonInt(FindKey(object, "p"), 1));
        if (item.priority < 1 || item.priority > 4) {
            item.priority = 1;
        }
        if (item.id[0] != '\0') {
            out[(*count)++] = item;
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

struct Writer {
    char* data = nullptr;
    size_t len = 0;
    size_t cap = 0;
    bool ok = false;
};

Writer MakeWriter(size_t cap)
{
    Writer writer = {};
    writer.data = static_cast<char*>(heap_caps_malloc(cap, kPsramCaps));
    writer.cap = writer.data != nullptr ? cap : 0;
    writer.ok = writer.data != nullptr;
    if (writer.data != nullptr && cap > 0) {
        writer.data[0] = '\0';
    }
    return writer;
}

bool WriteRaw(Writer* writer, const char* text)
{
    if (writer == nullptr || !writer->ok || text == nullptr) {
        if (writer != nullptr) {
            writer->ok = false;
        }
        return false;
    }
    const size_t n = std::strlen(text);
    if (writer->len + n >= writer->cap) {
        writer->ok = false;
        return false;
    }
    std::memcpy(writer->data + writer->len, text, n);
    writer->len += n;
    writer->data[writer->len] = '\0';
    return true;
}

bool WriteEscaped(Writer* writer, const char* text)
{
    if (text == nullptr) {
        return writer != nullptr && writer->ok;
    }
    for (const unsigned char* cursor = reinterpret_cast<const unsigned char*>(text); *cursor != 0;
         ++cursor) {
        const unsigned char ch = *cursor;
        char one[3] = {};
        if (ch == '"' || ch == '\\') {
            one[0] = '\\';
            one[1] = static_cast<char>(ch);
        } else if (ch == '\n' || ch == '\r' || ch < 0x20) {
            one[0] = ' ';
        } else {
            one[0] = static_cast<char>(ch);
        }
        if (!WriteRaw(writer, one)) {
            return false;
        }
    }
    return true;
}

char* SerializePending(size_t* out_len)
{
    if (out_len != nullptr) {
        *out_len = 0;
    }
    Writer writer = MakeWriter(kFileBytes + 1);
    if (!WriteRaw(&writer, "{\"items\":[")) {
        heap_caps_free(writer.data);
        return nullptr;
    }
    for (size_t i = 0; i < s_pending_count; ++i) {
        if (i != 0 && !WriteRaw(&writer, ",")) {
            break;
        }
        const PodPending& item = s_pending[i];
        if (item.close != 0) {
            if (!WriteRaw(&writer, "{\"op\":\"close\",\"tid\":\"") ||
                !WriteEscaped(&writer, item.todoist_id) || !WriteRaw(&writer, "\"}")) {
                break;
            }
        } else if (!WriteRaw(&writer, "{\"op\":\"send\",\"rid\":\"") ||
                   !WriteEscaped(&writer, item.recording_id) ||
                   !WriteRaw(&writer, "\",\"uuid\":\"") || !WriteEscaped(&writer, item.request_id) ||
                   !WriteRaw(&writer, "\",\"text\":\"") || !WriteEscaped(&writer, item.text) ||
                   !WriteRaw(&writer, "\"}")) {
            break;
        }
    }
    if (!writer.ok || !WriteRaw(&writer, "]}")) {
        heap_caps_free(writer.data);
        return nullptr;
    }
    if (out_len != nullptr) {
        *out_len = writer.len;
    }
    return writer.data;
}

char* SerializeInbox(int64_t synced, const PodInbox* items, size_t count, size_t* out_len)
{
    if (out_len != nullptr) {
        *out_len = 0;
    }
    Writer writer = MakeWriter(kFileBytes + 1);
    char head[48] = {};
    std::snprintf(head, sizeof(head), "{\"synced\":%lld,\"tasks\":[", static_cast<long long>(synced));
    if (!WriteRaw(&writer, head)) {
        heap_caps_free(writer.data);
        return nullptr;
    }
    for (size_t i = 0; i < count; ++i) {
        if (i != 0 && !WriteRaw(&writer, ",")) {
            break;
        }
        char priority[8] = {};
        std::snprintf(priority, sizeof(priority), "%d", static_cast<int>(items[i].priority));
        if (!WriteRaw(&writer, "{\"id\":\"") || !WriteEscaped(&writer, items[i].id) ||
            !WriteRaw(&writer, "\",\"c\":\"") || !WriteEscaped(&writer, items[i].content) ||
            !WriteRaw(&writer, "\",\"d\":\"") || !WriteEscaped(&writer, items[i].due) ||
            !WriteRaw(&writer, "\",\"p\":") || !WriteRaw(&writer, priority) ||
            !WriteRaw(&writer, "}")) {
            break;
        }
    }
    if (!writer.ok || !WriteRaw(&writer, "]}")) {
        heap_caps_free(writer.data);
        return nullptr;
    }
    if (out_len != nullptr) {
        *out_len = writer.len;
    }
    return writer.data;
}

struct FileIo {
    const char* path = nullptr;
    const char* payload = nullptr;
    size_t payload_len = 0;
    char* loaded = nullptr;
    size_t loaded_len = 0;
    bool write = false;
    bool ok = false;
};

esp_err_t FileIoOnMounted(const char* mount, void* raw)
{
    auto* io = static_cast<FileIo*>(raw);
    if (mount == nullptr || io == nullptr || io->path == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[160] = {};
    if (std::snprintf(path, sizeof(path), "%s/todoist", mount) >= static_cast<int>(sizeof(path))) {
        return ESP_FAIL;
    }
    if (mkdir(path, 0775) != 0 && errno != EEXIST) {
        return ESP_FAIL;
    }
    if (std::snprintf(path, sizeof(path), "%s/todoist/%s", mount, io->path) >=
        static_cast<int>(sizeof(path))) {
        return ESP_FAIL;
    }
    if (io->write) {
        FILE* file = std::fopen(path, "wb");
        if (file == nullptr) {
            return ESP_FAIL;
        }
        const size_t n = io->payload != nullptr ? io->payload_len : 0;
        const bool wrote = n == 0 || std::fwrite(io->payload, 1, n, file) == n;
        std::fclose(file);
        io->ok = wrote;
        return wrote ? ESP_OK : ESP_FAIL;
    }
    FILE* file = std::fopen(path, "rb");
    if (file == nullptr) {
        io->ok = true;
        return ESP_OK;
    }
    io->loaded = static_cast<char*>(heap_caps_malloc(kFileBytes + 1, kPsramCaps));
    if (io->loaded == nullptr) {
        std::fclose(file);
        return ESP_ERR_NO_MEM;
    }
    io->loaded_len = std::fread(io->loaded, 1, kFileBytes, file);
    io->loaded[io->loaded_len] = '\0';
    std::fclose(file);
    io->ok = true;
    return ESP_OK;
}

bool SaveNamed(const char* name, const char* payload, size_t payload_len)
{
    FileIo io = {};
    io.path = name;
    io.payload = payload;
    io.payload_len = payload_len;
    io.write = true;
    (void)storage_service::RunWithMountedFilesystem(FileIoOnMounted, &io);
    return io.ok;
}

struct NamedSave {
    char name[16];
    char* payload;
    size_t len;
};

void NamedSaveOnStorage(void* arg)
{
    auto* save = static_cast<NamedSave*>(arg);
    if (save == nullptr) {
        return;
    }
    (void)SaveNamed(save->name, save->payload, save->len);
    heap_caps_free(save->payload);
    heap_caps_free(save);
}

// File bytes stay in PSRAM. The storage worker (internal stack) does the flash write.
void QueueNamedSave(const char* name, char* payload, size_t len)
{
    if (payload == nullptr) {
        return;
    }
    auto* save = static_cast<NamedSave*>(heap_caps_calloc(1, sizeof(NamedSave), kPsramCaps));
    if (save == nullptr) {
        heap_caps_free(payload);
        ESP_LOGW(kTag, "Todoist save alloc failed");
        return;
    }
    std::snprintf(save->name, sizeof(save->name), "%s", name != nullptr ? name : "");
    save->payload = payload;
    save->len = len;
    if (storage_service::Defer(NamedSaveOnStorage, save) != ESP_OK) {
        ESP_LOGW(kTag, "Todoist save deferred failed name=%s", save->name);
        heap_caps_free(save->payload);
        heap_caps_free(save);
    }
}

char* LoadNamed(const char* name, size_t* out_len)
{
    if (out_len != nullptr) {
        *out_len = 0;
    }
    FileIo io = {};
    io.path = name;
    (void)storage_service::RunWithMountedFilesystem(FileIoOnMounted, &io);
    if (out_len != nullptr) {
        *out_len = io.loaded_len;
    }
    return io.loaded;
}

void ParsePending(const char* body, PodPending* out, size_t* count)
{
    if (count != nullptr) {
        *count = 0;
    }
    if (body == nullptr || out == nullptr || count == nullptr) {
        return;
    }
    const char* cursor = body;
    while (*count < kMaxPending && (cursor = std::strchr(cursor, '{')) != nullptr) {
        const char* end = std::strchr(cursor, '}');
        if (end == nullptr) {
            break;
        }
        char object[1200] = {};
        const size_t n = std::min(sizeof(object) - 1, static_cast<size_t>(end - cursor + 1));
        std::memcpy(object, cursor, n);
        PodPending item = {};
        char op[8] = {};
        CopyJsonStringCap(FindKey(object, "op"), op, sizeof(op), sizeof(op) - 1);
        item.close = std::strcmp(op, "close") == 0 ? 1 : 0;
        CopyJsonStringCap(FindKey(object, "rid"), item.recording_id, sizeof(item.recording_id),
                          sizeof(item.recording_id) - 1);
        CopyJsonStringCap(FindKey(object, "uuid"), item.request_id, sizeof(item.request_id),
                          sizeof(item.request_id) - 1);
        CopyJsonStringCap(FindKey(object, "tid"), item.todoist_id, sizeof(item.todoist_id),
                          sizeof(item.todoist_id) - 1);
        CopyJsonStringCap(FindKey(object, "text"), item.text, sizeof(item.text), kMaxText);
        const bool keep = (item.close != 0 && item.todoist_id[0] != '\0') ||
                          (item.close == 0 && item.recording_id[0] != '\0' &&
                           item.request_id[0] != '\0');
        if (keep) {
            out[(*count)++] = item;
        }
        cursor = end + 1;
    }
}

bool PendingHasRecording(const char* recording_id)
{
    if (recording_id == nullptr || s_pending == nullptr) {
        return false;
    }
    for (size_t i = 0; i < s_pending_count; ++i) {
        if (s_pending[i].close == 0 && std::strcmp(s_pending[i].recording_id, recording_id) == 0) {
            return true;
        }
    }
    return false;
}

bool PendingHasClose(const char* todoist_id)
{
    if (todoist_id == nullptr || s_pending == nullptr) {
        return false;
    }
    for (size_t i = 0; i < s_pending_count; ++i) {
        if (s_pending[i].close != 0 && std::strcmp(s_pending[i].todoist_id, todoist_id) == 0) {
            return true;
        }
    }
    return false;
}

void PersistPending()
{
    char* json = nullptr;
    size_t len = 0;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_disk_loaded.load()) {
            return;
        }
        json = SerializePending(&len);
    }
    if (json != nullptr) {
        QueueNamedSave("pending.json", json, len);
    }
}

void KickWorker();

const char* HttpError(const HttpResult& http, char* fallback, size_t fallback_len)
{
    if (http.error[0] != '\0') {
        return http.error;
    }
    if (!CopyJsonStringCap(FindKey(http.body, "error"), fallback, fallback_len, 47)) {
        fallback[0] = '\0';
    }
    return fallback[0] != '\0' ? fallback : "http";
}

char* QuickPayload(const char* text)
{
    Writer writer = MakeWriter(kMaxText + 32);
    if (!WriteRaw(&writer, "{\"text\":\"") || !WriteEscaped(&writer, text) ||
        !WriteRaw(&writer, "\"}")) {
        heap_caps_free(writer.data);
        return nullptr;
    }
    return writer.data;
}

void DrainQueue(const char* base, const char* key)
{
    PodPending* items = static_cast<PodPending*>(
        heap_caps_calloc(kMaxPending, sizeof(PodPending), kPsramCaps));
    PodPending* keep =
        static_cast<PodPending*>(heap_caps_calloc(kMaxPending, sizeof(PodPending), kPsramCaps));
    if (items == nullptr || keep == nullptr || base == nullptr) {
        heap_caps_free(items);
        heap_caps_free(keep);
        return;
    }
    size_t count = 0;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        count = s_pending_count;
        if (s_pending != nullptr && count > 0) {
            std::memcpy(items, s_pending, count * sizeof(PodPending));
        }
    }
    struct LinkItem {
        char recording_id[48];
        char request_id[40];
        char todoist_id[48];
    };
    struct LinkBatch {
        size_t count;
        LinkItem item[kMaxPending];
    };
    auto* links = static_cast<LinkBatch*>(heap_caps_calloc(1, sizeof(LinkBatch), kPsramCaps));
    size_t keep_count = 0;
    bool stop = false;
    for (size_t i = 0; i < count; ++i) {
        const PodPending& item = items[i];
        if (stop) {
            keep[keep_count++] = item;
            continue;
        }
        if (item.close != 0) {
            char url[320] = {};
            std::snprintf(url, sizeof(url), "%s/v1/tasks/%s/close", base, item.todoist_id);
            const HttpResult http = HttpRequest(url, key, true, "{}", nullptr);
            const bool gone = JsonBool(http.body, "gone");
            const bool ok = http.status >= 200 && http.status < 300 &&
                            (JsonBool(http.body, "ok") || gone);
            char shown[16] = {};
            std::snprintf(shown, sizeof(shown), "%.8s", item.todoist_id);
            if (ok) {
                ESP_LOGI(kTag, "Todoist close ok id=%s http=%d bytes=%u gone=%d", shown,
                         http.status, static_cast<unsigned>(http.bytes), gone ? 1 : 0);
            } else {
                char fallback[48] = {};
                const char* error = HttpError(http, fallback, sizeof(fallback));
                ESP_LOGW(kTag, "Todoist close fail id=%s http=%d bytes=%u error=%s", shown,
                         http.status, static_cast<unsigned>(http.bytes), error);
                {
                    std::lock_guard<std::mutex> lock(s_mutex);
                    SetPsramString(&s_last_error, error);
                }
                keep[keep_count++] = item;
                if (http.status == 0 || http.status == 401) {
                    stop = true;
                }
            }
            continue;
        }
        char* payload = QuickPayload(item.text);
        char url[320] = {};
        std::snprintf(url, sizeof(url), "%s/v1/tasks/quick", base);
        const HttpResult http = HttpRequest(url, key, true, payload, item.request_id);
        heap_caps_free(payload);
        char created[48] = {};
        CopyJsonStringCap(FindKey(http.body, "id"), created, sizeof(created), sizeof(created) - 1);
        char preview[40] = {};
        TruncateText(item.text, preview, sizeof(preview));
        if (http.status >= 200 && http.status < 300 && created[0] != '\0') {
            if (links != nullptr && links->count < kMaxPending) {
                LinkItem& link = links->item[links->count++];
                std::snprintf(link.recording_id, sizeof(link.recording_id), "%s", item.recording_id);
                std::snprintf(link.request_id, sizeof(link.request_id), "%s", item.request_id);
                std::snprintf(link.todoist_id, sizeof(link.todoist_id), "%s", created);
            }
            ESP_LOGI(kTag, "Todoist send ok http=%d bytes=%u id=%.8s text=\"%s\"", http.status,
                     static_cast<unsigned>(http.bytes), created, preview);
        } else {
            char fallback[48] = {};
            const char* error = HttpError(http, fallback, sizeof(fallback));
            ESP_LOGW(kTag, "Todoist send fail http=%d bytes=%u error=%s text=\"%s\"", http.status,
                     static_cast<unsigned>(http.bytes), error, preview);
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                SetPsramString(&s_last_error, error);
            }
            keep[keep_count++] = item;
            if (http.status == 0 || http.status == 401) {
                stop = true;
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_pending != nullptr) {
            std::memcpy(s_pending, keep, keep_count * sizeof(PodPending));
            s_pending_count = keep_count;
        }
    }
    heap_caps_free(items);
    heap_caps_free(keep);
    if (links != nullptr && links->count > 0) {
        if (storage_service::Defer(
                [](void* arg) {
                    auto* batch = static_cast<LinkBatch*>(arg);
                    if (batch == nullptr) {
                        return;
                    }
                    for (size_t i = 0; i < batch->count; ++i) {
                        (void)recording_archive_service::SetRecordingTodoistLink(
                            batch->item[i].recording_id, batch->item[i].request_id,
                            batch->item[i].todoist_id);
                    }
                    heap_caps_free(batch);
                },
                links) != ESP_OK) {
            heap_caps_free(links);
        }
    } else {
        heap_caps_free(links);
    }
    PersistPending();
}

void RefreshInbox(const char* base, const char* key, bool from_test, Event* event)
{
    char url[320] = {};
    std::snprintf(url, sizeof(url), "%s/v1/inbox?limit=30", base != nullptr ? base : "");
    const HttpResult http = HttpRequest(url, key, false, nullptr, nullptr);
    PodInbox* tasks =
        static_cast<PodInbox*>(heap_caps_calloc(kMaxInbox, sizeof(PodInbox), kPsramCaps));
    size_t task_count = 0;
    if (tasks != nullptr) {
        ParseInboxTasks(http.body, tasks, &task_count);
    }
    char fallback[48] = {};
    const bool has_error = http.error[0] != '\0' ||
                           (http.body != nullptr && FindKey(http.body, "error") != nullptr &&
                            CopyJsonStringCap(FindKey(http.body, "error"), fallback, sizeof(fallback),
                                              47));
    const bool ok = tasks != nullptr && http.status >= 200 && http.status < 300 && !has_error &&
                    http.body != nullptr && std::strstr(http.body, "\"tasks\"") != nullptr;
    if (!ok) {
        const char* error = HttpError(http, fallback, sizeof(fallback));
        ESP_LOGW(kTag, "Todoist sync fail http=%d bytes=%u error=%s", http.status,
                 static_cast<unsigned>(http.bytes), error);
        std::lock_guard<std::mutex> lock(s_mutex);
        SetPsramString(&s_last_error, error);
        if (from_test && event != nullptr) {
            event->message = std::string("Todoist: ") + (s_last_error != nullptr ? s_last_error : error);
        }
        heap_caps_free(tasks);
        return;
    }
    const int64_t now = static_cast<int64_t>(time(nullptr));
    size_t json_len = 0;
    char* json = SerializeInbox(now, tasks, task_count, &json_len);
    if (json != nullptr) {
        QueueNamedSave("inbox.json", json, json_len);
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (EnsureSlabsLocked()) {
            std::memcpy(s_inbox, tasks, task_count * sizeof(PodInbox));
            s_inbox_count = task_count;
        }
        s_last_sync_unix = now;
        s_last_refresh_us = esp_timer_get_time();
        SetPsramString(&s_last_error, nullptr);
    }
    ESP_LOGI(kTag, "Todoist sync ok http=%d bytes=%u tasks=%u", http.status,
             static_cast<unsigned>(http.bytes), static_cast<unsigned>(task_count));
    heap_caps_free(tasks);
    if (event != nullptr) {
        event->inbox_changed = true;
        if (from_test) {
            event->message = "Todoist ok: " + std::to_string(task_count);
        }
    }
}

void RunPromote(const char* base, const char* key, Event* event)
{
    PromoteSlot job = {};
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_promote == nullptr || s_promote->recording_id[0] == '\0') {
            return;
        }
        job = *s_promote;
        s_promote->recording_id[0] = '\0';
        s_promote->text[0] = '\0';
    }
    if (event == nullptr) {
        return;
    }
    if (!wifi_service::IsConnected()) {
        event->promote = PromoteOutcome::kOffline;
        return;
    }
    char* payload = QuickPayload(job.text);
    char url[320] = {};
    std::snprintf(url, sizeof(url), "%s/v1/tasks/quick", base != nullptr ? base : "");
    const HttpResult http = HttpRequest(url, key, true, payload, job.request_id);
    heap_caps_free(payload);
    char created[48] = {};
    CopyJsonStringCap(FindKey(http.body, "id"), created, sizeof(created), sizeof(created) - 1);
    char preview[40] = {};
    TruncateText(job.text, preview, sizeof(preview));
    if (http.status == 0) {
        ESP_LOGW(kTag, "Todoist promote offline text=\"%s\"", preview);
        event->promote = PromoteOutcome::kOffline;
        return;
    }
    if (http.status < 200 || http.status >= 300 || created[0] == '\0') {
        ESP_LOGW(kTag, "Todoist promote fail http=%d text=\"%s\"", http.status, preview);
        event->promote = PromoteOutcome::kFailed;
        return;
    }
    ESP_LOGI(kTag, "Todoist promote ok http=%d id=%.8s text=\"%s\"", http.status, created, preview);
    // Marking complete refreshes the archive, which writes NVS. That cannot run on this
    // PSRAM stack: disabling the flash cache would fault the stack.
    struct PromoteDone {
        char recording_id[64];
        char request_id[40];
        char todoist_id[48];
    };
    auto* done = static_cast<PromoteDone*>(heap_caps_calloc(1, sizeof(PromoteDone), kPsramCaps));
    if (done == nullptr) {
        event->promote = PromoteOutcome::kFailed;
        return;
    }
    std::snprintf(done->recording_id, sizeof(done->recording_id), "%s", job.recording_id);
    std::snprintf(done->request_id, sizeof(done->request_id), "%s", job.request_id);
    std::snprintf(done->todoist_id, sizeof(done->todoist_id), "%s", created);
    if (storage_service::Defer(
            [](void* arg) {
                auto* saved = static_cast<PromoteDone*>(arg);
                if (saved == nullptr) {
                    return;
                }
                (void)recording_archive_service::SetRecordingTodoistLink(
                    saved->recording_id, saved->request_id, saved->todoist_id);
                (void)recording_archive_service::MarkRecordingCompleted(saved->recording_id, true);
                heap_caps_free(saved);
            },
            done) != ESP_OK) {
        heap_caps_free(done);
        event->promote = PromoteOutcome::kFailed;
        return;
    }
    RefreshInbox(base, key, false, event);
    event->promote = PromoteOutcome::kSent;
}

void Worker(void*)
{
    LogHeap("worker start");
    for (;;) {
        const uint8_t jobs = s_jobs.exchange(0);
        if (jobs == 0) {
            break;
        }
        if (PortalBlocks()) {
            s_jobs.fetch_or(jobs);
            ESP_LOGI(kTag, "Todoist deferred portal jobs=0x%x", jobs);
            LogHeap("deferred portal");
            break;
        }
        char url[256] = {};
        char key[128] = {};
        bool enabled = false;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            if (s_url != nullptr) {
                std::snprintf(url, sizeof(url), "%s", s_url);
            }
            if (s_key != nullptr) {
                std::snprintf(key, sizeof(key), "%s", s_key);
            }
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
            if ((jobs & kJobPromote) != 0) {
                event.promote = enabled ? PromoteOutcome::kOffline : PromoteOutcome::kFailed;
                Notify(event);
            }
            continue;
        }
        if ((jobs & kJobTest) != 0) {
            char health_url[320] = {};
            std::snprintf(health_url, sizeof(health_url), "%s/v1/health", url);
            const HttpResult health = HttpRequest(health_url, nullptr, false, nullptr, nullptr);
            const bool health_ok =
                health.status >= 200 && health.status < 300 && JsonBool(health.body, "ok");
            ESP_LOGI(kTag, "Todoist health http=%d bytes=%u ok=%d", health.status,
                     static_cast<unsigned>(health.bytes), health_ok ? 1 : 0);
            event.test_finished = true;
            if (!health_ok) {
                event.message = "Todoist: health failed";
                std::lock_guard<std::mutex> lock(s_mutex);
                SetPsramString(&s_last_error, "health_failed");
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
        if ((jobs & kJobPromote) != 0) {
            RunPromote(url, key, &event);
        }
        if (event.test_finished || event.inbox_changed ||
            event.promote != PromoteOutcome::kNone) {
            Notify(event);
        }
    }
    LogHeap("worker end");
    s_worker.store(false);
    if (s_jobs.load() != 0 && !PortalBlocks()) {
        KickWorker();
    }
    vTaskDeleteWithCaps(nullptr);
}

void KickWorker()
{
    if (PortalBlocks()) {
        ESP_LOGI(kTag, "Todoist deferred portal");
        LogHeap("deferred portal");
        return;
    }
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
    LogHeap("disk load start");
    size_t pending_len = 0;
    size_t inbox_len = 0;
    char* pending_body = LoadNamed("pending.json", &pending_len);
    char* inbox_body = LoadNamed("inbox.json", &inbox_len);
    PodPending* disk_pending = static_cast<PodPending*>(
        heap_caps_calloc(kMaxPending, sizeof(PodPending), kPsramCaps));
    PodInbox* disk_inbox =
        static_cast<PodInbox*>(heap_caps_calloc(kMaxInbox, sizeof(PodInbox), kPsramCaps));
    size_t disk_pending_n = 0;
    size_t disk_inbox_n = 0;
    if (disk_pending != nullptr) {
        ParsePending(pending_body, disk_pending, &disk_pending_n);
    }
    if (disk_inbox != nullptr && inbox_body != nullptr && inbox_body[0] != '\0') {
        ParseInboxTasks(inbox_body, disk_inbox, &disk_inbox_n);
    }
    int64_t synced = 0;
    const char* synced_field = FindKey(inbox_body, "synced");
    if (synced_field != nullptr) {
        synced = std::atoll(synced_field);
    }
    heap_caps_free(pending_body);
    heap_caps_free(inbox_body);
    bool kick = false;
    bool persist = false;
    unsigned pending_n = 0;
    unsigned inbox_n = 0;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        const bool slabs = EnsureSlabsLocked();
        persist = slabs && s_pending_count > 0;
        if (slabs && disk_pending != nullptr) {
            for (size_t i = 0; i < disk_pending_n && s_pending_count < kMaxPending; ++i) {
                const PodPending& item = disk_pending[i];
                const bool exists = item.close != 0 ? PendingHasClose(item.todoist_id)
                                                    : PendingHasRecording(item.recording_id);
                if (!exists) {
                    s_pending[s_pending_count++] = item;
                }
            }
        }
        if (slabs && s_inbox_count == 0 && disk_inbox_n > 0) {
            std::memcpy(s_inbox, disk_inbox, disk_inbox_n * sizeof(PodInbox));
            s_inbox_count = disk_inbox_n;
            s_last_sync_unix = synced;
        }
        s_disk_loaded.store(true);
        pending_n = static_cast<unsigned>(s_pending_count);
        inbox_n = static_cast<unsigned>(s_inbox_count);
        kick = s_pending_count > 0 && s_network_up;
    }
    heap_caps_free(disk_pending);
    heap_caps_free(disk_inbox);
    if (persist) {
        PersistPending();
    }
    ESP_LOGI(kTag, "Todoist disk load end pending=%u inbox=%u", pending_n, inbox_n);
    LogHeap("disk load end");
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
        const std::string url = Trim(ReadNvsString(handle, kNvsUrl));
        const std::string key = ReadNvsString(handle, kNvsKey);
        SetPsramString(&s_url, url.c_str());
        SetPsramString(&s_key, key.c_str());
        uint8_t enabled = 0;
        if (nvs_get_u8(handle, kNvsEnabled, &enabled) == ESP_OK) {
            s_enabled_flag = enabled != 0;
        }
        nvs_close(handle);
    }
    s_initialized = true;
    ESP_LOGI(kTag, "Todoist init end enabled=%d url=%d key=%d disk=deferred",
             EnabledLocked() ? 1 : 0, s_url != nullptr ? 1 : 0, s_key != nullptr ? 1 : 0);
    LogHeap("init end");
}

void SetEventHandler(EventHandler handler, void* context)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_handler = handler;
    s_handler_context = context;
}

LinkState TodoistLinkState()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!EnabledLocked()) {
        return LinkState::kNotSetUp;
    }
    if (!s_network_up) {
        return LinkState::kOffline;
    }
    if (s_worker.load()) {
        return LinkState::kSyncing;
    }
    if (s_last_error != nullptr && s_last_error[0] != '\0') {
        return LinkState::kOffline;
    }
    return LinkState::kReady;
}

void SetNetworkUp(bool connected)
{
    bool kick = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_network_up = connected;
        kick = connected && EnabledLocked() && s_pending_count > 0;
    }
    if (kick) {
        RequestJobs(kJobDrain);
    }
}

void SetPortalActive(bool active)
{
    const bool was = s_portal.exchange(active);
    if (was && !active && s_jobs.load() != 0) {
        ESP_LOGI(kTag, "Todoist portal down, resuming sync");
        KickWorker();
    } else if (active) {
        ESP_LOGI(kTag, "Todoist portal up, sync held");
        LogHeap("portal up");
    }
}

Settings GetSettings()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    Settings settings = {};
    settings.enabled = EnabledLocked();
    settings.has_url = s_url != nullptr;
    settings.has_key = s_key != nullptr;
    settings.url = s_url != nullptr ? s_url : "";
    if (s_key != nullptr) {
        const size_t key_len = std::strlen(s_key);
        if (key_len >= 4) {
            settings.key_last4 = s_key + (key_len - 4);
        }
    }
    return settings;
}

Status GetStatus()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    Status status = {};
    status.enabled = EnabledLocked();
    status.last_sync_unix = s_last_sync_unix;
    status.pending = static_cast<int>(s_pending_count);
    status.last_error = s_last_error != nullptr ? s_last_error : "";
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
    view.have_cache = s_last_sync_unix != 0 || s_inbox_count > 0;
    view.synced_unix = s_last_sync_unix;
    for (size_t i = 0; i < s_inbox_count; ++i) {
        if (PendingHasClose(s_inbox[i].id)) {
            continue;
        }
        InboxItem item = {};
        item.id = s_inbox[i].id;
        item.content = s_inbox[i].content;
        item.due = s_inbox[i].due;
        item.priority = s_inbox[i].priority;
        view.tasks.push_back(std::move(item));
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
    for (size_t i = 0; i < s_inbox_count; ++i) {
        if (PendingHasClose(s_inbox[i].id) || s_inbox[i].due[0] == '\0') {
            continue;
        }
        if (std::strcmp(s_inbox[i].due, today) == 0) {
            counts.due_today++;
        } else if (std::strcmp(s_inbox[i].due, today) < 0) {
            counts.overdue++;
        }
    }
    return counts;
}

bool IsClosePending(const std::string& todoist_id)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return PendingHasClose(todoist_id.c_str());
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
        const std::string trimmed = Trim(*url);
        SetPsramString(&s_url, trimmed.c_str());
        err = nvs_set_str(handle, kNvsUrl, s_url != nullptr ? s_url : "");
    }
    if (err == ESP_OK && clear_key) {
        SetPsramString(&s_key, nullptr);
        err = nvs_erase_key(handle, kNvsKey);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    } else if (err == ESP_OK && key != nullptr && !key->empty()) {
        SetPsramString(&s_key, key->c_str());
        err = nvs_set_str(handle, kNvsKey, s_key != nullptr ? s_key : "");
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
             s_url != nullptr ? 1 : 0, s_key != nullptr ? 1 : 0);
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
        if (EnsureSlabsLocked() && !PendingHasRecording(recording_id.c_str()) &&
            s_pending_count < kMaxPending) {
            PodPending item = {};
            std::snprintf(item.recording_id, sizeof(item.recording_id), "%s", recording_id.c_str());
            std::snprintf(item.request_id, sizeof(item.request_id), "%s", request_id.c_str());
            const size_t n = std::min(transcript.size(), kMaxText);
            std::memcpy(item.text, transcript.data(), n);
            item.text[n] = '\0';
            s_pending[s_pending_count++] = item;
            queued = true;
        }
    }
    if (queued) {
        PersistPending();
    }
    char preview[40] = {};
    TruncateText(transcript.c_str(), preview, sizeof(preview));
    ESP_LOGI(kTag, "Todoist send queued=%d text=\"%s\"", queued ? 1 : 0, preview);
    if (queued) {
        RequestJobs(kJobDrain);
    }
}

void RequestPromote(const std::string& recording_id, const std::string& text)
{
    if (recording_id.empty() || text.empty()) {
        return;
    }
    if (!wifi_service::IsConnected() || PortalBlocks()) {
        Event event = {};
        event.promote = wifi_service::IsConnected() ? PromoteOutcome::kFailed
                                                    : PromoteOutcome::kOffline;
        Notify(event);
        return;
    }
    recording_archive_service::RecordingMetadata metadata = {};
    if (!recording_archive_service::ReadRecordingMetadata(recording_id, &metadata)) {
        Event event = {};
        event.promote = PromoteOutcome::kFailed;
        Notify(event);
        return;
    }
    if (!metadata.todoist_id.empty()) {
        if (!metadata.completed) {
            (void)recording_archive_service::MarkRecordingCompleted(recording_id, true);
        }
        Event event = {};
        event.promote = PromoteOutcome::kSent;
        Notify(event);
        return;
    }
    std::string request_id = metadata.request_id;
    if (request_id.empty()) {
        request_id = MakeUuid();
        // UI task, internal stack. A retry after reboot reuses this id and does not mint another.
        if (!recording_archive_service::SetRecordingTodoistLink(recording_id, request_id, "")) {
            Event event = {};
            event.promote = PromoteOutcome::kFailed;
            Notify(event);
            return;
        }
    }
    bool queued = false;
    bool disabled = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!EnabledLocked()) {
            disabled = true;
        } else if (s_promote == nullptr) {
            s_promote = static_cast<PromoteSlot*>(
                heap_caps_calloc(1, sizeof(PromoteSlot), kPsramCaps));
        }
        if (s_promote != nullptr) {
            std::snprintf(s_promote->recording_id, sizeof(s_promote->recording_id), "%s",
                          recording_id.c_str());
            std::snprintf(s_promote->request_id, sizeof(s_promote->request_id), "%s",
                          request_id.c_str());
            const size_t n = std::min(text.size(), kMaxText);
            std::memcpy(s_promote->text, text.data(), n);
            s_promote->text[n] = '\0';
            queued = s_promote->recording_id[0] != '\0' && s_promote->text[0] != '\0';
        }
    }
    if (disabled) {
        Event event = {};
        event.promote = PromoteOutcome::kFailed;
        Notify(event);
        return;
    }
    char preview[40] = {};
    TruncateText(text.c_str(), preview, sizeof(preview));
    ESP_LOGI(kTag, "Todoist promote queued=%d text=\"%s\"", queued ? 1 : 0, preview);
    if (!queued) {
        Event event = {};
        event.promote = PromoteOutcome::kFailed;
        Notify(event);
        return;
    }
    RequestJobs(kJobPromote);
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
        if (EnsureSlabsLocked() && !PendingHasClose(todoist_id.c_str()) &&
            s_pending_count < kMaxPending) {
            PodPending item = {};
            item.close = 1;
            std::snprintf(item.todoist_id, sizeof(item.todoist_id), "%s", todoist_id.c_str());
            s_pending[s_pending_count++] = item;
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
