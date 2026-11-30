#include "feedback_service.h"

#include "esp_log.h"
#include "nvs.h"
#include "waveshare_board.h"
#include "system_sound_service.h"

namespace feedback_service {
namespace {

constexpr const char* kTag = "FeedbackService";
constexpr const char* kAudioNvsNamespace = "audio";
constexpr const char* kMutedNvsKey = "muted";

bool LoadMutedSetting()
{
    nvs_handle_t handle = 0;
    if (nvs_open(kAudioNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return false;  // Namespace not created yet: never muted.
    }
    uint8_t muted = 0;
    const esp_err_t err = nvs_get_u8(handle, kMutedNvsKey, &muted);
    nvs_close(handle);
    return err == ESP_OK && muted != 0;
}

esp_err_t SaveMutedSetting(bool muted)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kAudioNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(handle, kMutedNvsKey, muted ? 1 : 0);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

// Maps a feedback event onto the closest system-sound cue (played through the
// ES8311 codec). There is no dedicated buzzer on this board.
SoundCue CueForEvent(FeedbackEvent event)
{
    switch (event) {
        case FeedbackEvent::kStartup:
            return SoundCue::kStartup;
        case FeedbackEvent::kGeminiConnected:
            return SoundCue::kOnline;
        case FeedbackEvent::kLock:
            return SoundCue::kLock;
        case FeedbackEvent::kUnlock:
            return SoundCue::kUnlock;
        case FeedbackEvent::kRecordingStart:
            return SoundCue::kButtonActivate;
        case FeedbackEvent::kModalOpen:
            return SoundCue::kModalNotification;
        case FeedbackEvent::kButtonClick:
        case FeedbackEvent::kButtonDoubleClick:
        case FeedbackEvent::kButtonLongPress:
            return SoundCue::kButtonActivate;
        case FeedbackEvent::kTouchContact:
            return SoundCue::kNavigationMove;
        case FeedbackEvent::kShutdown:
            return SoundCue::kModalNotification;
        case FeedbackEvent::kError:
        default:
            return SoundCue::kInterrupt;
    }
}

}  // namespace

esp_err_t Init()
{
    // Apply the saved mute state before the sound service starts, so the startup cue (and
    // every cue after it) already respects it.
    const bool muted = LoadMutedSetting();
    SystemSoundService::GetInstance().SetMuted(muted);
    ESP_LOGI(kTag, "System sound mute loaded from NVS: %s", muted ? "muted" : "unmuted");

    AudioCodec* codec = waveshare_board::GetAudioCodec();
    if (codec == nullptr) {
        ESP_LOGW(kTag, "Audio codec unavailable; feedback cues disabled");
        return ESP_ERR_NOT_FOUND;
    }

    // Starts the sound-service playback task and warms (decodes) the cue cache.
    SystemSoundService::GetInstance().Initialize(codec);
    ESP_LOGI(kTag, "Feedback service initialized (audio cues via ES8311)");
    return ESP_OK;
}

esp_err_t Play(FeedbackEvent event)
{
    SystemSoundService::GetInstance().PlayCue(CueForEvent(event));
    return ESP_OK;
}

bool IsMuted()
{
    return SystemSoundService::GetInstance().IsMuted();
}

esp_err_t SetMuted(bool muted)
{
    SystemSoundService::GetInstance().SetMuted(muted);
    const esp_err_t err = SaveMutedSetting(muted);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Saving mute state failed: %s", esp_err_to_name(err));
    }
    return err;
}

}  // namespace feedback_service
