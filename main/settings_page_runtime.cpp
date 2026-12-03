#include "settings_page_runtime.h"

#include <climits>
#include <mutex>
#include <new>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "ext_ram_bss.h"
#include "feedback_service.h"
#include "gemini_service.h"
#include "page_navigation/navigation_model.h"
#include "page_navigation/page_focus_projection.h"
#include "power_service.h"
#include "recording_service.h"
#include "settings_page_coordinator.h"
#include "settings_page_interactions.h"
#include "status_bar_runtime.h"
#include "storage_service.h"
#include "timezone_service.h"
#include "ui_refresh_runtime.h"
#include "wifi_service.h"

namespace settings_page_runtime {
namespace {

constexpr const char* kTag = "SettingsPageRuntime";

std::mutex s_mutex;
// Issue #3: these hold std::string / std::vector, so they cannot live in
// EXT_RAM_BSS (zero-fill, no constructor). Allocated in PSRAM and placement-new'd
// by Init(). Null until then; every public entry checks ReadyLocked().
SettingsPageCoordinator* s_coordinator = nullptr;
SettingsInputs* s_inputs = nullptr;
epaper_ui::SettingsPageState* s_page_state = nullptr;
static_assert(!ext_ram_bss::IsSafe<SettingsPageCoordinator>());
static_assert(!ext_ram_bss::IsSafe<SettingsInputs>());
static_assert(!ext_ram_bss::IsSafe<epaper_ui::SettingsPageState>());

template <typename T>
T* NewInPsram()
{
    void* memory = heap_caps_aligned_alloc(alignof(T), sizeof(T),
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (memory == nullptr) {
        return nullptr;
    }
    return new (memory) T();
}

template <typename T>
void FreeInPsram(T* object)
{
    if (object == nullptr) {
        return;
    }
    object->~T();
    heap_caps_free(object);
}

bool ReadyLocked()
{
    return s_coordinator != nullptr;
}

int32_t s_interaction_generation = 1;
bool s_has_pending_section = false;
SettingsSection s_pending_section = SettingsSection::kRoot;
SettingsAction s_pending_focus_action = SettingsAction::kNone;
// PMIC REG21 is read once at boot and never changes afterwards.
int s_last_power_off_raw = INT_MIN;

void AdvanceInteractionGenerationLocked()
{
    if (s_interaction_generation == INT32_MAX) {
        s_interaction_generation = 1;
    } else {
        ++s_interaction_generation;
    }
}

footer_runtime::FooterFocusItem FooterItemForSelectedIndex(int selected_index)
{
    switch (selected_index) {
        case 1:
            return footer_runtime::FooterFocusItem::kSettings;
        case 2:
            return footer_runtime::FooterFocusItem::kWifi;
        case 3:
            return footer_runtime::FooterFocusItem::kTime;
        case 0:
            return footer_runtime::FooterFocusItem::kHome;
        case 4:
            return footer_runtime::FooterFocusItem::kSticky;
        case 6:
            return footer_runtime::FooterFocusItem::kTodos;
        default:
            return footer_runtime::FooterFocusItem::kNone;
    }
}

page_navigation::NavigationItemRole FooterRoleForFooterItem(footer_runtime::FooterFocusItem item)
{
    switch (item) {
        case footer_runtime::FooterFocusItem::kSettings:
            return page_navigation::NavigationItemRole::kFooterSettings;
        case footer_runtime::FooterFocusItem::kHome:
            return page_navigation::NavigationItemRole::kFooterHome;
        case footer_runtime::FooterFocusItem::kSticky:
            return page_navigation::NavigationItemRole::kFooterSticky;
        case footer_runtime::FooterFocusItem::kTodos:
            return page_navigation::NavigationItemRole::kFooterTodos;
        default:
            return page_navigation::NavigationItemRole::kUnknown;
    }
}

footer_runtime::FooterFocusItem FooterItemForFocusIndex(int focus_index)
{
    const page_navigation::PageFocusProjection projection =
        page_navigation::ProjectPageFocus(s_coordinator->navigation_model(),
                                          page_navigation::NavigationItemSection::kSettingsPageMenu,
                                          focus_index,
                                          -1,
                                          -1);
    return FooterItemForSelectedIndex(projection.footer_selected_index);
}

footer_runtime::ProjectionState BuildFooterProjectionStateLocked()
{
    footer_runtime::ProjectionState state = {};
    state.focused_item = FooterItemForFocusIndex(s_coordinator->focus().index());
    return state;
}

bool SectionShowsStorage(SettingsSection section)
{
    return section == SettingsSection::kSystemGroup || section == SettingsSection::kStorage;
}

// Live values for the rows, gathered into the PSRAM scratch (no large stack temporaries).
void GatherInputsLocked()
{
    SettingsInputs& in = *s_inputs;
    const SettingsSection section = s_coordinator->section();
    in.wifi = wifi_service::GetUiState();
    in.storage = storage_service::GetSnapshot();
    in.has_storage_stats = false;
    if (SectionShowsStorage(section) && !storage_service::IsWriteBusy() &&
        in.storage.mode != storage_service::Mode::kFormatting) {
        in.has_storage_stats = storage_service::GetStorageStats(&in.storage_stats);
    }
    in.gemini = gemini_service::GetSnapshot().settings;
    in.todoist = todoist_service::GetSettings();
    in.todoist_error = todoist_service::GetStatus().last_error;
    in.time = timezone_service::GetSnapshot();
    {
        const epaper_ui::StatusBarState bar = status_bar_runtime::BuildState();
        in.clock_text = bar.time_text;
        in.battery_percent = bar.battery.percent;
        in.battery_charging = bar.battery.charging;
    }
    if (section == SettingsSection::kPower && s_last_power_off_raw == INT_MIN) {
        s_last_power_off_raw = power_service::GetPmicPowerReason().off_raw;
    }
    in.last_power_off_raw = s_last_power_off_raw == INT_MIN ? -1 : s_last_power_off_raw;
    in.sounds_muted = feedback_service::IsMuted();
    in.recording = false;
    if (recording_service::IsInitialized()) {
        const recording_service::UiState recording = recording_service::GetUiState();
        in.recording = recording.recording || recording.saving;
    }
}

void ShowLocked(SettingsSection section, SettingsAction focus_action)
{
    s_coordinator->Show(section, focus_action);
    AdvanceInteractionGenerationLocked();
    ESP_LOGI(kTag, "Settings section: %s", SettingsPageCoordinator::SectionName(section));
}

}  // namespace

esp_err_t Init()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (ReadyLocked()) {
        return ESP_OK;
    }
    SettingsPageCoordinator* coordinator = NewInPsram<SettingsPageCoordinator>();
    SettingsInputs* inputs = NewInPsram<SettingsInputs>();
    epaper_ui::SettingsPageState* page_state = NewInPsram<epaper_ui::SettingsPageState>();
    if (coordinator == nullptr || inputs == nullptr || page_state == nullptr) {
        FreeInPsram(coordinator);
        FreeInPsram(inputs);
        FreeInPsram(page_state);
        ESP_LOGE(kTag, "Settings page state alloc failed");
        return ESP_ERR_NO_MEM;
    }
    s_coordinator = coordinator;
    s_inputs = inputs;
    s_page_state = page_state;
    return ESP_OK;
}

esp_err_t UpdateDisplayState()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!ReadyLocked()) {
        return ESP_ERR_INVALID_STATE;
    }
    GatherInputsLocked();
    s_coordinator->BuildState(*s_inputs, s_page_state);
    return display_service::SetSettingsPageState(*s_page_state);
}

esp_err_t UpdateDisplayStateAndRequestRefresh(display_service::RefreshMode refresh_mode)
{
    return UpdateDisplayStateAndRequestRefresh(display_service::RefreshRequest{
        .refresh_mode = refresh_mode,
    });
}

esp_err_t UpdateDisplayStateAndRequestRefresh(
    const display_service::RefreshRequest& refresh_request)
{
    return ui_refresh_runtime::Schedule(
        ui_refresh_runtime::SurfaceKey::kSettingsPage, &UpdateDisplayState, refresh_request);
}

page_actions::FocusMoveOutcome MoveFocus(int delta)
{
    page_actions::FocusMoveOutcome result = {};
    footer_runtime::FooterFocusItem old_footer = footer_runtime::FooterFocusItem::kNone;
    footer_runtime::FooterFocusItem new_footer = footer_runtime::FooterFocusItem::kNone;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!ReadyLocked()) {
            return result;
        }
        old_footer = FooterItemForFocusIndex(s_coordinator->focus().index());
        if (s_coordinator->info_open()) {
            result.handled = true;
            return result;
        }
        result = settings_page_interactions::HandleMoveFocus(*s_coordinator, delta);
        if (!result.handled) {
            return result;
        }
        new_footer = FooterItemForFocusIndex(s_coordinator->focus().index());
    }

    result.sync_footer_projection = old_footer != new_footer;
    return result;
}

settings_page_interactions::ActivateResult ActivateFocusedItem()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!ReadyLocked()) {
        return {};
    }
    settings_page_interactions::ActivateResult result =
        settings_page_interactions::HandlePrimaryActivate(*s_coordinator);
    if (result.intent == settings_page_interactions::ActivateIntent::kClearGeminiKey &&
        gemini_service::GetSnapshot().settings.has_stored_api_key) {
        // Two presses: the first arms the button, the second clears. With no stored key the
        // intent goes through and the page explains why there is nothing to clear.
        if (!s_coordinator->clear_key_armed()) {
            s_coordinator->set_clear_key_armed(true);
            result.intent = settings_page_interactions::ActivateIntent::kRefresh;
        } else {
            s_coordinator->set_clear_key_armed(false);
        }
    }
    return result;
}

footer_runtime::ProjectionState BuildFooterProjectionState()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!ReadyLocked()) {
        return {};
    }
    return BuildFooterProjectionStateLocked();
}

page_actions::FocusUpdateOutcome FocusFooterItem(footer_runtime::FooterFocusItem item)
{
    page_actions::FocusUpdateOutcome result = {};
    const page_navigation::NavigationItemRole role = FooterRoleForFooterItem(item);
    if (role == page_navigation::NavigationItemRole::kUnknown) {
        return result;
    }

    footer_runtime::FooterFocusItem old_footer = footer_runtime::FooterFocusItem::kNone;
    footer_runtime::FooterFocusItem new_footer = footer_runtime::FooterFocusItem::kNone;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!ReadyLocked()) {
            return result;
        }
        const int focus_index = s_coordinator->navigation_model().IndexOfRole(role);
        if (focus_index < 0) {
            return result;
        }
        old_footer = FooterItemForFocusIndex(s_coordinator->focus().index());
        if (!s_coordinator->SetFocusIndex(focus_index)) {
            return result;
        }
        new_footer = FooterItemForFocusIndex(s_coordinator->focus().index());
    }

    result.handled = true;
    result.apply_page_state = true;
    result.sync_footer_projection = old_footer != new_footer;
    return result;
}

void ResetFocus()
{
    footer_runtime::ProjectionState projection = {};
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!ReadyLocked()) {
            return;
        }
        const SettingsSection section =
            s_has_pending_section ? s_pending_section : SettingsSection::kRoot;
        const SettingsAction focus_action =
            s_has_pending_section ? s_pending_focus_action : SettingsAction::kNone;
        s_has_pending_section = false;
        s_pending_section = SettingsSection::kRoot;
        s_pending_focus_action = SettingsAction::kNone;
        ShowLocked(section, focus_action);
        projection = BuildFooterProjectionStateLocked();
    }
    footer_runtime::SetProjectionState(projection);
}

void RequestSection(SettingsSection section, SettingsAction focus_action)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_has_pending_section = true;
    s_pending_section = section;
    s_pending_focus_action = focus_action;
}

bool RequestParentSection()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!ReadyLocked()) {
        return false;
    }
    const SettingsSection section = s_coordinator->section();
    const SettingsSection parent = SettingsPageCoordinator::ParentOf(section);
    if (parent == section) {
        return false;
    }
    s_has_pending_section = true;
    s_pending_section = parent;
    s_pending_focus_action = SettingsPageCoordinator::ActionOpening(section);
    return true;
}

bool SetInfoOpen(bool open)
{
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!ReadyLocked() || s_coordinator->section() != SettingsSection::kRoot) {
            return false;
        }
        if (s_coordinator->info_open() == open) {
            return false;
        }
        s_coordinator->set_info_open(open);
        changed = true;
    }
    if (changed) {
        (void)UpdateDisplayStateAndRequestRefresh(display_service::RefreshMode::kPartial);
    }
    return changed;
}

bool ToggleInfoBox()
{
    bool open = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!ReadyLocked() || s_coordinator->section() != SettingsSection::kRoot) {
            return false;
        }
        open = !s_coordinator->info_open();
    }
    return SetInfoOpen(open);
}

bool CloseInfoBox()
{
    return SetInfoOpen(false);
}

SettingsSection CurrentSection()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!ReadyLocked()) {
        return SettingsSection::kRoot;
    }
    return s_coordinator->section();
}

}  // namespace settings_page_runtime
