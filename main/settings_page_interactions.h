#ifndef SETTINGS_PAGE_INTERACTIONS_H_
#define SETTINGS_PAGE_INTERACTIONS_H_

#include <cstdint>
#include <functional>

#include "page_action_result.h"
#include "settings_page_coordinator.h"

namespace settings_page_interactions {

enum class ActivateIntent : uint8_t {
    kNone = 0,
    kShowHome,
    kShowSettingsRoot,
    kNavigateBack,
    kOpenSection,
    kShowWifi,
    kShowTime,
    kToggleWifi,
    kToggleAccessPoint,
    kToggleSounds,
    kEnableOtg,
    kShowFormatSdModal,
    kShowOnboarding,
    kTurnOnAccessPoint,
    kClearGeminiKey,
    kCycleGeminiModel,
    kToggleTodoist,
    kTestTodoist,
    kShutDown,
    kShowActionWheel,
    kToggleInfo,
    kRefresh,  // the page changed in place (e.g. "Clear key" armed): redraw it
};

struct ActivateResult {
    ActivateIntent intent = ActivateIntent::kNone;
    bool handled = false;
    bool play_activate_cue = false;
    SettingsSection section = SettingsSection::kRoot;  // kOpenSection only
};

using FocusMoveResult = page_actions::FocusMoveOutcome;

struct ActivateCallbacks {
    std::function<void()> show_home;
    std::function<void()> show_settings_root;
    std::function<void()> navigate_back;
    std::function<void(SettingsSection)> open_section;
    std::function<void()> show_wifi;
    std::function<void()> show_time;
    std::function<void()> toggle_wifi;
    std::function<void()> toggle_access_point;
    std::function<void()> toggle_sounds;
    std::function<void()> enable_otg;
    std::function<void()> show_format_sd_modal;
    std::function<void()> show_onboarding;
    std::function<void()> turn_on_access_point;
    std::function<void()> clear_gemini_key;
    std::function<void()> cycle_gemini_model;
    std::function<void()> toggle_todoist;
    std::function<void()> test_todoist;
    std::function<void()> shut_down;
    std::function<void()> show_action_wheel;
    std::function<void()> toggle_info;
    std::function<void()> refresh;
};

ActivateResult HandlePrimaryActivate(const SettingsPageCoordinator& coordinator);
void ApplyPrimaryActivateResult(const ActivateResult& result,
                                const ActivateCallbacks& callbacks);
FocusMoveResult HandleMoveFocus(SettingsPageCoordinator& coordinator, int delta);

}  // namespace settings_page_interactions

#endif  // SETTINGS_PAGE_INTERACTIONS_H_
