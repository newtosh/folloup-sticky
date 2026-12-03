#ifndef SETTINGS_PAGE_RUNTIME_H_
#define SETTINGS_PAGE_RUNTIME_H_

#include <cstdint>

#include "app_interaction_target.h"
#include "display_service.h"
#include "esp_err.h"
#include "footer_runtime.h"
#include "page_action_result.h"
#include "settings_page_coordinator.h"
#include "settings_page_interactions.h"

namespace settings_page_runtime {

// Placement-new the PSRAM page state. Call before any storage or Wi-Fi event
// can reach UpdateDisplayState. Events that arrive earlier return
// ESP_ERR_INVALID_STATE and do not touch the unconstructed objects.
esp_err_t Init();

esp_err_t UpdateDisplayState();
esp_err_t UpdateDisplayStateAndRequestRefresh(
    display_service::RefreshMode refresh_mode = display_service::RefreshMode::kPartial);
esp_err_t UpdateDisplayStateAndRequestRefresh(
    const display_service::RefreshRequest& refresh_request);
page_actions::FocusMoveOutcome MoveFocus(int delta);
settings_page_interactions::ActivateResult ActivateFocusedItem();

footer_runtime::ProjectionState BuildFooterProjectionState();
page_actions::FocusUpdateOutcome FocusFooterItem(footer_runtime::FooterFocusItem item);

// Shows the section asked for by the last RequestSection (once), else the Settings root.
void ResetFocus();

// The next ResetFocus (i.e. the next ShowSettingsScreen) opens `section`, focused on the row
// that runs `focus_action` (or its first row).
void RequestSection(SettingsSection section, SettingsAction focus_action = SettingsAction::kNone);

// Back one level from the current section: requests the parent (the root, focused on the row
// that opened this sub-page). Returns false at the root, which has no parent inside Settings.
bool RequestParentSection();

// Landing info box. Toggle is BOOT on the icon. Close is double-click, and it does not
// also leave Settings. Both return whether the box changed.
bool ToggleInfoBox();
bool CloseInfoBox();

SettingsSection CurrentSection();

}  // namespace settings_page_runtime

#endif  // SETTINGS_PAGE_RUNTIME_H_
