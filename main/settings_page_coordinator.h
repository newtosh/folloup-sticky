#ifndef SETTINGS_PAGE_COORDINATOR_H_
#define SETTINGS_PAGE_COORDINATOR_H_

#include <cstdint>
#include <string>

#include "epaper_ui/settings_page.h"
#include "gemini_service.h"
#include "todoist_service.h"
#include "page_navigation/navigation_model.h"
#include "page_navigation/roving_focus.h"
#include "power_service.h"
#include "storage_service.h"
#include "timezone_service.h"
#include "wifi_service.h"

// Settings is one screen (ScreenId::kSettings) showing one of several sections: the root list
// and its sub-pages. Each section is a const row table in flash; the coordinator projects the
// current section's table plus live values into a generic list state.
enum class SettingsSection : uint8_t {
    kRoot = 0,
    kConnectGroup,
    kDeviceGroup,
    kSystemGroup,
    kConnect,
    kGemini,
    kTodoist,
    kTimeSleep,
    kPower,
    kSound,
    kStorage,
    kAbout,
};

enum class SettingsAction : uint8_t {
    kNone = 0,
    kOpenConnectGroup,
    kOpenDeviceGroup,
    kOpenSystemGroup,
    kOpenConnect,
    kOpenGemini,
    kOpenTodoist,
    kOpenTimeSleep,
    kOpenPower,
    kOpenSound,
    kOpenStorage,
    kOpenAbout,
    kOpenActionWheel,
    kOpenWifiNetwork,
    kOpenTimeSetting,
    kToggleWifi,
    kToggleAccessPoint,
    kToggleSounds,
    kEnableOtg,
    kFormatSd,
    kShowTutorial,
    kTurnOnAccessPoint,
    kClearGeminiKey,
    kCycleGeminiModel,
    kToggleTodoist,
    kTestTodoist,
    kShutDown,
};

// Live values the rows show. Gathered by the runtime outside the coordinator's lock.
struct SettingsInputs {
    wifi_service::UiState wifi = {};
    storage_service::Snapshot storage = {};
    bool has_storage_stats = false;
    storage_service::StorageStats storage_stats = {};
    gemini_service::SettingsSnapshot gemini = {};
    todoist_service::Settings todoist = {};
    std::string todoist_error = {};
    timezone_service::Snapshot time = {};
    std::string clock_text = {};
    int battery_percent = -1;
    bool battery_charging = false;
    int last_power_off_raw = -1;
    bool sounds_muted = false;
    bool recording = false;
};

class SettingsPageCoordinator {
public:
    SettingsPageCoordinator();

    // Opens `section` with focus on the row that runs `focus_action`, or on the first row.
    void Show(SettingsSection section, SettingsAction focus_action = SettingsAction::kNone);
    SettingsSection section() const { return section_; }
    bool MoveFocus(int delta);
    bool SetFocusIndex(int index);
    bool IsRoleFocused(page_navigation::NavigationItemRole role) const;
    SettingsAction FocusedAction() const;

    // "Clear key" needs two presses: the first arms it (label changes), moving focus or leaving
    // the page disarms it.
    bool clear_key_armed() const { return clear_key_armed_; }
    void set_clear_key_armed(bool armed) { clear_key_armed_ = armed; }
    bool info_open() const { return info_open_; }
    void set_info_open(bool open) { info_open_ = open; }

    void BuildState(const SettingsInputs& inputs, epaper_ui::SettingsPageState* out) const;

    const page_navigation::NavigationModel& navigation_model() const { return navigation_model_; }
    const page_navigation::RovingFocus& focus() const { return focus_; }

    // The sub-page a row opens (kRoot when it opens none), and the root row that opens a section.
    static SettingsSection SectionOpenedBy(SettingsAction action);
    static SettingsAction ActionOpening(SettingsSection section);
    // kRoot for the landing, which has no parent inside Settings.
    static SettingsSection ParentOf(SettingsSection section);
    static const char* SectionName(SettingsSection section);

private:
    // Live portal lines. Notes are string_views, so the text has to outlive BuildState.
    mutable char portal_hint_[6][48] = {};
    mutable char version_[32] = {};
    SettingsSection section_ = SettingsSection::kRoot;
    bool clear_key_armed_ = false;
    bool info_open_ = false;
    page_navigation::NavigationModel navigation_model_ =
        page_navigation::BuildSettingsPageNavigationModel(false, nullptr, 0, false);
    page_navigation::RovingFocus focus_{navigation_model_.item_count, 0};
};

#endif  // SETTINGS_PAGE_COORDINATOR_H_
