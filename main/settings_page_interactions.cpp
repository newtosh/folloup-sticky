#include "settings_page_interactions.h"

#include "shared_page_interactions.h"

namespace settings_page_interactions {
namespace {

ActivateResult Handled(ActivateIntent intent)
{
    return {
        .intent = intent,
        .handled = true,
        .play_activate_cue = true,
    };
}

template <typename Callback, typename... Args>
void Run(const Callback& callback, Args... args)
{
    if (callback) {
        callback(args...);
    }
}

}  // namespace

ActivateResult HandlePrimaryActivate(const SettingsPageCoordinator& coordinator)
{
    using page_navigation::NavigationItemRole;
    if (coordinator.IsRoleFocused(NavigationItemRole::kFooterHome)) {
        return Handled(ActivateIntent::kShowHome);
    }
    // Footer Settings from inside a sub-page jumps to the Settings root.
    if (coordinator.IsRoleFocused(NavigationItemRole::kFooterSettings)) {
        return Handled(ActivateIntent::kShowSettingsRoot);
    }
    // The back chevron goes up exactly one level, the same as ACTION double-click.
    if (coordinator.IsRoleFocused(NavigationItemRole::kSettingsBack)) {
        return Handled(ActivateIntent::kNavigateBack);
    }
    if (coordinator.IsRoleFocused(NavigationItemRole::kSettingsInfo)) {
        return Handled(ActivateIntent::kToggleInfo);
    }

    const SettingsAction action = coordinator.FocusedAction();
    const SettingsSection target = SettingsPageCoordinator::SectionOpenedBy(action);
    if (target != SettingsSection::kRoot) {
        ActivateResult result = Handled(ActivateIntent::kOpenSection);
        result.section = target;
        return result;
    }
    switch (action) {
        case SettingsAction::kOpenWifiNetwork:
            return Handled(ActivateIntent::kShowWifi);
        case SettingsAction::kOpenTimeSetting:
            return Handled(ActivateIntent::kShowTime);
        case SettingsAction::kToggleWifi:
            return Handled(ActivateIntent::kToggleWifi);
        case SettingsAction::kToggleAccessPoint:
            return Handled(ActivateIntent::kToggleAccessPoint);
        case SettingsAction::kToggleSounds:
            return Handled(ActivateIntent::kToggleSounds);
        case SettingsAction::kEnableOtg:
            return Handled(ActivateIntent::kEnableOtg);
        case SettingsAction::kFormatSd:
            return Handled(ActivateIntent::kShowFormatSdModal);
        case SettingsAction::kShowTutorial:
            return Handled(ActivateIntent::kShowOnboarding);
        case SettingsAction::kTurnOnAccessPoint:
            return Handled(ActivateIntent::kTurnOnAccessPoint);
        case SettingsAction::kClearGeminiKey:
            return Handled(ActivateIntent::kClearGeminiKey);
        case SettingsAction::kCycleGeminiModel:
            return Handled(ActivateIntent::kCycleGeminiModel);
        case SettingsAction::kToggleTodoist:
            return Handled(ActivateIntent::kToggleTodoist);
        case SettingsAction::kTestTodoist:
            return Handled(ActivateIntent::kTestTodoist);
        case SettingsAction::kShutDown:
            return Handled(ActivateIntent::kShutDown);
        case SettingsAction::kOpenActionWheel:
            return Handled(ActivateIntent::kShowActionWheel);
        default:
            // Sticky / Todos footer buttons are handled centrally (page_input_runtime).
            return {};
    }
}

void ApplyPrimaryActivateResult(const ActivateResult& result,
                                const ActivateCallbacks& callbacks)
{
    if (!result.handled) {
        return;
    }

    switch (result.intent) {
        case ActivateIntent::kShowHome:
            Run(callbacks.show_home);
            return;
        case ActivateIntent::kShowSettingsRoot:
            Run(callbacks.show_settings_root);
            return;
        case ActivateIntent::kNavigateBack:
            Run(callbacks.navigate_back);
            return;
        case ActivateIntent::kOpenSection:
            Run(callbacks.open_section, result.section);
            return;
        case ActivateIntent::kShowWifi:
            Run(callbacks.show_wifi);
            return;
        case ActivateIntent::kShowTime:
            Run(callbacks.show_time);
            return;
        case ActivateIntent::kToggleWifi:
            Run(callbacks.toggle_wifi);
            return;
        case ActivateIntent::kToggleAccessPoint:
            Run(callbacks.toggle_access_point);
            return;
        case ActivateIntent::kToggleSounds:
            Run(callbacks.toggle_sounds);
            return;
        case ActivateIntent::kEnableOtg:
            Run(callbacks.enable_otg);
            return;
        case ActivateIntent::kShowFormatSdModal:
            Run(callbacks.show_format_sd_modal);
            return;
        case ActivateIntent::kShowOnboarding:
            Run(callbacks.show_onboarding);
            return;
        case ActivateIntent::kTurnOnAccessPoint:
            Run(callbacks.turn_on_access_point);
            return;
        case ActivateIntent::kClearGeminiKey:
            Run(callbacks.clear_gemini_key);
            return;
        case ActivateIntent::kCycleGeminiModel:
            Run(callbacks.cycle_gemini_model);
            return;
        case ActivateIntent::kToggleTodoist:
            Run(callbacks.toggle_todoist);
            return;
        case ActivateIntent::kTestTodoist:
            Run(callbacks.test_todoist);
            return;
        case ActivateIntent::kShutDown:
            Run(callbacks.shut_down);
            return;
        case ActivateIntent::kShowActionWheel:
            Run(callbacks.show_action_wheel);
            return;
        case ActivateIntent::kToggleInfo:
            Run(callbacks.toggle_info);
            return;
        case ActivateIntent::kRefresh:
            Run(callbacks.refresh);
            return;
        case ActivateIntent::kNone:
        default:
            return;
    }
}

FocusMoveResult HandleMoveFocus(SettingsPageCoordinator& coordinator, int delta)
{
    return shared_page_interactions::HandleMoveFocus(coordinator, delta);
}

}  // namespace settings_page_interactions
