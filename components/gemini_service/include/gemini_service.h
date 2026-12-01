#ifndef GEMINI_SERVICE_H_
#define GEMINI_SERVICE_H_

#include <cstdint>
#include <string>

#include "esp_err.h"
#include "esp_http_server.h"

namespace recording_service {
class RecordedClip;
}

namespace gemini_service {

enum class ApiKeySource : uint8_t {
    kNone = 0,
    kSdkConfig,
    kNvs,
};

struct SettingsSnapshot {
    bool configured = false;
    bool has_stored_api_key = false;
    bool has_sdkconfig_api_key = false;
    ApiKeySource api_key_source = ApiKeySource::kNone;
    std::string api_key_last4;
    std::string model_name;
};

struct RuntimeSnapshot {
    bool initialized = false;
    bool ready = false;
    bool request_in_flight = false;
    bool auth_checked = false;
    bool authenticated = false;
    bool supports_audio_understanding = false;
    bool supports_structured_output = false;
    int last_http_status = 0;
    std::string last_status_message;
    std::string last_model_resource_name;
    std::string last_model_display_name;
    std::string last_error_code;
    std::string last_error_message;
};

struct Snapshot {
    SettingsSnapshot settings = {};
    RuntimeSnapshot runtime = {};
};

struct Event {
    Snapshot snapshot = {};
};

struct SettingsPatch {
    bool has_api_key = false;
    std::string api_key;
    bool has_model_name = false;
    std::string model_name;
};

struct Result {
    bool success = false;
    bool validation_error = false;
    int status_code = 500;
    std::string field;
    std::string error_code;
    std::string message;
};

// Result of a synchronous text-generation (generateContent) call.
struct TextResult {
    bool success = false;
    int http_status = 0;
    std::string text = {};
    std::string error_code = {};
    std::string error_message = {};
};

// Result of a synchronous token-count (countTokens) call.
struct TokenCountResult {
    bool success = false;
    int http_status = 0;
    int total_tokens = 0;
    std::string error_code = {};
    std::string error_message = {};
};

// Result of a synchronous audio transcription (resumable upload + generateContent) call.
struct TranscriptionResult {
    bool success = false;
    int http_status = 0;
    std::string transcript = {};
    std::string error_code = {};
    std::string error_message = {};
    uint32_t clip_duration_ms = 0;
    size_t wav_bytes = 0;
    uint32_t upload_chunk_count = 0;
    uint64_t upload_elapsed_ms = 0;
    uint64_t total_elapsed_ms = 0;
};

// The most recent failed Gemini call of any kind (auth, text, tokens, transcription): what went
// wrong and when, for /api/status. Transport failures carry the esp-tls detail, e.g.
// "ESP_ERR_HTTP_CONNECT / ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME" for a DNS failure.
struct LastFailure {
    uint32_t count = 0;         // failures since boot
    uint32_t at_ms = 0;         // uptime of the latest one (0 = none yet)
    int http_status = 0;
    char code[32] = {};         // "transport_error", "http_error", an API status like "PERMISSION_DENIED"
    char detail[96] = {};
};

using EventHandler = void (*)(const Event& event, void* context);

esp_err_t Init();
void SetEventHandler(EventHandler handler, void* context);
Snapshot GetSnapshot();

Result ApplySettingsPatch(const SettingsPatch& patch);
Result ClearStoredApiKey();
// Steps the on-device model through the short built-in list and stores it.
Result CycleStoredModel();

bool HasApiKey();
std::string GetEffectiveApiKey();
std::string GetEffectiveModelName();
// Synchronous Gemini calls (block on HTTP; run them from a worker task, never a UI/input
// task). They use the effective API key + model and return the parsed result or an error.
TextResult GenerateText(const std::string& prompt);
TokenCountResult CountTokens(const std::string& prompt);
TranscriptionResult Transcribe(const recording_service::RecordedClip& clip);
bool BeginAuthentication();
// Re-run the key check if Gemini isn't ready but could be (key set, network up, nothing in
// flight). An auth that failed on a transport error (DNS, TLS) is otherwise only retried on the
// next network change. Rate-limited to one start per 10 s. Returns true if a check started.
bool RetryAuthenticationIfIdle();
LastFailure GetLastFailure();
// True when the detail of a transport failure says the host name didn't resolve.
bool IsDnsFailure(const LastFailure& failure);
// True when TLS setup failed for lack of memory (mbedtls_ssl_setup -0x7F00).
bool IsTlsMemoryFailure(const LastFailure& failure);
void SetNetworkState(bool connected, bool access_point_mode);
// Take the inbound TLS record buffer from the large internal hole before Wi-Fi
// association splits it. Safe to call once; later calls do nothing.
void ReserveTlsRecordBuffer();
void RegisterPortalRoutes(httpd_handle_t server);

const char* ApiKeySourceName(ApiKeySource source);

}  // namespace gemini_service

#endif  // GEMINI_SERVICE_H_
