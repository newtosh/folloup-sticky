#ifndef FEEDBACK_SERVICE_H_
#define FEEDBACK_SERVICE_H_

#include "esp_err.h"

namespace feedback_service {

enum class FeedbackEvent {
    kStartup,
    kGeminiConnected,
    kLock,
    kUnlock,
    kRecordingStart,
    kModalOpen,
    kButtonClick,
    kButtonDoubleClick,
    kButtonLongPress,
    kTouchContact,
    kShutdown,
    kError,
};

esp_err_t Init();
esp_err_t Play(FeedbackEvent event);

// System-sound mute. Init() loads the saved state from NVS (namespace "audio", key "muted",
// u8 0/1, default unmuted) before any cue can play. SetMuted() applies it immediately and
// persists it.
bool IsMuted();
esp_err_t SetMuted(bool muted);

}  // namespace feedback_service

#endif  // FEEDBACK_SERVICE_H_
