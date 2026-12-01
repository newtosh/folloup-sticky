#include "gemini_service.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <strings.h>
#include <utility>

#include "cJSON.h"
#include "esp_attr.h"
#include "ext_ram_bss.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "mbedtls/platform.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "followup_task_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "nvs.h"
#include "recording_service.h"
#include "sdkconfig.h"
#include "storage_service.h"
#include "wifi_service.h"

namespace gemini_service {
namespace {

constexpr const char* kTag = "GeminiService";
constexpr const char* kSettingsTag = "GeminiSettings";
constexpr const char* kStorageNamespace = "gemini";
constexpr const char* kStorageApiKey = "api_key";
constexpr const char* kStorageModel = "model";
constexpr const char* kDefaultModelName = "models/gemini-3.5-flash-lite";
constexpr const char* kRetiredModelName = "models/gemini-2.5-flash-lite";
constexpr const char* kModelPrefix = "models/";
// One model resource, not models.list. A single Model document is a few KB.
constexpr size_t kMaxModelDocumentBytes = 8192;
constexpr const char* kFallbackModels[] = {
    "models/gemini-3.5-flash-lite",
    "models/gemini-3.1-flash-lite",
    "models/gemini-3.6-flash",
};
constexpr const char* kCycleModels[] = {
    "gemini-3.5-flash-lite",
    "gemini-3.1-flash-lite",
    "gemini-3.6-flash",
};
constexpr const char* kGeminiApiBaseUrl = "https://generativelanguage.googleapis.com/v1beta/";
constexpr const char* kPortalApiSettingsGeminiUri = "/api/settings/gemini";
constexpr const char* kPortalApiSettingsGeminiResetUri = "/api/settings/gemini/reset";
constexpr const char* kPortalApiRuntimeGeminiUri = "/api/runtime/gemini";
constexpr size_t kMaxPortalPayloadLen = 512;
constexpr int kAuthTimeoutMs = 15000;
constexpr int kGenerateTimeoutMs = 60000;  // text generation can be slow for large prompts
constexpr uint32_t kAuthTaskStackWords = 8192;

// Audio transcription (resumable file upload + generateContent-with-fileData).
constexpr const char* kUploadUrl =
    "https://generativelanguage.googleapis.com/upload/v1beta/files";
constexpr const char* kAudioMimeType = "audio/wav";
constexpr const char* kTranscriptPrompt =
    "Generate a verbatim transcript of the speech in this audio. Respond with transcript text "
    "only. Do not add commentary or formatting.";
constexpr int kTranscribeTimeoutMs = 30000;
constexpr size_t kHttpUploadChunkSamples = 2048;

struct AuthResult {
    bool success = false;
    int http_status = 0;
    std::string model_resource_name;
    std::string model_display_name;
    std::string error_code;
    std::string error_message;
    std::string adopted_model;
};

struct HttpResponse {
    int status_code = 0;
    std::string body;
    std::string error_code;
    std::string error_message;
    std::string upload_url;  // captured from the x-goog-upload-url header (resumable upload)
};

struct AuthTaskContext {
    std::string api_key;
    std::string model_name;
    uint32_t generation = 0;
};

std::mutex s_mutex;

// Last failed call, for /api/status. PSRAM (Issue #3); a spinlock because it is written from the
// auth / summary / transcription workers and read by the httpd task.
EXT_RAM_BSS_ATTR LastFailure s_last_failure;
FOLLOUP_EXT_RAM_BSS_CHECK(s_last_failure);
portMUX_TYPE s_last_failure_lock = portMUX_INITIALIZER_UNLOCKED;
int64_t s_last_auth_retry_us = 0;

void RecordFailure(const char* code, const char* detail, int http_status)
{
    LastFailure failure = {};
    std::snprintf(failure.code, sizeof(failure.code), "%s", code != nullptr ? code : "");
    std::snprintf(failure.detail, sizeof(failure.detail), "%s", detail != nullptr ? detail : "");
    failure.http_status = http_status;
    failure.at_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    taskENTER_CRITICAL(&s_last_failure_lock);
    failure.count = s_last_failure.count + 1;
    s_last_failure = failure;
    taskEXIT_CRITICAL(&s_last_failure_lock);
}

// esp_http_client only reports ESP_ERR_HTTP_CONNECT; the esp-tls layer knows whether that was
// DNS, TCP or the TLS handshake. Call before esp_http_client_cleanup().
std::string TransportErrorText(esp_http_client_handle_t client, esp_err_t err)
{
    std::string text = esp_err_to_name(err);
    int tls_code = 0;
    int tls_flags = 0;
    const esp_err_t tls_err =
        client != nullptr ? esp_http_client_get_and_clear_last_tls_error(client, &tls_code, &tls_flags)
                          : ESP_OK;
    if (tls_err != ESP_OK) {
        text += " / ";
        text += esp_err_to_name(tls_err);
        if (tls_code != 0) {
            char code[24] = {};
            std::snprintf(code, sizeof(code), " (-0x%04X)", static_cast<unsigned>(-tls_code));
            text += code;
        }
    }
    RecordFailure("transport_error", text.c_str(), 0);
    return text;
}
EventHandler s_event_handler = nullptr;
void* s_event_context = nullptr;
bool s_initialized = false;
bool s_network_connected = false;
bool s_access_point_mode = false;
bool s_request_in_flight = false;
int64_t s_auth_backoff_until_us = 0;
bool s_logged_ap_defer = false;
bool s_auto_auth_waiting = false;
esp_timer_handle_t s_auth_backoff_timer = nullptr;
// mbedtls ssl_setup inbound buffer with this build's CBC + SHA-384 overhead:
// 13 + 16384 + (16 IV + 48 MAC + 256 CBC padding) = 16717. Rounded up so a
// SHA/header difference still fits. Taken from the ~23 KB hole before a BA
// session can split it.
constexpr size_t kTlsRecordBytes = 16912;
uint8_t* s_tls_record = nullptr;
std::atomic<bool> s_tls_record_in_use{false};
bool s_auth_checked = false;
bool s_authenticated = false;
uint32_t s_auth_generation = 0;
int s_last_http_status = 0;
std::string s_stored_api_key;
std::string s_model_name = kDefaultModelName;
std::string s_last_status_message;
std::string s_last_model_resource_name;
std::string s_last_model_display_name;
std::string s_last_error_code;
std::string s_last_error_message;

std::string TrimCopy(std::string value)
{
    const auto not_space = [](unsigned char ch) { return !std::isspace(ch); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
    value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
    return value;
}

std::string TrimForLog(std::string value, size_t max_len = 96)
{
    value = TrimCopy(std::move(value));
    if (value.size() <= max_len) {
        return value;
    }
    if (max_len <= 3) {
        return value.substr(0, max_len);
    }
    return value.substr(0, max_len - 3) + "...";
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

std::string LoadStoredApiKey()
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kStorageNamespace, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return {};
    }
    if (err != ESP_OK) {
        ESP_LOGW(kSettingsTag, "Failed to open Gemini NVS namespace: %s", esp_err_to_name(err));
        return {};
    }

    const std::string api_key = TrimCopy(ReadNvsString(handle, kStorageApiKey));
    nvs_close(handle);
    return api_key;
}

bool SaveStoredApiKey(const std::string& api_key)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kStorageNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(kSettingsTag, "Failed to open Gemini NVS namespace for write: %s",
                 esp_err_to_name(err));
        return false;
    }

    err = nvs_set_str(handle, kStorageApiKey, api_key.c_str());
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    if (err != ESP_OK) {
        ESP_LOGE(kSettingsTag, "Failed to save Gemini API key: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

bool ClearStoredApiKeyFromNvs()
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kStorageNamespace, NVS_READWRITE, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return true;
    }
    if (err != ESP_OK) {
        ESP_LOGE(kSettingsTag, "Failed to open Gemini NVS namespace for clear: %s",
                 esp_err_to_name(err));
        return false;
    }

    err = nvs_erase_key(handle, kStorageApiKey);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    if (err != ESP_OK) {
        ESP_LOGE(kSettingsTag, "Failed to clear Gemini API key: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

std::string ShortModelName(std::string_view resource)
{
    constexpr std::string_view prefix = "models/";
    if (resource.size() >= prefix.size() && resource.compare(0, prefix.size(), prefix) == 0) {
        return std::string(resource.substr(prefix.size()));
    }
    return std::string(resource);
}

bool IsRetiredModel(const std::string& stored)
{
    return stored.empty() || stored == kRetiredModelName || stored == "gemini-2.5-flash-lite";
}

bool NormalizeModelName(const std::string& raw, std::string* resource, std::string* error)
{
    std::string name = TrimCopy(raw);
    if (name.compare(0, 7, kModelPrefix) == 0) {
        name = name.substr(7);
    }
    if (name.empty() || name.size() > 64) {
        if (error != nullptr) {
            *error = "Invalid model_name";
        }
        return false;
    }
    for (unsigned char ch : name) {
        if (std::isalnum(ch) == 0 && ch != '.' && ch != '_' && ch != '-') {
            if (error != nullptr) {
                *error = "Invalid model_name";
            }
            return false;
        }
    }
    if (resource != nullptr) {
        *resource = std::string(kModelPrefix) + name;
    }
    return true;
}

bool SaveStoredModel(const std::string& resource)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kStorageNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(kSettingsTag, "Failed to open Gemini NVS namespace for model: %s",
                 esp_err_to_name(err));
        return false;
    }
    err = nvs_set_str(handle, kStorageModel, resource.c_str());
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        ESP_LOGE(kSettingsTag, "Failed to save Gemini model: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

void CommitAdoptedModel(void* raw)
{
    std::unique_ptr<std::string> model(static_cast<std::string*>(raw));
    if (model == nullptr) {
        return;
    }
    (void)SaveStoredModel(*model);
}

// Writes the new model and commits it before the old string is used. Same key,
// no erase. A second boot that already has the new value does not write again.
std::string LoadAndMigrateModel()
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kStorageNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(kSettingsTag, "Gemini model NVS open failed: %s", esp_err_to_name(err));
        return kDefaultModelName;
    }
    const std::string stored = TrimCopy(ReadNvsString(handle, kStorageModel));
    std::string resource = kDefaultModelName;
    const bool migrate = IsRetiredModel(stored) || !NormalizeModelName(stored, &resource, nullptr);
    if (!migrate && resource == stored) {
        nvs_close(handle);
        return resource;
    }
    if (migrate) {
        resource = kDefaultModelName;
    }
    err = nvs_set_str(handle, kStorageModel, resource.c_str());
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        ESP_LOGW(kSettingsTag, "Gemini model migration did not commit: %s", esp_err_to_name(err));
        return resource;
    }
    ESP_LOGI(kSettingsTag, "Gemini model migrated: %s -> %s",
             stored.empty() ? "<empty>" : stored.c_str(), resource.c_str());
    return resource;
}

std::string GetEffectiveModelNameLocked()
{
    return s_model_name.empty() ? std::string(kDefaultModelName) : s_model_name;
}

struct ModelDocument {
    bool parsed = false;
    bool generate_content = false;
    std::string name;
    std::string display_name;
};

std::string JsonStringFieldIn(const char* json, const char* key)
{
    if (json == nullptr || key == nullptr) {
        return {};
    }
    const std::string pattern = std::string("\"") + key + "\"";
    const char* found = std::strstr(json, pattern.c_str());
    if (found == nullptr) {
        return {};
    }
    const char* colon = std::strchr(found + pattern.size(), ':');
    if (colon == nullptr) {
        return {};
    }
    const char* open = std::strchr(colon + 1, '"');
    if (open == nullptr) {
        return {};
    }
    std::string value;
    for (const char* cursor = open + 1; *cursor != '\0'; ++cursor) {
        if (*cursor == '\\' && cursor[1] != '\0') {
            value.push_back(cursor[1]);
            ++cursor;
            continue;
        }
        if (*cursor == '"') {
            break;
        }
        value.push_back(*cursor);
    }
    return value;
}

bool MethodsIncludeGenerateContent(const char* json)
{
    const char* key = std::strstr(json, "\"supportedGenerationMethods\"");
    if (key == nullptr) {
        return false;
    }
    const char* open = std::strchr(key, '[');
    if (open == nullptr) {
        return false;
    }
    const char* close = std::strchr(open, ']');
    if (close == nullptr) {
        return false;
    }
    const char* found = std::strstr(open, "\"generateContent\"");
    return found != nullptr && found < close;
}

ModelDocument ParseModelDocument(const std::string& body)
{
    ModelDocument document = {};
    if (body.size() > kMaxModelDocumentBytes) {
        ESP_LOGW(kTag, "Gemini model document is %u bytes; not parsing",
                 static_cast<unsigned>(body.size()));
        return document;
    }
    char* copy = static_cast<char*>(
        heap_caps_malloc(body.size() + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (copy == nullptr) {
        ESP_LOGW(kTag, "PSRAM copy of the model document failed (%u bytes)",
                 static_cast<unsigned>(body.size()));
        return document;
    }
    std::memcpy(copy, body.data(), body.size());
    copy[body.size()] = '\0';
    document.parsed = true;
    document.generate_content = MethodsIncludeGenerateContent(copy);
    document.name = JsonStringFieldIn(copy, "name");
    document.display_name = JsonStringFieldIn(copy, "displayName");
    heap_caps_free(copy);
    return document;
}

std::string GetSdkConfigApiKey()
{
#if defined(CONFIG_FOLLOWUP_GEMINI_API_KEY)
    return TrimCopy(CONFIG_FOLLOWUP_GEMINI_API_KEY);
#else
    return {};
#endif
}

std::string GetEffectiveApiKeyLocked()
{
    if (!s_stored_api_key.empty()) {
        return s_stored_api_key;
    }
    return GetSdkConfigApiKey();
}

ApiKeySource GetApiKeySourceLocked()
{
    if (!s_stored_api_key.empty()) {
        return ApiKeySource::kNvs;
    }
    if (!GetSdkConfigApiKey().empty()) {
        return ApiKeySource::kSdkConfig;
    }
    return ApiKeySource::kNone;
}

std::string GetApiKeyLast4Locked()
{
    const std::string key = GetEffectiveApiKeyLocked();
    if (key.size() < 4) {
        return {};
    }
    return key.substr(key.size() - 4);
}

void SetLastErrorLocked(const char* error_code, const char* message)
{
    s_last_error_code = error_code != nullptr ? error_code : "";
    s_last_error_message = message != nullptr ? message : "";
}

void ClearLastErrorLocked()
{
    s_last_error_code.clear();
    s_last_error_message.clear();
}

Snapshot BuildSnapshotLocked()
{
    const std::string sdkconfig_api_key = GetSdkConfigApiKey();
    const bool configured = !GetEffectiveApiKeyLocked().empty();

    Snapshot snapshot = {};
    snapshot.settings.configured = configured;
    snapshot.settings.has_stored_api_key = !s_stored_api_key.empty();
    snapshot.settings.has_sdkconfig_api_key = !sdkconfig_api_key.empty();
    snapshot.settings.api_key_source = GetApiKeySourceLocked();
    snapshot.settings.api_key_last4 = GetApiKeyLast4Locked();
    snapshot.settings.model_name = GetEffectiveModelNameLocked();

    snapshot.runtime.initialized = s_initialized;
    snapshot.runtime.ready = configured && s_authenticated;
    snapshot.runtime.request_in_flight = s_request_in_flight;
    snapshot.runtime.auth_checked = s_auth_checked;
    snapshot.runtime.authenticated = s_authenticated;
    snapshot.runtime.supports_audio_understanding = false;
    snapshot.runtime.supports_structured_output = false;
    snapshot.runtime.last_http_status = s_last_http_status;
    snapshot.runtime.last_status_message = s_last_status_message;
    snapshot.runtime.last_model_resource_name = s_last_model_resource_name;
    snapshot.runtime.last_model_display_name = s_last_model_display_name;
    snapshot.runtime.last_error_code = s_last_error_code;
    snapshot.runtime.last_error_message = s_last_error_message;
    return snapshot;
}

void Notify()
{
    EventHandler handler = nullptr;
    void* context = nullptr;
    Event event = {};
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        handler = s_event_handler;
        context = s_event_context;
        event.snapshot = BuildSnapshotLocked();
    }

    if (handler != nullptr) {
        handler(event, context);
    }
}

bool ShouldStartAuthenticationLocked()
{
    return s_initialized &&
           s_network_connected &&
           !s_request_in_flight &&
           !s_authenticated &&
           !GetEffectiveApiKeyLocked().empty();
}

esp_err_t HttpEventHandler(esp_http_client_event_t* event)
{
    if (event == nullptr) {
        return ESP_FAIL;
    }
    auto* response = static_cast<HttpResponse*>(event->user_data);
    if (event->event_id == HTTP_EVENT_ON_DATA &&
        response != nullptr &&
        event->data != nullptr &&
        event->data_len > 0) {
        response->body.append(static_cast<const char*>(event->data),
                              static_cast<size_t>(event->data_len));
    } else if (event->event_id == HTTP_EVENT_ON_HEADER && response != nullptr &&
               event->header_key != nullptr && event->header_value != nullptr &&
               strcasecmp(event->header_key, "x-goog-upload-url") == 0) {
        response->upload_url = event->header_value;
    }
    return ESP_OK;
}

std::string JsonStringField(cJSON* root, const char* key)
{
    if (root == nullptr || key == nullptr) {
        return {};
    }

    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsString(item) || item->valuestring == nullptr) {
        return {};
    }
    return item->valuestring;
}

void PopulateHttpError(cJSON* root, const HttpResponse& response,
                       std::string* error_code, std::string* error_message)
{
    if (error_code == nullptr || error_message == nullptr) {
        return;
    }

    *error_code = "http_error";
    error_message->clear();
    if (root != nullptr) {
        cJSON* error = cJSON_GetObjectItemCaseSensitive(root, "error");
        if (cJSON_IsObject(error)) {
            const std::string status = JsonStringField(error, "status");
            const std::string message = JsonStringField(error, "message");
            if (!status.empty()) {
                *error_code = status;
            }
            if (!message.empty()) {
                *error_message = message;
            }
        }
    }
    if (error_message->empty()) {
        *error_message =
            response.body.empty() ? "Gemini request failed" : response.body;
    }
    *error_message = TrimForLog(std::move(*error_message));
    RecordFailure(error_code->c_str(), error_message->c_str(), response.status_code);
}

// Holds the soft-AP down for one Gemini call. Nested (a transcription wraps
// several handshakes) so the portal is restored once, after the last call.
class OutboundAccessPointPause {
public:
    OutboundAccessPointPause() { wifi_service::SuspendAccessPointForOutbound(); }
    ~OutboundAccessPointPause() { wifi_service::RestoreAccessPointAfterOutbound(); }
    OutboundAccessPointPause(const OutboundAccessPointPause&) = delete;
    OutboundAccessPointPause& operator=(const OutboundAccessPointPause&) = delete;
};

void LogTlsHeap(const char* when)
{
    const unsigned internal_free = static_cast<unsigned>(
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    const unsigned largest = static_cast<unsigned>(
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    ESP_LOGI(kTag, "%s: internal_free=%u largest=%u", when, internal_free, largest);
}

bool TlsRecordAvailable()
{
    return s_tls_record != nullptr && !s_tls_record_in_use.load();
}

bool InternalHoleFitsRecord()
{
    return heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >=
           kTlsRecordBytes;
}

void MbedtlsFree(void* ptr)
{
    if (ptr != nullptr && ptr == s_tls_record) {
        s_tls_record_in_use.store(false);
        return;
    }
    heap_caps_free(ptr);
}

// Record buffers (the ~16.7 KB inbound one) stay in internal RAM. RSA bignum
// tables during bundle verify are smaller than that and were failing with
// MPI_ALLOC_FAILED once the record buffer split the largest internal hole, so
// those allocs try PSRAM. This is not CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC.
void* MbedtlsCalloc(size_t count, size_t size)
{
    if (count != 0 && size > static_cast<size_t>(-1) / count) {
        return nullptr;
    }
    const size_t bytes = count * size;
    constexpr size_t kInternalRecordMin = 12 * 1024;
    if (bytes >= kInternalRecordMin) {
        LogTlsHeap("Before ssl_setup alloc");
        ESP_LOGI(kTag, "ssl_setup alloc request=%u reserve=%u",
                 static_cast<unsigned>(bytes),
                 static_cast<unsigned>(s_tls_record != nullptr ? kTlsRecordBytes : 0));
        if (s_tls_record != nullptr && bytes <= kTlsRecordBytes &&
            !s_tls_record_in_use.exchange(true)) {
            std::memset(s_tls_record, 0, bytes);
            LogTlsHeap("After ssl_setup alloc (reserved)");
            return s_tls_record;
        }
        void* memory = heap_caps_calloc(count, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        LogTlsHeap(memory != nullptr ? "After ssl_setup alloc (heap)"
                                     : "After ssl_setup alloc failed");
        return memory;
    }
    void* memory = heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (memory == nullptr) {
        memory = heap_caps_calloc(count, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return memory;
}

void InstallMbedtlsAllocator()
{
    static std::once_flag once;
    std::call_once(once, [] {
        mbedtls_platform_set_calloc_free(&MbedtlsCalloc, &MbedtlsFree);
    });
}

HttpResponse PerformGeminiModelGet(const std::string& api_key,
                                   const std::string& model_name)
{
    InstallMbedtlsAllocator();
    OutboundAccessPointPause pause_ap;
    HttpResponse response = {};
    std::string url = kGeminiApiBaseUrl;
    url += model_name;

    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.method = HTTP_METHOD_GET;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.timeout_ms = kAuthTimeoutMs;
    config.event_handler = &HttpEventHandler;
    config.user_data = &response;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        response.error_code = "http_client_init_failed";
        response.error_message = "Failed to initialize Gemini HTTP client";
        return response;
    }

    esp_http_client_set_header(client, "x-goog-api-key", api_key.c_str());
    esp_http_client_set_header(client, "Accept", "application/json");
    esp_http_client_set_header(client, "User-Agent", "folloup-sticky");

    LogTlsHeap("Before TLS handshake");
    const esp_err_t err = esp_http_client_perform(client);
    LogTlsHeap(err == ESP_OK ? "After TLS handshake" : "TLS handshake failed");
    response.status_code = esp_http_client_get_status_code(client);
    if (err != ESP_OK) {
        response.error_code = "transport_error";
        response.error_message = TransportErrorText(client, err);
    }
    esp_http_client_cleanup(client);
    return response;
}

AuthResult Authenticate(const std::string& api_key, const std::string& model_name)
{
    AuthResult result = {};
    const HttpResponse http = PerformGeminiModelGet(api_key, model_name);
    result.http_status = http.status_code;

    if (!http.error_code.empty()) {
        result.error_code = http.error_code;
        result.error_message = TrimForLog(http.error_message);
        return result;
    }

    if (http.status_code >= 200 && http.status_code < 300) {
        const ModelDocument document = ParseModelDocument(http.body);
        const bool generate_content = document.parsed && document.generate_content;
        ESP_LOGI(kTag, "Gemini model check: model=%s http=%d generateContent=%d",
                 model_name.c_str(), http.status_code, generate_content ? 1 : 0);
        if (!generate_content) {
            result.error_code = document.parsed ? "model_method_missing" : "model_document_unparsed";
            result.error_message = document.parsed
                                        ? "supportedGenerationMethods has no generateContent"
                                        : "Gemini model document was not parsed";
            return result;
        }
        result.success = true;
        result.model_resource_name = document.name.empty() ? model_name : document.name;
        result.model_display_name = document.display_name;
        return result;
    }

    cJSON* root = cJSON_ParseWithLength(http.body.c_str(), http.body.size());
    PopulateHttpError(root, http, &result.error_code, &result.error_message);
    if (root != nullptr) {
        cJSON_Delete(root);
    }
    if (http.status_code == 404) {
        result.error_code = "model_unavailable";
    }
    ESP_LOGW(kTag, "Gemini model check: model=%s http=%d generateContent=0",
             model_name.c_str(), http.status_code);
    return result;
}

bool ModelCheckFailed(const AuthResult& result)
{
    return !result.success &&
           (result.http_status == 404 || result.error_code == "model_method_missing" ||
            result.error_code == "model_unavailable");
}

AuthResult AuthenticateWithFallback(const std::string& api_key, const std::string& model_name)
{
    AuthResult result = Authenticate(api_key, model_name);
    if (!ModelCheckFailed(result)) {
        return result;
    }
    bool tried = false;
    for (const char* candidate : kFallbackModels) {
        if (candidate == nullptr || model_name == candidate) {
            continue;
        }
        tried = true;
        ESP_LOGI(kTag, "Gemini model fallback try %s", candidate);
        AuthResult next = Authenticate(api_key, candidate);
        if (next.success) {
            next.adopted_model = candidate;
            ESP_LOGW(kTag, "Gemini model fallback picked %s (configured %s unavailable)",
                     candidate, model_name.c_str());
            return next;
        }
    }
    if (tried) {
        ESP_LOGW(kTag, "Gemini model fallback found none for %s", model_name.c_str());
    }
    return result;
}

void ArmAuthDelay(int64_t delay_us, const char* why);
void ArmAuthLinkDropBackoff();

void CompleteAuthentication(uint32_t generation, const AuthResult& result)
{
    bool stale_result = false;
    bool alloc_failed = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (generation != s_auth_generation) {
            stale_result = true;
        }
        if (!stale_result) {
            s_request_in_flight = false;
            s_last_http_status = result.http_status;

            alloc_failed =
                result.error_message.find("-0x7F00") != std::string::npos ||
                result.error_message.find("SSL_ALLOC_FAILED") != std::string::npos ||
                result.error_code == "SSL_ALLOC_FAILED";
            if (!result.success && alloc_failed) {
                // Keep retrying quietly. A hard error here is what the device
                // showed when the record buffer no longer fit.
                s_authenticated = false;
                s_auth_checked = false;
                s_last_status_message = "Waiting for memory";
                ClearLastErrorLocked();
            } else if (!result.success) {
                s_auth_checked = true;
                s_authenticated = false;
                s_last_model_resource_name.clear();
                s_last_model_display_name.clear();
                if (ModelCheckFailed(result)) {
                    const std::string shown = ShortModelName(GetEffectiveModelNameLocked());
                    s_last_status_message = "Gemini model unavailable: " + shown;
                    SetLastErrorLocked("model_unavailable", s_last_status_message.c_str());
                } else {
                    s_last_status_message = "Authentication failed";
                    SetLastErrorLocked(result.error_code.c_str(), result.error_message.c_str());
                }
            } else {
                if (!result.adopted_model.empty()) {
                    // Use it now. The NVS commit cannot run on this PSRAM stack.
                    s_model_name = result.adopted_model;
                    auto* adopted = new (std::nothrow) std::string(result.adopted_model);
                    if (adopted == nullptr ||
                        storage_service::Defer(&CommitAdoptedModel, adopted) != ESP_OK) {
                        delete adopted;
                        ESP_LOGW(kTag, "Gemini model fallback was not stored: %s",
                                 result.adopted_model.c_str());
                    }
                }
                s_auth_checked = true;
                s_authenticated = true;
                s_last_model_resource_name = result.model_resource_name;
                s_last_model_display_name = result.model_display_name;
                s_last_status_message = !s_last_model_display_name.empty()
                                            ? "Authenticated with " + s_last_model_display_name
                                            : "Authenticated with Gemini";
                ClearLastErrorLocked();
            }
        }
    }
    if (!stale_result && alloc_failed) {
        LogTlsHeap("Auth alloc failed");
        ArmAuthDelay(5LL * 1000 * 1000, "ssl_setup alloc");
    }

    if (stale_result) {
        ESP_LOGI(kTag, "Ignoring stale Gemini authentication result for generation %lu",
                 static_cast<unsigned long>(generation));
        return;
    }

    if (!result.success) {
        bool link_down = false;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            link_down = !s_network_connected;
        }
        if (link_down) {
            ESP_LOGW(kTag, "Gemini authentication failed because the link dropped; backing off 30 s");
            ArmAuthLinkDropBackoff();
        }
        ESP_LOGW(kTag, "Gemini authentication failed: http=%d code=%s message=%s",
                 result.http_status,
                 result.error_code.empty() ? "http_error" : result.error_code.c_str(),
                 result.error_message.empty() ? "unknown" : result.error_message.c_str());
    } else {
        ESP_LOGI(kTag, "Gemini authentication succeeded: model=%s display=%s http=%d",
                 result.model_resource_name.empty() ? "unknown"
                                                    : result.model_resource_name.c_str(),
                 result.model_display_name.empty() ? "unknown"
                                                   : result.model_display_name.c_str(),
                 result.http_status);
    }

    Notify();
}

void AuthenticationTask(void* arg)
{
    std::unique_ptr<AuthTaskContext> context(static_cast<AuthTaskContext*>(arg));
    if (context == nullptr) {
        CompleteAuthentication(0, AuthResult{
            .success = false,
            .http_status = 0,
            .model_resource_name = {},
            .model_display_name = {},
            .error_code = "task_context_missing",
            .error_message = "Gemini authentication task context missing",
            .adopted_model = {},
        });
        vTaskDeleteWithCaps(nullptr);
        return;
    }

    // Notify from this stack (8192 words), not from whoever queued the auth.
    Notify();
    const AuthResult result = AuthenticateWithFallback(context->api_key, context->model_name);
    CompleteAuthentication(context->generation, result);
    vTaskDeleteWithCaps(nullptr);
}

void ArmAuthDelay(int64_t delay_us, const char* why);

void TryAutoAuthentication()
{
    bool ready = false;
    bool defer_ap = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        ready = ShouldStartAuthenticationLocked();
        defer_ap = ready && s_access_point_mode;
        s_auth_backoff_until_us = 0;
    }
    if (!ready) {
        return;
    }
    if (defer_ap) {
        ESP_LOGI(kTag, "Deferring Gemini authentication until the soft-AP is off");
        return;
    }
    if (!TlsRecordAvailable() && !InternalHoleFitsRecord()) {
        LogTlsHeap("Auth delayed, largest below record buffer");
        ArmAuthDelay(5LL * 1000 * 1000, "record buffer");
        return;
    }
    LogTlsHeap("Auth start");
    (void)BeginAuthentication();
}

void MaybeBeginAuthentication()
{
    bool ready = false;
    bool defer_ap = false;
    bool already = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        ready = ShouldStartAuthenticationLocked();
        const bool backoff = s_auth_backoff_until_us != 0 &&
                             esp_timer_get_time() < s_auth_backoff_until_us;
        defer_ap = ready && s_access_point_mode;
        already = ready && (backoff || s_auto_auth_waiting);
        if (!s_access_point_mode) {
            s_logged_ap_defer = false;
        }
    }
    if (!ready) {
        return;
    }
    if (defer_ap) {
        if (!s_logged_ap_defer) {
            s_logged_ap_defer = true;
            ESP_LOGI(kTag, "Deferring Gemini authentication until the soft-AP is off");
        }
        return;
    }
    if (already) {
        return;
    }
    // DHCP has finished by GOT_IP. Give NTP and the BA sessions a few seconds
    // before the handshake instead of starting on the IP event itself.
    ArmAuthDelay(4LL * 1000 * 1000, "link settle");
}

void OnAuthBackoffElapsed(void*)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_auto_auth_waiting = false;
    }
    ESP_LOGI(kTag, "Gemini auth wait elapsed");
    TryAutoAuthentication();
}

void ArmAuthDelay(int64_t delay_us, const char* why)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_auto_auth_waiting = true;
        s_auth_backoff_until_us = esp_timer_get_time() + delay_us;
    }
    if (s_auth_backoff_timer == nullptr) {
        esp_timer_create_args_t args = {
            .callback = OnAuthBackoffElapsed,
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "gemini_auth_backoff",
            .skip_unhandled_events = true,
        };
        if (esp_timer_create(&args, &s_auth_backoff_timer) != ESP_OK) {
            ESP_LOGW(kTag, "Could not create the Gemini auth backoff timer");
            return;
        }
    }
    esp_timer_stop(s_auth_backoff_timer);
    if (esp_timer_start_once(s_auth_backoff_timer, static_cast<uint64_t>(delay_us)) != ESP_OK) {
        ESP_LOGW(kTag, "Could not start the Gemini auth backoff timer");
        return;
    }
    ESP_LOGI(kTag, "Deferring Gemini authentication %d s (%s)",
             static_cast<int>(delay_us / (1000 * 1000)), why != nullptr ? why : "");
}

void ArmAuthLinkDropBackoff()
{
    ArmAuthDelay(30LL * 1000 * 1000, "link drop");
}

std::string ReadRequestBody(httpd_req_t* request)
{
    if (request == nullptr || request->content_len <= 0) {
        return {};
    }

    std::string body(static_cast<size_t>(request->content_len), '\0');
    size_t offset = 0;
    while (offset < body.size()) {
        const int received = httpd_req_recv(request, body.data() + offset, body.size() - offset);
        if (received <= 0) {
            return {};
        }
        offset += static_cast<size_t>(received);
    }
    return body;
}

std::string JsonString(cJSON* root)
{
    if (root == nullptr) {
        return "{}";
    }

    char* raw = cJSON_PrintUnformatted(root);
    if (raw == nullptr) {
        return "{}";
    }
    std::string json(raw);
    cJSON_free(raw);
    return json;
}

esp_err_t SendJsonResponse(httpd_req_t* request, int status_code, cJSON* root)
{
    if (request == nullptr) {
        if (root != nullptr) {
            cJSON_Delete(root);
        }
        return ESP_FAIL;
    }

    const std::string payload = JsonString(root);
    if (root != nullptr) {
        cJSON_Delete(root);
    }

    switch (status_code) {
        case 200:
            httpd_resp_set_status(request, HTTPD_200);
            break;
        case 400:
            httpd_resp_set_status(request, HTTPD_400);
            break;
        case 500:
        default:
            httpd_resp_set_status(request, HTTPD_500);
            break;
    }
    httpd_resp_set_type(request, "application/json; charset=utf-8");
    return httpd_resp_send(request, payload.c_str(), payload.size());
}

void AppendSnapshot(cJSON* root, const Snapshot& snapshot, const char* message)
{
    cJSON_AddBoolToObject(root, "success", true);
    cJSON_AddStringToObject(root, "message", message != nullptr ? message : "");

    cJSON* settings = cJSON_AddObjectToObject(root, "settings");
    cJSON_AddBoolToObject(settings, "configured", snapshot.settings.configured);
    cJSON_AddBoolToObject(settings, "has_stored_api_key", snapshot.settings.has_stored_api_key);
    cJSON_AddBoolToObject(settings, "has_sdkconfig_api_key",
                          snapshot.settings.has_sdkconfig_api_key);
    cJSON_AddStringToObject(settings, "api_key_source",
                            ApiKeySourceName(snapshot.settings.api_key_source));
    cJSON_AddStringToObject(settings, "api_key_last4",
                            snapshot.settings.api_key_last4.c_str());
    cJSON_AddStringToObject(settings, "model_name", snapshot.settings.model_name.c_str());

    cJSON* runtime = cJSON_AddObjectToObject(root, "runtime");
    cJSON_AddBoolToObject(runtime, "initialized", snapshot.runtime.initialized);
    cJSON_AddBoolToObject(runtime, "ready", snapshot.runtime.ready);
    cJSON_AddBoolToObject(runtime, "request_in_flight", snapshot.runtime.request_in_flight);
    cJSON_AddBoolToObject(runtime, "auth_checked", snapshot.runtime.auth_checked);
    cJSON_AddBoolToObject(runtime, "authenticated", snapshot.runtime.authenticated);
    cJSON_AddBoolToObject(runtime, "supports_audio_understanding",
                          snapshot.runtime.supports_audio_understanding);
    cJSON_AddBoolToObject(runtime, "supports_structured_output",
                          snapshot.runtime.supports_structured_output);
    cJSON_AddNumberToObject(runtime, "last_http_status", snapshot.runtime.last_http_status);
    cJSON_AddStringToObject(runtime, "last_status_message",
                            snapshot.runtime.last_status_message.c_str());
    cJSON_AddStringToObject(runtime, "last_model_resource_name",
                            snapshot.runtime.last_model_resource_name.c_str());
    cJSON_AddStringToObject(runtime, "last_model_display_name",
                            snapshot.runtime.last_model_display_name.c_str());
    cJSON_AddStringToObject(runtime, "last_error_code",
                            snapshot.runtime.last_error_code.c_str());
    cJSON_AddStringToObject(runtime, "last_error_message",
                            snapshot.runtime.last_error_message.c_str());
}

bool ParsePatchBody(const std::string& body, SettingsPatch* patch, std::string* error)
{
    if (patch == nullptr) {
        return false;
    }

    cJSON* root = cJSON_ParseWithLength(body.c_str(), body.size());
    if (root == nullptr) {
        if (error != nullptr) {
            *error = "Invalid JSON body";
        }
        return false;
    }

    cJSON* api_key = cJSON_GetObjectItemCaseSensitive(root, "api_key");
    if (cJSON_IsString(api_key) && api_key->valuestring != nullptr) {
        patch->has_api_key = true;
        patch->api_key = api_key->valuestring;
    } else if (api_key != nullptr && !cJSON_IsNull(api_key)) {
        if (error != nullptr) {
            *error = "Invalid api_key";
        }
        cJSON_Delete(root);
        return false;
    }

    cJSON* model_name = cJSON_GetObjectItemCaseSensitive(root, "model_name");
    if (cJSON_IsString(model_name) && model_name->valuestring != nullptr) {
        patch->has_model_name = true;
        patch->model_name = model_name->valuestring;
    } else if (model_name != nullptr && !cJSON_IsNull(model_name)) {
        if (error != nullptr) {
            *error = "Invalid model_name";
        }
        cJSON_Delete(root);
        return false;
    }

    cJSON_Delete(root);
    return true;
}

esp_err_t RegisterPortalRoute(httpd_handle_t server, const httpd_uri_t* handler)
{
    if (server == nullptr || handler == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    const esp_err_t err = httpd_register_uri_handler(server, handler);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to register Gemini portal route %s [%d]: %s",
                 handler->uri != nullptr ? handler->uri : "<null>",
                 static_cast<int>(handler->method),
                 esp_err_to_name(err));
    }
    return err;
}

esp_err_t HandlePortalSettingsGet(httpd_req_t* request)
{
    cJSON* root = cJSON_CreateObject();
    AppendSnapshot(root, GetSnapshot(), "Gemini settings loaded");
    return SendJsonResponse(request, 200, root);
}

esp_err_t HandlePortalSettingsPatch(httpd_req_t* request)
{
    if (request == nullptr ||
        request->content_len <= 0 ||
        request->content_len > static_cast<int>(kMaxPortalPayloadLen)) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "success", false);
        cJSON_AddStringToObject(root, "message", "Invalid Gemini settings payload");
        return SendJsonResponse(request, 400, root);
    }

    const std::string body = ReadRequestBody(request);
    SettingsPatch patch = {};
    std::string parse_error;
    if (body.empty() || !ParsePatchBody(body, &patch, &parse_error)) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "success", false);
        cJSON_AddStringToObject(root, "message",
                                parse_error.empty() ? "Invalid Gemini settings payload"
                                                    : parse_error.c_str());
        return SendJsonResponse(request, 400, root);
    }

    const Result result = ApplySettingsPatch(patch);
    if (!result.success) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "success", false);
        cJSON_AddStringToObject(root, "message", result.message.c_str());
        cJSON_AddStringToObject(root, "error_code", result.error_code.c_str());
        cJSON_AddStringToObject(root, "field", result.field.c_str());
        return SendJsonResponse(request, result.status_code, root);
    }

    cJSON* root = cJSON_CreateObject();
    AppendSnapshot(root, GetSnapshot(), "Gemini API key stored");
    return SendJsonResponse(request, 200, root);
}

esp_err_t HandlePortalSettingsReset(httpd_req_t* request)
{
    const Result result = ClearStoredApiKey();
    if (!result.success) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "success", false);
        cJSON_AddStringToObject(root, "message", result.message.c_str());
        cJSON_AddStringToObject(root, "error_code", result.error_code.c_str());
        cJSON_AddStringToObject(root, "field", result.field.c_str());
        return SendJsonResponse(request, result.status_code, root);
    }

    cJSON* root = cJSON_CreateObject();
    AppendSnapshot(root, GetSnapshot(), "Gemini API key cleared");
    return SendJsonResponse(request, 200, root);
}

esp_err_t HandlePortalRuntimeGet(httpd_req_t* request)
{
    cJSON* root = cJSON_CreateObject();
    AppendSnapshot(root, GetSnapshot(), "Gemini runtime loaded");
    return SendJsonResponse(request, 200, root);
}

// Synchronous JSON POST to a Gemini endpoint (generateContent / countTokens).
HttpResponse PerformGeminiPost(const std::string& url, const std::string& api_key,
                               const std::string& body)
{
    InstallMbedtlsAllocator();
    OutboundAccessPointPause pause_ap;
    HttpResponse response = {};

    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.method = HTTP_METHOD_POST;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.timeout_ms = kGenerateTimeoutMs;
    config.event_handler = &HttpEventHandler;
    config.user_data = &response;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        response.error_code = "http_client_init_failed";
        response.error_message = "Failed to initialize Gemini HTTP client";
        return response;
    }

    esp_http_client_set_header(client, "x-goog-api-key", api_key.c_str());
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Accept", "application/json");
    esp_http_client_set_header(client, "User-Agent", "folloup-sticky");
    esp_http_client_set_post_field(client, body.c_str(), static_cast<int>(body.size()));

    LogTlsHeap("Before TLS handshake");
    const esp_err_t err = esp_http_client_perform(client);
    LogTlsHeap(err == ESP_OK ? "After TLS handshake" : "TLS handshake failed");
    response.status_code = esp_http_client_get_status_code(client);
    if (err != ESP_OK) {
        response.error_code = "transport_error";
        response.error_message = TransportErrorText(client, err);
    }
    esp_http_client_cleanup(client);
    return response;
}

// A single text-part prompt: {"contents":[{"parts":[{"text": prompt}]}]}. temperature=0 keeps
// summaries deterministic; countTokens ignores generationConfig, so it is harmless there.
std::string BuildTextRequestBody(const std::string& prompt, bool include_generation_config)
{
    cJSON* root = cJSON_CreateObject();
    cJSON* contents = cJSON_AddArrayToObject(root, "contents");
    cJSON* content = cJSON_CreateObject();
    cJSON_AddItemToArray(contents, content);
    cJSON* parts = cJSON_AddArrayToObject(content, "parts");
    cJSON* prompt_part = cJSON_CreateObject();
    cJSON_AddStringToObject(prompt_part, "text", prompt.c_str());
    cJSON_AddItemToArray(parts, prompt_part);
    if (include_generation_config) {
        cJSON* generation_config = cJSON_AddObjectToObject(root, "generationConfig");
        cJSON_AddNumberToObject(generation_config, "temperature", 0);
    }

    char* raw = cJSON_PrintUnformatted(root);
    std::string body = raw != nullptr ? raw : "";
    if (raw != nullptr) {
        cJSON_free(raw);
    }
    cJSON_Delete(root);
    return body;
}

// Concatenate the text of every part in candidates[0].content.parts[].
std::string ExtractCandidateText(cJSON* root)
{
    if (root == nullptr) {
        return {};
    }
    cJSON* candidates = cJSON_GetObjectItemCaseSensitive(root, "candidates");
    if (!cJSON_IsArray(candidates)) {
        return {};
    }
    cJSON* candidate = cJSON_GetArrayItem(candidates, 0);
    if (!cJSON_IsObject(candidate)) {
        return {};
    }
    cJSON* content = cJSON_GetObjectItemCaseSensitive(candidate, "content");
    if (!cJSON_IsObject(content)) {
        return {};
    }
    cJSON* parts = cJSON_GetObjectItemCaseSensitive(content, "parts");
    if (!cJSON_IsArray(parts)) {
        return {};
    }
    std::string text;
    cJSON* part = nullptr;
    cJSON_ArrayForEach(part, parts)
    {
        const std::string part_text = JsonStringField(part, "text");
        text += part_text;
    }
    return text;
}

std::string JsonNestedStringField(cJSON* root, const char* first, const char* second)
{
    if (root == nullptr) {
        return {};
    }
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, first);
    if (!cJSON_IsObject(item)) {
        return {};
    }
    return JsonStringField(item, second);
}

void AppendLe16(uint16_t value, std::array<uint8_t, 44>* out, size_t* offset)
{
    if (out == nullptr || offset == nullptr || *offset + 2U > out->size()) {
        return;
    }
    (*out)[(*offset)++] = static_cast<uint8_t>(value & 0xFF);
    (*out)[(*offset)++] = static_cast<uint8_t>((value >> 8) & 0xFF);
}

void AppendLe32(uint32_t value, std::array<uint8_t, 44>* out, size_t* offset)
{
    if (out == nullptr || offset == nullptr || *offset + 4U > out->size()) {
        return;
    }
    (*out)[(*offset)++] = static_cast<uint8_t>(value & 0xFF);
    (*out)[(*offset)++] = static_cast<uint8_t>((value >> 8) & 0xFF);
    (*out)[(*offset)++] = static_cast<uint8_t>((value >> 16) & 0xFF);
    (*out)[(*offset)++] = static_cast<uint8_t>((value >> 24) & 0xFF);
}

std::array<uint8_t, 44> BuildWavHeaderPcm16Mono(size_t sample_count, uint32_t sample_rate_hz)
{
    constexpr uint16_t kChannels = 1;
    constexpr uint16_t kBitsPerSample = 16;
    constexpr uint16_t kBlockAlign = kChannels * (kBitsPerSample / 8U);
    const uint32_t data_bytes = static_cast<uint32_t>(sample_count * sizeof(int16_t));
    const uint32_t byte_rate = sample_rate_hz * kBlockAlign;

    std::array<uint8_t, 44> header = {};
    size_t offset = 0;
    header[offset++] = 'R';
    header[offset++] = 'I';
    header[offset++] = 'F';
    header[offset++] = 'F';
    AppendLe32(36U + data_bytes, &header, &offset);
    header[offset++] = 'W';
    header[offset++] = 'A';
    header[offset++] = 'V';
    header[offset++] = 'E';
    header[offset++] = 'f';
    header[offset++] = 'm';
    header[offset++] = 't';
    header[offset++] = ' ';
    AppendLe32(16U, &header, &offset);
    AppendLe16(1U, &header, &offset);
    AppendLe16(kChannels, &header, &offset);
    AppendLe32(sample_rate_hz, &header, &offset);
    AppendLe32(byte_rate, &header, &offset);
    AppendLe16(kBlockAlign, &header, &offset);
    AppendLe16(kBitsPerSample, &header, &offset);
    header[offset++] = 'd';
    header[offset++] = 'a';
    header[offset++] = 't';
    header[offset++] = 'a';
    AppendLe32(data_bytes, &header, &offset);
    return header;
}

bool ReadHttpResponseBody(esp_http_client_handle_t client, HttpResponse* response)
{
    if (client == nullptr || response == nullptr) {
        return false;
    }
    std::array<char, 512> buffer = {};
    while (true) {
        const int read = esp_http_client_read(client, buffer.data(), buffer.size());
        if (read < 0) {
            response->error_code = "transport_error";
            response->error_message = "Failed reading HTTP response body";
            return false;
        }
        if (read == 0) {
            break;
        }
        response->body.append(buffer.data(), static_cast<size_t>(read));
    }
    return true;
}

HttpResponse PerformUploadStart(const std::string& api_key, size_t num_bytes)
{
    InstallMbedtlsAllocator();
    OutboundAccessPointPause pause_ap;
    HttpResponse response = {};

    esp_http_client_config_t config = {};
    config.url = kUploadUrl;
    config.method = HTTP_METHOD_POST;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.timeout_ms = kTranscribeTimeoutMs;
    config.event_handler = &HttpEventHandler;
    config.user_data = &response;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        response.error_code = "http_client_init_failed";
        response.error_message = "Failed to initialize Gemini upload client";
        return response;
    }

    char content_length[32] = {};
    std::snprintf(content_length, sizeof(content_length), "%u", static_cast<unsigned>(num_bytes));
    static constexpr const char* metadata = "{\"file\":{\"display_name\":\"STICKY_NOTE\"}}";
    esp_http_client_set_header(client, "x-goog-api-key", api_key.c_str());
    esp_http_client_set_header(client, "X-Goog-Upload-Protocol", "resumable");
    esp_http_client_set_header(client, "X-Goog-Upload-Command", "start");
    esp_http_client_set_header(client, "X-Goog-Upload-Header-Content-Length", content_length);
    esp_http_client_set_header(client, "X-Goog-Upload-Header-Content-Type", kAudioMimeType);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, metadata, std::strlen(metadata));

    LogTlsHeap("Before TLS handshake");
    const esp_err_t err = esp_http_client_perform(client);
    LogTlsHeap(err == ESP_OK ? "After TLS handshake" : "TLS handshake failed");
    response.status_code = esp_http_client_get_status_code(client);
    if (err != ESP_OK) {
        response.error_code = "transport_error";
        response.error_message = TransportErrorText(client, err);
    }
    esp_http_client_cleanup(client);
    return response;
}

HttpResponse PerformUploadFinalizePcmWav(const std::string& upload_url,
                                         const recording_service::RecordedClip& clip)
{
    InstallMbedtlsAllocator();
    OutboundAccessPointPause pause_ap;
    HttpResponse response = {};

    esp_http_client_config_t config = {};
    config.url = upload_url.c_str();
    config.method = HTTP_METHOD_POST;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.timeout_ms = kTranscribeTimeoutMs;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        response.error_code = "http_client_init_failed";
        response.error_message = "Failed to initialize Gemini upload finalize client";
        return response;
    }

    const size_t total_bytes = clip.wav_byte_count();
    char content_length[32] = {};
    std::snprintf(content_length, sizeof(content_length), "%u", static_cast<unsigned>(total_bytes));
    esp_http_client_set_header(client, "Content-Length", content_length);
    esp_http_client_set_header(client, "Accept", "application/json");
    esp_http_client_set_header(client, "X-Goog-Upload-Offset", "0");
    esp_http_client_set_header(client, "X-Goog-Upload-Command", "upload, finalize");

    LogTlsHeap("Before TLS handshake");
    esp_err_t err = esp_http_client_open(client, total_bytes);
    LogTlsHeap(err == ESP_OK ? "After TLS handshake" : "TLS handshake failed");
    if (err != ESP_OK) {
        response.error_code = "transport_error";
        response.error_message = TransportErrorText(client, err);
        esp_http_client_cleanup(client);
        return response;
    }

    const std::array<uint8_t, 44> header =
        BuildWavHeaderPcm16Mono(clip.sample_count(), clip.sample_rate_hz());
    const int header_written = esp_http_client_write(
        client, reinterpret_cast<const char*>(header.data()), static_cast<int>(header.size()));
    if (header_written != static_cast<int>(header.size())) {
        response.error_code = "transport_error";
        response.error_message = "Failed writing WAV header";
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return response;
    }

    bool write_failed = false;
    clip.ForEachChunk([&](const int16_t* chunk_data, size_t chunk_size) {
        if (write_failed || chunk_data == nullptr || chunk_size == 0) {
            return;
        }
        const int bytes_to_write = static_cast<int>(chunk_size * sizeof(int16_t));
        const int written =
            esp_http_client_write(client, reinterpret_cast<const char*>(chunk_data), bytes_to_write);
        if (written != bytes_to_write) {
            write_failed = true;
        }
    });
    if (write_failed) {
        response.error_code = "transport_error";
        response.error_message = "Failed streaming Gemini audio upload";
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return response;
    }

    const int response_length = esp_http_client_fetch_headers(client);
    response.status_code = esp_http_client_get_status_code(client);
    if (response.status_code <= 0 && response_length < 0) {
        response.error_code = "transport_error";
        response.error_message = "Failed fetching Gemini upload response headers";
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return response;
    }
    ReadHttpResponseBody(client, &response);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return response;
}

std::string BuildTranscriptRequestJson(const std::string& file_uri)
{
    cJSON* root = cJSON_CreateObject();
    cJSON* contents = cJSON_AddArrayToObject(root, "contents");
    cJSON* content = cJSON_CreateObject();
    cJSON_AddItemToArray(contents, content);
    cJSON* parts = cJSON_AddArrayToObject(content, "parts");

    cJSON* prompt_part = cJSON_CreateObject();
    cJSON_AddStringToObject(prompt_part, "text", kTranscriptPrompt);
    cJSON_AddItemToArray(parts, prompt_part);

    cJSON* audio_part = cJSON_CreateObject();
    cJSON* file_data = cJSON_AddObjectToObject(audio_part, "fileData");
    cJSON_AddStringToObject(file_data, "mimeType", kAudioMimeType);
    cJSON_AddStringToObject(file_data, "fileUri", file_uri.c_str());
    cJSON_AddItemToArray(parts, audio_part);

    cJSON* generation_config = cJSON_AddObjectToObject(root, "generationConfig");
    cJSON_AddNumberToObject(generation_config, "temperature", 0);

    char* raw = cJSON_PrintUnformatted(root);
    std::string json = raw != nullptr ? raw : "";
    if (raw != nullptr) {
        cJSON_free(raw);
    }
    cJSON_Delete(root);
    return json;
}

HttpResponse PerformGenerateContentWithBody(const std::string& api_key,
                                            const std::string& model_name,
                                            const std::string& request_json)
{
    const std::string url = std::string(kGeminiApiBaseUrl) + model_name + ":generateContent";
    return PerformGeminiPost(url, api_key, request_json);
}

uint32_t ResolveUploadChunkCount(const recording_service::RecordedClip& clip)
{
    return static_cast<uint32_t>((clip.sample_count() + kHttpUploadChunkSamples - 1U) /
                                 kHttpUploadChunkSamples);
}

}  // namespace

void ReserveTlsRecordBuffer()
{
    if (s_tls_record != nullptr) {
        return;
    }
    LogTlsHeap("Before TLS record reserve");
    s_tls_record = static_cast<uint8_t*>(
        heap_caps_malloc(kTlsRecordBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (s_tls_record == nullptr) {
        ESP_LOGW(kTag, "TLS record reserve failed (%u bytes)",
                 static_cast<unsigned>(kTlsRecordBytes));
    } else {
        std::memset(s_tls_record, 0, kTlsRecordBytes);
        ESP_LOGI(kTag, "Reserved %u-byte TLS record buffer",
                 static_cast<unsigned>(kTlsRecordBytes));
    }
    LogTlsHeap("After TLS record reserve");
}

esp_err_t Init()
{
    InstallMbedtlsAllocator();
    Snapshot snapshot = {};
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_initialized) {
            return ESP_OK;
        }

        s_stored_api_key = LoadStoredApiKey();
        s_model_name = LoadAndMigrateModel();
        s_last_status_message =
            GetEffectiveApiKeyLocked().empty()
                ? "No Gemini API key configured"
                : "Gemini API key available";
        ClearLastErrorLocked();
        s_initialized = true;
        snapshot = BuildSnapshotLocked();
    }

    ESP_LOGI(kTag, "Gemini service initialized: configured=%d source=%s key_last4=%s model=%s",
             snapshot.settings.configured ? 1 : 0,
             ApiKeySourceName(snapshot.settings.api_key_source),
             snapshot.settings.api_key_last4.empty()
                 ? "none"
                 : snapshot.settings.api_key_last4.c_str(),
             snapshot.settings.model_name.c_str());
    Notify();
    MaybeBeginAuthentication();
    return ESP_OK;
}

void SetEventHandler(EventHandler handler, void* context)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_event_handler = handler;
    s_event_context = context;
}

Snapshot GetSnapshot()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return BuildSnapshotLocked();
}

Result ApplySettingsPatch(const SettingsPatch& patch)
{
    bool should_start_auth = false;
    bool save_failed = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_initialized) {
            s_stored_api_key = LoadStoredApiKey();
            s_model_name = LoadAndMigrateModel();
            s_initialized = true;
        }

        if (!patch.has_api_key && !patch.has_model_name) {
            return {
                .success = false,
                .validation_error = true,
                .status_code = 400,
                .field = "api_key",
                .error_code = "missing_api_key",
                .message = "Gemini API key is required",
            };
        }

        std::string model_resource;
        if (patch.has_model_name) {
            std::string model_error;
            if (!NormalizeModelName(patch.model_name, &model_resource, &model_error)) {
                return {
                    .success = false,
                    .validation_error = true,
                    .status_code = 400,
                    .field = "model_name",
                    .error_code = "invalid_model_name",
                    .message = model_error.empty() ? "Invalid model_name" : model_error,
                };
            }
            if (!SaveStoredModel(model_resource)) {
                SetLastErrorLocked("nvs_write_failed", "Failed to store Gemini model");
                save_failed = true;
            } else {
                s_model_name = model_resource;
            }
        }

        std::string trimmed;
        if (!save_failed && patch.has_api_key) {
            trimmed = TrimCopy(patch.api_key);
            if (trimmed.empty()) {
                return {
                    .success = false,
                    .validation_error = true,
                    .status_code = 400,
                    .field = "api_key",
                    .error_code = "invalid_api_key",
                    .message = "Gemini API key is required",
                };
            }
            if (!SaveStoredApiKey(trimmed)) {
                SetLastErrorLocked("nvs_write_failed", "Failed to store Gemini API key");
                save_failed = true;
            } else {
                s_stored_api_key = trimmed;
            }
        }

        if (!save_failed) {
            ++s_auth_generation;
            s_request_in_flight = false;
            s_auth_checked = false;
            s_authenticated = false;
            s_last_http_status = 0;
            s_last_status_message = patch.has_model_name && !patch.has_api_key
                                        ? "Gemini model stored"
                                        : "Gemini API key stored";
            s_last_model_resource_name.clear();
            s_last_model_display_name.clear();
            ClearLastErrorLocked();
            should_start_auth = ShouldStartAuthenticationLocked();
        }
    }

    if (save_failed) {
        Notify();
        return {
            .success = false,
            .validation_error = false,
            .status_code = 500,
            .field = "api_key",
            .error_code = "nvs_write_failed",
            .message = "Failed to store Gemini API key",
        };
    }

    Notify();
    if (should_start_auth) {
        MaybeBeginAuthentication();
    }
    return {
        .success = true,
        .validation_error = false,
        .status_code = 200,
        .field = {},
        .error_code = {},
        .message = patch.has_model_name && !patch.has_api_key ? "Gemini model stored"
                                                             : "Gemini API key stored",
    };
}

Result CycleStoredModel()
{
    const std::string current = ShortModelName(GetEffectiveModelName());
    size_t next = 0;
    for (size_t i = 0; i < std::size(kCycleModels); ++i) {
        if (current == kCycleModels[i]) {
            next = (i + 1) % std::size(kCycleModels);
            break;
        }
    }
    SettingsPatch patch = {};
    patch.has_model_name = true;
    patch.model_name = kCycleModels[next];
    return ApplySettingsPatch(patch);
}

Result ClearStoredApiKey()
{
    bool should_start_auth = false;
    bool clear_failed = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_initialized) {
            s_stored_api_key = LoadStoredApiKey();
            s_model_name = LoadAndMigrateModel();
            s_initialized = true;
        }

        if (!ClearStoredApiKeyFromNvs()) {
            SetLastErrorLocked("nvs_clear_failed", "Failed to clear Gemini API key");
            clear_failed = true;
        } else {
            s_stored_api_key.clear();
            ++s_auth_generation;
            s_request_in_flight = false;
            s_auth_checked = false;
            s_authenticated = false;
            s_last_http_status = 0;
            s_last_status_message = "Gemini API key cleared";
            s_last_model_resource_name.clear();
            s_last_model_display_name.clear();
            ClearLastErrorLocked();
            should_start_auth = ShouldStartAuthenticationLocked();
        }
    }

    Notify();
    if (clear_failed) {
        return {
            .success = false,
            .validation_error = false,
            .status_code = 500,
            .field = "api_key",
            .error_code = "nvs_clear_failed",
            .message = "Failed to clear Gemini API key",
        };
    }

    if (should_start_auth) {
        MaybeBeginAuthentication();
    }
    return {
        .success = true,
        .validation_error = false,
        .status_code = 200,
        .field = {},
        .error_code = {},
        .message = "Gemini API key cleared",
    };
}

bool HasApiKey()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return !GetEffectiveApiKeyLocked().empty();
}

std::string GetEffectiveApiKey()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return GetEffectiveApiKeyLocked();
}

std::string GetEffectiveModelName()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return GetEffectiveModelNameLocked();
}

TextResult GenerateText(const std::string& prompt)
{
    TextResult result = {};
    const std::string api_key = GetEffectiveApiKey();
    const std::string model_name = GetEffectiveModelName();
    if (api_key.empty() || model_name.empty()) {
        result.error_code = "not_configured";
        result.error_message = "No Gemini API key configured";
        return result;
    }
    if (prompt.empty()) {
        result.error_code = "empty_prompt";
        result.error_message = "Prompt was empty";
        return result;
    }

    const std::string url = std::string(kGeminiApiBaseUrl) + model_name + ":generateContent";
    const HttpResponse http = PerformGeminiPost(url, api_key, BuildTextRequestBody(prompt, true));
    result.http_status = http.status_code;
    if (!http.error_code.empty()) {
        result.error_code = http.error_code;
        result.error_message = TrimForLog(http.error_message);
    } else {
        cJSON* root = cJSON_ParseWithLength(http.body.c_str(), http.body.size());
        if (http.status_code >= 200 && http.status_code < 300) {
            result.text = ExtractCandidateText(root);
            result.success = !result.text.empty();
            if (!result.success) {
                result.error_code = "empty_response";
                result.error_message = "Gemini returned no text";
            }
        } else {
            PopulateHttpError(root, http, &result.error_code, &result.error_message);
        }
        if (root != nullptr) {
            cJSON_Delete(root);
        }
    }

    if (result.success) {
        ESP_LOGI(kTag, "Gemini generateContent succeeded: http=%d chars=%u", result.http_status,
                 static_cast<unsigned>(result.text.size()));
    } else {
        ESP_LOGW(kTag, "Gemini generateContent failed: http=%d code=%s message=%s",
                 result.http_status,
                 result.error_code.empty() ? "<none>" : result.error_code.c_str(),
                 result.error_message.empty() ? "<none>" : result.error_message.c_str());
    }
    return result;
}

TokenCountResult CountTokens(const std::string& prompt)
{
    TokenCountResult result = {};
    const std::string api_key = GetEffectiveApiKey();
    const std::string model_name = GetEffectiveModelName();
    if (api_key.empty() || model_name.empty()) {
        result.error_code = "not_configured";
        result.error_message = "No Gemini API key configured";
        return result;
    }
    if (prompt.empty()) {
        result.success = true;  // an empty prompt is trivially zero tokens
        return result;
    }

    const std::string url = std::string(kGeminiApiBaseUrl) + model_name + ":countTokens";
    const HttpResponse http = PerformGeminiPost(url, api_key, BuildTextRequestBody(prompt, false));
    result.http_status = http.status_code;
    if (!http.error_code.empty()) {
        result.error_code = http.error_code;
        result.error_message = TrimForLog(http.error_message);
        return result;
    }

    cJSON* root = cJSON_ParseWithLength(http.body.c_str(), http.body.size());
    if (http.status_code >= 200 && http.status_code < 300) {
        cJSON* total = root != nullptr
                           ? cJSON_GetObjectItemCaseSensitive(root, "totalTokens")
                           : nullptr;
        if (cJSON_IsNumber(total)) {
            result.total_tokens = total->valueint;
            result.success = true;
        } else {
            result.error_code = "empty_response";
            result.error_message = "Gemini returned no token count";
        }
    } else {
        PopulateHttpError(root, http, &result.error_code, &result.error_message);
    }
    if (root != nullptr) {
        cJSON_Delete(root);
    }
    if (!result.success) {
        // Callers fall back to a size estimate, so this is debug-level to avoid chunking noise.
        ESP_LOGD(kTag, "Gemini countTokens failed: http=%d code=%s", result.http_status,
                 result.error_code.empty() ? "<none>" : result.error_code.c_str());
    }
    return result;
}

TranscriptionResult Transcribe(const recording_service::RecordedClip& clip)
{
    TranscriptionResult result = {};
    result.clip_duration_ms = clip.duration_ms();
    result.wav_bytes = clip.wav_byte_count();
    result.upload_chunk_count = ResolveUploadChunkCount(clip);

    const std::string api_key = GetEffectiveApiKey();
    const std::string model_name = GetEffectiveModelName();
    if (api_key.empty() || model_name.empty()) {
        result.error_code = "not_configured";
        result.error_message = "No Gemini API key configured";
        return result;
    }
    if (clip.empty()) {
        result.error_code = "empty_audio";
        result.error_message = "No recorded audio available";
        return result;
    }

    const int64_t task_started_us = esp_timer_get_time();
    // One pause across the upload start, the upload, and generateContent, so the
    // soft-AP stays down for every handshake in this transcription.
    OutboundAccessPointPause pause_ap;

    // 1. Start a resumable upload to obtain an upload URL.
    HttpResponse upload_start = PerformUploadStart(api_key, clip.wav_byte_count());
    if (!upload_start.error_code.empty() || upload_start.upload_url.empty() ||
        upload_start.status_code < 200 || upload_start.status_code >= 300) {
        result.http_status = upload_start.status_code;
        result.error_code =
            upload_start.error_code.empty() ? "upload_start_failed" : upload_start.error_code;
        result.error_message = TrimForLog(
            !upload_start.error_message.empty()
                ? upload_start.error_message
                : (!upload_start.body.empty() ? upload_start.body
                                              : "Failed to start Gemini file upload"));
        return result;
    }

    // 2. Stream the WAV (header + PCM chunks) and finalize the upload.
    const int64_t upload_started_us = esp_timer_get_time();
    HttpResponse upload_finalize = PerformUploadFinalizePcmWav(upload_start.upload_url, clip);
    result.http_status = upload_finalize.status_code;
    result.upload_elapsed_ms =
        static_cast<uint64_t>((esp_timer_get_time() - upload_started_us) / 1000ULL);
    if (!upload_finalize.error_code.empty() || upload_finalize.status_code < 200 ||
        upload_finalize.status_code >= 300) {
        result.error_code = upload_finalize.error_code.empty() ? "upload_finalize_failed"
                                                               : upload_finalize.error_code;
        result.error_message = TrimForLog(
            !upload_finalize.error_message.empty()
                ? upload_finalize.error_message
                : (!upload_finalize.body.empty() ? upload_finalize.body
                                                 : "Failed to upload Gemini audio file"));
        return result;
    }

    cJSON* file_root =
        cJSON_ParseWithLength(upload_finalize.body.c_str(), upload_finalize.body.size());
    const std::string file_uri = JsonNestedStringField(file_root, "file", "uri");
    if (file_root != nullptr) {
        cJSON_Delete(file_root);
    }
    if (file_uri.empty()) {
        result.error_code = "file_uri_missing";
        result.error_message = "Gemini upload did not return a file URI";
        return result;
    }

    // 3. generateContent referencing the uploaded file.
    HttpResponse http =
        PerformGenerateContentWithBody(api_key, model_name, BuildTranscriptRequestJson(file_uri));
    result.http_status = http.status_code;
    result.total_elapsed_ms =
        static_cast<uint64_t>((esp_timer_get_time() - task_started_us) / 1000ULL);
    if (!http.error_code.empty()) {
        result.error_code = http.error_code;
        result.error_message = TrimForLog(http.error_message);
        return result;
    }

    cJSON* root = cJSON_ParseWithLength(http.body.c_str(), http.body.size());
    if (http.status_code >= 200 && http.status_code < 300) {
        result.transcript = TrimForLog(ExtractCandidateText(root), 1U << 20);
        result.success = !result.transcript.empty();
        if (!result.success) {
            result.error_code = "empty_transcript";
            result.error_message = "Gemini returned no transcript text";
        }
    } else {
        PopulateHttpError(root, http, &result.error_code, &result.error_message);
    }
    if (root != nullptr) {
        cJSON_Delete(root);
    }
    return result;
}

bool BeginAuthentication()
{
    if (!TlsRecordAvailable() && !InternalHoleFitsRecord()) {
        LogTlsHeap("Auth not started, largest below record buffer");
        ArmAuthDelay(5LL * 1000 * 1000, "record buffer");
        return false;
    }
    std::string api_key;
    std::string model_name;
    ApiKeySource api_key_source = ApiKeySource::kNone;
    std::string api_key_last4;
    uint32_t auth_generation = 0;
    bool missing_api_key = false;
    bool task_alloc_failed = false;
    bool task_start_failed = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_initialized) {
            s_stored_api_key = LoadStoredApiKey();
            s_model_name = LoadAndMigrateModel();
            s_initialized = true;
        }
        if (s_request_in_flight) {
            return false;
        }

        api_key = GetEffectiveApiKeyLocked();
        if (api_key.empty()) {
            s_request_in_flight = false;
            s_auth_checked = false;
            s_authenticated = false;
            s_last_http_status = 0;
            s_last_status_message = "Authentication skipped";
            s_last_model_resource_name.clear();
            s_last_model_display_name.clear();
            SetLastErrorLocked("not_configured", "No Gemini API key configured");
            missing_api_key = true;
        } else if (!s_network_connected) {
            return false;
        }

        if (!missing_api_key) {
            s_request_in_flight = true;
            s_auth_checked = false;
            s_authenticated = false;
            s_last_http_status = 0;
            s_last_status_message = "Authenticating....";
            s_last_model_resource_name.clear();
            s_last_model_display_name.clear();
            ClearLastErrorLocked();
            model_name = GetEffectiveModelNameLocked();
            api_key_source = GetApiKeySourceLocked();
            api_key_last4 = GetApiKeyLast4Locked();
            auth_generation = ++s_auth_generation;
        }
    }

    if (missing_api_key) {
        Notify();
        return false;
    }

    // The handshake runs on gemini_auth, the same task Wi-Fi connect uses.
    // Notifying here would rebuild the Summarize page on the caller's stack
    // (input_callbacks is 4096 words) and overflow it.
    std::unique_ptr<AuthTaskContext> context(new (std::nothrow) AuthTaskContext{
        .api_key = std::move(api_key),
        .model_name = std::move(model_name),
        .generation = auth_generation,
    });
    if (context == nullptr) {
        task_alloc_failed = true;
    } else {
        TaskHandle_t task_handle = nullptr;
        // ESP-IDF stack depths are bytes for both create APIs. The stack is
        // PSRAM so it does not need the internal hole the TLS record buffer owns.
        constexpr uint32_t kAuthTaskStackBytes = kAuthTaskStackWords;
        const unsigned internal_free = static_cast<unsigned>(
            heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        const unsigned largest = static_cast<unsigned>(
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        ESP_LOGI(kTag,
                 "Creating gemini_auth stack %u bytes caps=SPIRAM|8BIT internal_free=%u largest=%u",
                 static_cast<unsigned>(kAuthTaskStackBytes), internal_free, largest);
        const BaseType_t created = xTaskCreatePinnedToCoreWithCaps(
            AuthenticationTask,
            "gemini_auth",
            kAuthTaskStackBytes,
            context.get(),
            followup_task_config::kPriorityGemini,
            &task_handle,
            followup_task_config::kSystemCore,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (created != pdPASS || task_handle == nullptr) {
            task_start_failed = true;
        } else {
            context.release();
        }
    }

    if (task_alloc_failed || task_start_failed) {
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            s_request_in_flight = false;
            s_last_status_message = "Failed to start Gemini authentication";
            SetLastErrorLocked(task_alloc_failed ? "task_alloc_failed" : "task_start_failed",
                               task_alloc_failed
                                   ? "Failed to allocate Gemini task context"
                                   : "Failed to start Gemini authentication task");
        }
        Notify();
        return false;
    }

    ESP_LOGI(kTag, "Starting Gemini authentication (model=%s, source=%s, key_last4=%s)",
             GetEffectiveModelName().c_str(),
             ApiKeySourceName(api_key_source),
             api_key_last4.empty() ? "none" : api_key_last4.c_str());
    return true;
}

bool RetryAuthenticationIfIdle()
{
    constexpr int64_t kMinRetryIntervalUs = 10LL * 1000 * 1000;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!ShouldStartAuthenticationLocked()) {
            return false;
        }
        const int64_t now_us = esp_timer_get_time();
        if (s_last_auth_retry_us != 0 && now_us - s_last_auth_retry_us < kMinRetryIntervalUs) {
            return false;
        }
        s_last_auth_retry_us = now_us;
    }
    ESP_LOGI(kTag, "Retrying Gemini authentication on demand");
    return BeginAuthentication();
}

LastFailure GetLastFailure()
{
    taskENTER_CRITICAL(&s_last_failure_lock);
    const LastFailure failure = s_last_failure;
    taskEXIT_CRITICAL(&s_last_failure_lock);
    return failure;
}

bool IsDnsFailure(const LastFailure& failure)
{
    return std::strstr(failure.detail, "RESOLVE_HOSTNAME") != nullptr;
}

bool IsTlsMemoryFailure(const LastFailure& failure)
{
    // mbedtls_ssl_setup -0x7F00 (MBEDTLS_ERR_SSL_ALLOC_FAILED): no 16.7 KB internal block.
    return std::strstr(failure.detail, "-0x7F00") != nullptr ||
           std::strstr(failure.detail, "SSL_SETUP_FAILED") != nullptr;
}

void SetNetworkState(bool connected, bool access_point_mode)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_network_connected = connected;
        s_access_point_mode = access_point_mode;
    }
    MaybeBeginAuthentication();
}

void RegisterPortalRoutes(httpd_handle_t server)
{
    if (server == nullptr) {
        return;
    }

    httpd_uri_t settings_get = {
        .uri = kPortalApiSettingsGeminiUri,
        .method = HTTP_GET,
        .handler = HandlePortalSettingsGet,
        .user_ctx = nullptr,
    };
    httpd_uri_t settings_patch = {
        .uri = kPortalApiSettingsGeminiUri,
        .method = HTTP_PATCH,
        .handler = HandlePortalSettingsPatch,
        .user_ctx = nullptr,
    };
    httpd_uri_t settings_reset = {
        .uri = kPortalApiSettingsGeminiResetUri,
        .method = HTTP_POST,
        .handler = HandlePortalSettingsReset,
        .user_ctx = nullptr,
    };
    httpd_uri_t runtime_get = {
        .uri = kPortalApiRuntimeGeminiUri,
        .method = HTTP_GET,
        .handler = HandlePortalRuntimeGet,
        .user_ctx = nullptr,
    };

    if (RegisterPortalRoute(server, &settings_get) != ESP_OK ||
        RegisterPortalRoute(server, &settings_patch) != ESP_OK ||
        RegisterPortalRoute(server, &settings_reset) != ESP_OK ||
        RegisterPortalRoute(server, &runtime_get) != ESP_OK) {
        ESP_LOGW(kTag, "Gemini portal routes are incomplete");
    }
}

const char* ApiKeySourceName(ApiKeySource source)
{
    switch (source) {
        case ApiKeySource::kSdkConfig:
            return "sdkconfig";
        case ApiKeySource::kNvs:
            return "nvs";
        case ApiKeySource::kNone:
        default:
            return "none";
    }
}

}  // namespace gemini_service
