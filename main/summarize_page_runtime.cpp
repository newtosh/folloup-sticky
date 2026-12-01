#include "summarize_page_runtime.h"

#include <atomic>
#include <climits>
#include <cstring>
#include <mutex>
#include <string>

#include "epaper_ui/summarize_page.h"
#include "esp_log.h"
#include "epaper_ui/toast.h"
#include "gemini_service.h"
#include "overlay_runtime.h"
#include "page_navigation/page_focus_projection.h"
#include "summarize_page_coordinator.h"
#include "ui_refresh_runtime.h"
#include "wifi_service.h"

namespace summarize_page_runtime {
namespace {

constexpr const char* kTag = "SummarizePageRuntime";

std::mutex s_mutex;
SummarizePageCoordinator s_coordinator = {};
summary_service::Snapshot s_summary_snapshot = {};
int32_t s_interaction_generation = 1;
// A summary asked for while Gemini was still (re)checking the key: it starts by itself once
// Gemini is ready, or the check's failure is shown. kNone when nothing waits.
std::atomic<summary_service::SummaryKind> s_pending_kind{summary_service::SummaryKind::kNone};

const char* SegmentName(summary_service::SummaryKind kind)
{
    return kind == summary_service::SummaryKind::kTodos ? "Todos" : "Notes";
}

void ShowStatusToast(const char* text, uint32_t duration_ms = 2500)
{
    epaper_ui::ToastState toast = {};
    toast.visible = true;
    toast.body_text = text;
    const esp_err_t err = overlay_runtime::ShowToastForDuration(toast, duration_ms);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Summary status toast failed: %s", esp_err_to_name(err));
    }
    ESP_LOGI(kTag, "Summary: %s", text);
}

// Why Wi-Fi / the key / Gemini keep a summary from running; nullptr when nothing does.
const char* BlockerText(const wifi_service::UiState& wifi, const gemini_service::Snapshot& gemini)
{
    if (!gemini.settings.configured) {
        return "No Gemini key: add one in Settings";
    }
    if (!wifi.wifi_enabled) {
        return "Wi-Fi is off: turn it on in Settings";
    }
    if (!wifi.connected) {
        return "Wi-Fi not connected";
    }
    if (!gemini.runtime.ready) {
        return GeminiProblemText(gemini, gemini_service::GetLastFailure());
    }
    return nullptr;
}

std::string HintLocked()
{
    const summary_service::RequestSnapshot& request = s_summary_snapshot.request;
    if (request.in_flight) {
        return std::string("Summarizing ") + SegmentName(request.kind) + "...";
    }
    if (s_pending_kind.load() != summary_service::SummaryKind::kNone) {
        return "Connecting to Gemini...";
    }
    const char* blocker = BlockerText(wifi_service::GetUiState(), gemini_service::GetSnapshot());
    if (blocker != nullptr) {
        return blocker;
    }
    const summary_service::SummaryKind selected = s_coordinator.selected_segment_index() == 0
                                                      ? summary_service::SummaryKind::kNotes
                                                      : summary_service::SummaryKind::kTodos;
    if (request.phase == summary_service::RequestPhase::kFailed && request.kind == selected) {
        return std::string("Last try: ") + SummaryFailureText(request);
    }
    return {};
}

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
        case footer_runtime::FooterFocusItem::kWifi:
            return page_navigation::NavigationItemRole::kFooterWifi;
        case footer_runtime::FooterFocusItem::kHome:
            return page_navigation::NavigationItemRole::kFooterHome;
        case footer_runtime::FooterFocusItem::kTime:
            return page_navigation::NavigationItemRole::kFooterTime;
        case footer_runtime::FooterFocusItem::kSticky:
            return page_navigation::NavigationItemRole::kFooterSticky;
        case footer_runtime::FooterFocusItem::kTodos:
            return page_navigation::NavigationItemRole::kFooterTodos;
        case footer_runtime::FooterFocusItem::kNone:
        case footer_runtime::FooterFocusItem::kFolder:
        case footer_runtime::FooterFocusItem::kMic:
        default:
            return page_navigation::NavigationItemRole::kUnknown;
    }
}

epaper_ui::SummarizePageState BuildStateLocked()
{
    const bool busy = s_summary_snapshot.request.in_flight ||
                      s_pending_kind.load() != summary_service::SummaryKind::kNone;
    return s_coordinator.BuildState(busy, HintLocked(), s_summary_snapshot);
}

footer_runtime::ProjectionState BuildFooterProjectionStateLocked()
{
    const page_navigation::PageFocusProjection projection = page_navigation::ProjectPageFocus(
        s_coordinator.navigation_model(),
        page_navigation::NavigationItemSection::kSummarizePageControls,
        s_coordinator.focus().index(), -1, -1);
    footer_runtime::ProjectionState state = {};
    state.focused_item = FooterItemForSelectedIndex(projection.footer_selected_index);
    return state;
}

bool FooterProjectionChangedForFocusIndexes(int old_focus_index, int new_focus_index)
{
    const page_navigation::PageFocusProjection old_projection = page_navigation::ProjectPageFocus(
        s_coordinator.navigation_model(),
        page_navigation::NavigationItemSection::kSummarizePageControls, old_focus_index, -1, -1);
    const page_navigation::PageFocusProjection new_projection = page_navigation::ProjectPageFocus(
        s_coordinator.navigation_model(),
        page_navigation::NavigationItemSection::kSummarizePageControls, new_focus_index, -1, -1);
    return FooterItemForSelectedIndex(old_projection.footer_selected_index) !=
           FooterItemForSelectedIndex(new_projection.footer_selected_index);
}

}  // namespace

esp_err_t UpdateDisplayState()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return display_service::SetSummarizePageState(BuildStateLocked());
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
    return ui_refresh_runtime::Schedule(ui_refresh_runtime::SurfaceKey::kSummarizePage,
                                        &UpdateDisplayState, refresh_request);
}

page_actions::FocusMoveOutcome MoveFocus(int delta)
{
    page_actions::FocusMoveOutcome result = {};
    int old_focus_index = -1;
    int new_focus_index = -1;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        old_focus_index = s_coordinator.focus().index();
        result = summarize_page_interactions::HandleMoveFocus(s_coordinator, delta);
        if (!result.handled) {
            return result;
        }
        new_focus_index = s_coordinator.focus().index();
    }
    result.sync_footer_projection =
        FooterProjectionChangedForFocusIndexes(old_focus_index, new_focus_index);
    return result;
}

summarize_page_interactions::ActivateResult ActivateFocusedItem()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return summarize_page_interactions::HandlePrimaryActivate(s_coordinator);
}

footer_runtime::ProjectionState BuildFooterProjectionState()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return BuildFooterProjectionStateLocked();
}

page_actions::FocusUpdateOutcome FocusFooterItem(footer_runtime::FooterFocusItem item)
{
    page_actions::FocusUpdateOutcome result = {};
    const page_navigation::NavigationItemRole role = FooterRoleForFooterItem(item);
    if (role == page_navigation::NavigationItemRole::kUnknown) {
        return result;
    }
    int old_focus_index = -1;
    int new_focus_index = -1;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        const int focus_index = s_coordinator.navigation_model().IndexOfRole(role);
        if (focus_index < 0) {
            return result;
        }
        old_focus_index = s_coordinator.focus().index();
        s_coordinator.ExitSegmentControl();
        s_coordinator.ExitScrollContainer();
        if (!s_coordinator.SetFocusIndex(focus_index)) {
            return result;
        }
        new_focus_index = s_coordinator.focus().index();
    }
    result.handled = true;
    result.apply_page_state = true;
    result.sync_footer_projection =
        FooterProjectionChangedForFocusIndexes(old_focus_index, new_focus_index);
    return result;
}

void ResetFocus()
{
    footer_runtime::ProjectionState projection = {};
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_coordinator.PrepareForShow();
        AdvanceInteractionGenerationLocked();
        projection = BuildFooterProjectionStateLocked();
    }
    footer_runtime::SetProjectionState(projection);
}

esp_err_t SyncFromService(bool request_refresh_if_active)
{
    const summary_service::Snapshot snapshot = summary_service::GetSnapshot();
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_summary_snapshot = snapshot;
    }
    const esp_err_t err =
        request_refresh_if_active
            ? UpdateDisplayStateAndRequestRefresh(display_service::RefreshMode::kPartial)
            : UpdateDisplayState();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Summarize sync failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t OnSummarySnapshot(const summary_service::Snapshot& snapshot, bool request_refresh)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_summary_snapshot = snapshot;
    }
    return request_refresh ? UpdateDisplayStateAndRequestRefresh(display_service::RefreshMode::kPartial)
                           : UpdateDisplayState();
}

void ToggleSegment()
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_coordinator.segment_control_active()) {
            s_coordinator.ExitSegmentControl();
        } else {
            s_coordinator.EnterSegmentControl();
        }
    }
    (void)UpdateDisplayStateAndRequestRefresh(display_service::RefreshMode::kPartial);
}

void EnterScroll()
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_coordinator.EnterScrollContainer();
    }
    (void)UpdateDisplayStateAndRequestRefresh(display_service::RefreshMode::kPartial);
}

namespace {

void StartSummaryNow(summary_service::SummaryKind kind)
{
    if (!summary_service::RequestSummary(kind)) {
        // RequestSummary reports queue_full through its event; the other refusals are silent.
        const summary_service::Snapshot snapshot = summary_service::GetSnapshot();
        if (!snapshot.request.in_flight && snapshot.request.error_code != "queue_full") {
            ShowStatusToast("Couldn't start the summary");
        }
    }
}

// Every path ends in visible feedback: a toast now, the "Summarizing..." state, or (for a
// summary waiting on the Gemini key check) a toast when that check ends.
void RequestSummaryWithFeedback(summary_service::SummaryKind kind)
{
    if (summary_service::Init() != ESP_OK) {
        // The worker task's stack couldn't be allocated (internal RAM).
        ShowStatusToast("Summary can't start: low memory");
        return;
    }
    const summary_service::Snapshot summary = summary_service::GetSnapshot();
    if (summary.request.in_flight) {
        ShowStatusToast("A summary is already running");
        return;
    }
    if (s_pending_kind.load() != summary_service::SummaryKind::kNone) {
        ShowStatusToast("Still connecting to Gemini...");
        return;
    }

    const wifi_service::UiState wifi = wifi_service::GetUiState();
    const gemini_service::Snapshot gemini = gemini_service::GetSnapshot();
    if (!gemini.settings.configured || !wifi.wifi_enabled || !wifi.connected) {
        ShowStatusToast(BlockerText(wifi, gemini));
        (void)UpdateDisplayStateAndRequestRefresh(display_service::RefreshMode::kPartial);
        return;
    }
    if (!gemini.runtime.ready) {
        // The key check failed earlier (often a DNS/TLS blip) and is only retried on a network
        // change: retry it now and run this summary when it passes.
        if (gemini.runtime.request_in_flight || gemini_service::RetryAuthenticationIfIdle()) {
            s_pending_kind.store(kind);
            ShowStatusToast("Authenticating....");
        } else {
            ShowStatusToast(GeminiProblemText(gemini, gemini_service::GetLastFailure()));
        }
        (void)UpdateDisplayStateAndRequestRefresh(display_service::RefreshMode::kPartial);
        return;
    }
    StartSummaryNow(kind);
}

}  // namespace

void RequestNotesSummary()
{
    RequestSummaryWithFeedback(summary_service::SummaryKind::kNotes);
}

void RequestTodosSummary()
{
    RequestSummaryWithFeedback(summary_service::SummaryKind::kTodos);
}

void OnGeminiStateChanged(const gemini_service::Snapshot& gemini)
{
    const summary_service::SummaryKind pending = s_pending_kind.load();
    if (pending == summary_service::SummaryKind::kNone || gemini.runtime.request_in_flight) {
        return;
    }
    if (gemini.runtime.ready) {
        if (s_pending_kind.exchange(summary_service::SummaryKind::kNone) == pending) {
            StartSummaryNow(pending);
        }
    } else if (gemini.runtime.auth_checked || !gemini.runtime.last_error_code.empty()) {
        if (s_pending_kind.exchange(summary_service::SummaryKind::kNone) == pending) {
            ShowStatusToast(GeminiProblemText(gemini, gemini_service::GetLastFailure()));
        }
    } else {
        return;
    }
    (void)UpdateDisplayStateAndRequestRefresh(display_service::RefreshMode::kPartial);
}

const char* GeminiProblemText(const gemini_service::Snapshot& gemini,
                              const gemini_service::LastFailure& failure)
{
    const std::string& code = gemini.runtime.last_error_code;
    if (code == "task_start_failed" || code == "task_alloc_failed") {
        return "Low memory: Gemini check didn't start";
    }
    if (code == "not_configured") {
        return "No Gemini key: add one in Settings";
    }
    const int http = gemini.runtime.last_http_status;
    if (code == "model_unavailable" && !gemini.runtime.last_status_message.empty()) {
        return gemini.runtime.last_status_message.c_str();
    }
    if (code == "invalid_api_key" ||
        (gemini.runtime.auth_checked && (http == 400 || http == 401 || http == 403))) {
        return "Gemini rejected the key";
    }
    if (gemini_service::IsDnsFailure(failure)) {
        return "Can't reach Gemini: DNS failed";
    }
    if (gemini_service::IsTlsMemoryFailure(failure)) {
        return "Low memory: Gemini TLS failed";
    }
    if (std::strcmp(failure.code, "transport_error") == 0) {
        return "Can't reach Gemini (network)";
    }
    if (gemini.runtime.request_in_flight) {
        return "Checking the Gemini key...";
    }
    return "Gemini not connected";
}

std::string SummaryFailureText(const summary_service::RequestSnapshot& request)
{
    const std::string& code = request.error_code;
    if (code == "no_summary_source") {
        return "Hold ACTION to record first";
    }
    if (code == "model_unavailable") {
        return request.error_message.empty() ? std::string("Gemini model unavailable")
                                              : request.error_message;
    }
    if (code == "gemini_not_ready") {
        return "Gemini not connected";
    }
    if (code == "gemini_not_configured") {
        return "No Gemini key set";
    }
    if (code == "storage_read_failed") {
        return "Couldn't read the SD card";
    }
    if (code == "summary_save_failed") {
        return "Couldn't save the summary to SD";
    }
    if (code == "queue_full") {
        return "A summary is already running";
    }
    if (code == "transport_error") {
        const gemini_service::LastFailure failure = gemini_service::GetLastFailure();
        if (gemini_service::IsTlsMemoryFailure(failure)) {
            return "Low memory: Gemini TLS failed";
        }
        return gemini_service::IsDnsFailure(failure) ? "Can't reach Gemini: DNS failed"
                                                     : "Can't reach Gemini (network)";
    }
    if (code == "RESOURCE_EXHAUSTED") {
        return "Gemini quota used up, try later";
    }
    if (code == "PERMISSION_DENIED" || code == "UNAUTHENTICATED" || code == "invalid_api_key") {
        return "Gemini rejected the key";
    }
    if (!code.empty()) {
        return "Gemini error: " + code.substr(0, 20);
    }
    return std::string("Unable to summarize ") + SegmentName(request.kind);
}

bool ExitActiveControl()
{
    bool exited = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        exited = s_coordinator.ExitScrollContainer() || s_coordinator.ExitSegmentControl();
    }
    if (exited) {
        (void)UpdateDisplayStateAndRequestRefresh(display_service::RefreshMode::kPartial);
    }
    return exited;
}

}  // namespace summarize_page_runtime
