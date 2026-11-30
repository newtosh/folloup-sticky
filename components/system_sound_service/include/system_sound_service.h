#ifndef SYSTEM_SOUND_SERVICE_H_
#define SYSTEM_SOUND_SERVICE_H_

#include "audio_codec.h"

#include <cstdint>
#include <functional>

enum class SoundCue : uint8_t {
    kNavigationMove = 0,
    kButtonActivate,
    kCharging,
    kComplete,
    kInterrupt,
    kLock,
    kLowBattery,
    kModalNotification,
    kOnline,
    kSpeaking,
    kStartup,
    kToggleOff,
    kToggleOn,
    kUnlock,
    kVolume,
};

enum class SoundCuePlaybackResult : uint8_t {
    kCompleted = 0,
    kDebounced,
    kSuperseded,
    kInterrupted,
    kFailed,
    // The cue was skipped because system sounds are muted (see SetMuted).
    kMuted,
};

class SystemSoundService {
public:
    static SystemSoundService& GetInstance();

    void Initialize(AudioCodec* codec);
    void PlayCue(SoundCue cue);
    void PlayCue(SoundCue cue, std::function<void(SoundCuePlaybackResult)> on_complete);

    // Global mute for every system sound cue (UI clicks, startup, lock, recording start/stop).
    // While muted, PlayCue does not touch the codec and completes immediately with kMuted.
    // Persistence lives in feedback_service; this is only the in-memory switch.
    void SetMuted(bool muted);
    bool IsMuted() const;

private:
    SystemSoundService() = default;
};

#endif  // SYSTEM_SOUND_SERVICE_H_
