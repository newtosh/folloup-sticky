#include "transcription_service.h"

#include <memory>
#include <mutex>
#include <new>
#include <string>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "followup_task_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "gemini_service.h"

namespace transcription_service {
namespace {

constexpr const char* kTag = "TranscriptionSvc";
constexpr uint32_t kWorkerTaskStackWords = 8192;

struct TaskContext {
    recording_service::RecordedClipPtr clip = {};
};

std::mutex s_mutex;
EventHandler s_event_handler = nullptr;
void* s_event_context = nullptr;
bool s_initialized = false;
bool s_request_in_flight = false;
int s_last_http_status = 0;
std::string s_last_status_message = {};
std::string s_last_error_code = {};
std::string s_last_error_message = {};
std::string s_last_transcript = {};

Snapshot BuildSnapshotLocked()
{
    Snapshot snapshot = {};
    snapshot.initialized = s_initialized;
    snapshot.provider_ready = gemini_service::GetSnapshot().runtime.ready;
    snapshot.request_in_flight = s_request_in_flight;
    snapshot.last_http_status = s_last_http_status;
    snapshot.last_status_message = s_last_status_message;
    snapshot.last_error_code = s_last_error_code;
    snapshot.last_error_message = s_last_error_message;
    snapshot.last_transcript = s_last_transcript;
    return snapshot;
}

void NotifyLocked()
{
    EventHandler handler = s_event_handler;
    void* context = s_event_context;
    if (handler == nullptr) {
        return;
    }
    const Event event = {
        .snapshot = BuildSnapshotLocked(),
    };
    handler(event, context);
}

// Runs the (blocking) Gemini audio transcription and publishes the result. The Gemini HTTP now
// lives in gemini_service::Transcribe; this service owns the async lifecycle + snapshot/events.
void WorkerTask(void* raw_context)
{
    std::unique_ptr<TaskContext> context(static_cast<TaskContext*>(raw_context));
    if (!context || !context->clip || context->clip->empty()) {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_request_in_flight = false;
        s_last_http_status = 0;
        s_last_status_message = "Transcription failed";
        s_last_error_code = "empty_audio";
        s_last_error_message = "No recorded audio available";
        s_last_transcript.clear();
        NotifyLocked();
        vTaskDeleteWithCaps(nullptr);
        return;
    }

    const gemini_service::TranscriptionResult result = gemini_service::Transcribe(*context->clip);

    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_request_in_flight = false;
        s_last_http_status = result.http_status;
        if (result.success) {
            s_last_status_message = "Transcript ready";
            s_last_error_code.clear();
            s_last_error_message.clear();
            s_last_transcript = result.transcript;
            ESP_LOGI(kTag,
                     "Gemini transcription succeeded: chars=%u wav_bytes=%u clip_ms=%u "
                     "upload_chunks=%u upload_elapsed_ms=%llu total_elapsed_ms=%llu",
                     static_cast<unsigned>(s_last_transcript.size()),
                     static_cast<unsigned>(result.wav_bytes),
                     static_cast<unsigned>(result.clip_duration_ms),
                     static_cast<unsigned>(result.upload_chunk_count),
                     static_cast<unsigned long long>(result.upload_elapsed_ms),
                     static_cast<unsigned long long>(result.total_elapsed_ms));
        } else {
            s_last_status_message = "Transcription failed";
            s_last_error_code = result.error_code;
            s_last_error_message = result.error_message;
            s_last_transcript.clear();
            ESP_LOGW(kTag, "Gemini transcription failed: http=%d code=%s message=%s",
                     result.http_status, s_last_error_code.c_str(), s_last_error_message.c_str());
        }
        NotifyLocked();
    }

    vTaskDeleteWithCaps(nullptr);
}

}  // namespace

esp_err_t Init()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_initialized) {
        return ESP_OK;
    }

    s_initialized = true;
    s_request_in_flight = false;
    s_last_http_status = 0;
    s_last_status_message = gemini_service::GetSnapshot().runtime.ready
                                ? "Gemini ready for transcription"
                                : "Gemini transcription unavailable";
    s_last_error_code.clear();
    s_last_error_message.clear();
    s_last_transcript.clear();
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

bool RefuseTranscription(const char* code, const char* detail)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_request_in_flight = false;
        s_last_http_status = 0;
        s_last_status_message = std::string("Transcription unavailable: ") + code;
        s_last_error_code = code;
        s_last_error_message = detail;
        s_last_transcript.clear();
        NotifyLocked();
    }
    ESP_LOGW(kTag, "Transcription unavailable: %s", code);
    return false;
}

bool BeginTranscription(recording_service::RecordedClipPtr clip)
{
    if (Init() != ESP_OK) {
        ESP_LOGW(kTag, "Transcription unavailable: init_failed");
        return false;
    }

    const gemini_service::Snapshot gemini_snapshot = gemini_service::GetSnapshot();
    const std::string api_key = gemini_service::GetEffectiveApiKey();

    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_request_in_flight) {
            s_last_status_message = "Transcription unavailable: request_in_flight";
            s_last_error_code = "request_in_flight";
            s_last_error_message = "A transcription request is already running";
            NotifyLocked();
            ESP_LOGW(kTag, "Transcription unavailable: request_in_flight");
            return false;
        }
    }
    if (!gemini_snapshot.runtime.ready || api_key.empty()) {
        return RefuseTranscription(gemini_snapshot.settings.configured ? "provider_not_ready"
                                                                       : "not_configured",
                                   gemini_snapshot.settings.configured
                                       ? "Gemini is not ready yet"
                                       : "No Gemini API key configured");
    }
    if (!clip || clip->empty()) {
        return RefuseTranscription("empty_audio", "No recorded audio available");
    }

    {
        std::lock_guard<std::mutex> lock(s_mutex);

        s_request_in_flight = true;
        s_last_http_status = 0;
        s_last_status_message = "Transcribing recording";
        s_last_error_code.clear();
        s_last_error_message.clear();
        s_last_transcript.clear();
        NotifyLocked();
    }

    TaskContext* task_context = new (std::nothrow) TaskContext();
    if (task_context == nullptr) {
        return RefuseTranscription("task_context_alloc_failed",
                                   "Failed to allocate transcription task context");
    }
    task_context->clip = std::move(clip);

    TaskHandle_t task = nullptr;
    // HTTP and mbedTLS only. The transcript file is written on this stack (SD is
    // fine); the archive NVS commit is deferred onto the storage worker.
    constexpr uint32_t kWorkerTaskStackBytes = kWorkerTaskStackWords;
    const unsigned internal_free = static_cast<unsigned>(
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    const unsigned largest = static_cast<unsigned>(
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    ESP_LOGI(kTag,
             "Creating transcription stack %u bytes caps=SPIRAM|8BIT internal_free=%u largest=%u",
             static_cast<unsigned>(kWorkerTaskStackBytes), internal_free, largest);
    const BaseType_t created = xTaskCreatePinnedToCoreWithCaps(
        WorkerTask, "transcription", kWorkerTaskStackBytes, task_context,
        followup_task_config::kPriorityGemini, &task, followup_task_config::kSystemCore,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (created != pdPASS) {
        delete task_context;
        return RefuseTranscription("task_start_failed", "Failed to queue transcription task");
    }

    ESP_LOGI(kTag, "Starting Gemini transcription: samples=%u",
             static_cast<unsigned>(task_context->clip->sample_count()));
    return true;
}

}  // namespace transcription_service
