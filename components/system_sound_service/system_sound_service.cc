#include "system_sound_service_internal.h"

#include <atomic>

#include "esp_log.h"

using system_sound_service_internal::SystemSoundServiceImpl;

namespace {

constexpr const char* kMuteTag = "SystemSoundService";
std::atomic<bool> s_muted{false};

}  // namespace

SystemSoundService& SystemSoundService::GetInstance() {
    static SystemSoundService instance;
    return instance;
}

void SystemSoundService::Initialize(AudioCodec* codec) {
    SystemSoundServiceImpl::GetInstance().Initialize(codec);
}

void SystemSoundService::PlayCue(SoundCue cue) {
    PlayCue(cue, nullptr);
}

void SystemSoundService::PlayCue(SoundCue cue,
                                 std::function<void(SoundCuePlaybackResult)> on_complete) {
    if (s_muted.load(std::memory_order_acquire)) {
        ESP_LOGD(kMuteTag, "Muted; skipping cue %u", static_cast<unsigned>(cue));
        // Same synchronous completion contract as the impl's own failure path.
        if (on_complete) {
            on_complete(SoundCuePlaybackResult::kMuted);
        }
        return;
    }
    SystemSoundServiceImpl::GetInstance().PlayCue(cue, std::move(on_complete));
}

void SystemSoundService::SetMuted(bool muted) {
    s_muted.store(muted, std::memory_order_release);
    ESP_LOGI(kMuteTag, "System sounds %s", muted ? "muted" : "unmuted");
}

bool SystemSoundService::IsMuted() const {
    return s_muted.load(std::memory_order_acquire);
}
