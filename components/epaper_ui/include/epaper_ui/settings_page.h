#ifndef EPAPER_UI_SETTINGS_PAGE_H_
#define EPAPER_UI_SETTINGS_PAGE_H_

#include <array>
#include <cstdint>
#include <string_view>

#include "epaper_ui/global_footer.h"
#include "epaper_ui/sd_status.h"
#include "epaper_ui/status_bar.h"

namespace epaper_ui {

// One generic list page draws the Settings root and every Settings sub-page: H2 section
// headers, label/value rows (a chevron marks rows that open a sub-page), toggles, full-width
// buttons, small notes and the SD card status bar.
enum class SettingsEntryKind : uint8_t {
    kHeader = 0,
    kRow,
    kToggle,
    kButton,
    kNote,
    kSdStatus,
};

inline constexpr int kSettingsMaxEntries = 14;
inline constexpr int kSettingsValueMaxLength = 32;

struct SettingsEntryState {
    SettingsEntryKind kind = SettingsEntryKind::kNote;
    bool selected = false;
    bool chevron = false;    // row opens a sub-page
    bool disabled = false;   // greyed out ("future"): value drawn on a hatched pill
    bool toggle_on = false;  // kToggle only
    std::string_view label = {};
    char value[kSettingsValueMaxLength] = {};
};

struct SettingsPageState {
    int navigation_focus_index = -1;
    std::string_view title_text = "Settings";
    bool show_back = false;
    bool back_selected = false;
    int entry_count = 0;
    std::array<SettingsEntryState, kSettingsMaxEntries> entries = {};
    SdStatusState storage_status = {};
    // Category pages only. The landing uses the info box instead.
    std::string_view footer_hint = {};
    // Landing only. Read-only, lower right, never a focus stop.
    std::string_view version_text = {};
    bool show_info = false;
    bool info_selected = false;
    bool info_open = false;
};

void DrawSettingsPage(uint8_t* framebuffer,
                      int raw_width,
                      int raw_height,
                      int portrait_width,
                      int portrait_height,
                      const SettingsPageState& state,
                      const StatusBarState& status_bar_state,
                      const GlobalFooterState& footer_state);

}  // namespace epaper_ui

#endif  // EPAPER_UI_SETTINGS_PAGE_H_
