#include "app_shell.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "action_wheel_runtime.h"
#include "button_input_runtime.h"
#include "cJSON.h"
#include "epaper_ui/power_screen.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "playback_service.h"
#include "button_service.h"
#include "device_sleep_service.h"
#include "device_sleep_runtime.h"
#include "display_service.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "feedback_service.h"
#include "footer_runtime.h"
#include "followup_task_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "gemini_service.h"
#include "todoist_service.h"
#include "log_capture.h"
#include "imu_service.h"
#include "input_focus_runtime.h"
#include "input_runtime_setup.h"
#include "lock_screen_runtime.h"
#include "overlay_runtime.h"
#include "page_input_runtime.h"
#include "portal_net.h"
#include "power_key_runtime.h"
#include "power_service.h"
#include "project_assets.h"
#include "recording_session_service.h"
#include "recording_service.h"
#include "sdkconfig.h"
#include "settings_page_runtime.h"
#include "details_page_runtime.h"
#include "follow_up_page_runtime.h"
#include "notes_page_runtime.h"
#include "nvs.h"
#include "onboarding_page_runtime.h"
#include "status_bar_runtime.h"
#include "todos_page_runtime.h"
#include "storage_service.h"
#include "summarize_page_runtime.h"
#include "summary_service.h"
#include "timezone_service.h"
#include "transcription_service.h"
#include "ui_refresh_runtime.h"
#include "waveshare_board.h"
#include "wifi_service.h"
#include "dashboard_page_runtime.h"
#include "recording_archive_service.h"
#include "timeline_format.h"
#include "time_page_runtime.h"
#include "wifi_page_runtime.h"

namespace app_shell {
namespace {

constexpr const char* kTag = "AppShell";
constexpr bool kEnablePowerButtonShutdown = true;
constexpr uint32_t kAutoSleepDisplaySleepTimeoutSeconds =
    CONFIG_FOLLOWUP_AUTO_SLEEP_DISPLAY_SLEEP_TIMEOUT_SECONDS;
constexpr uint32_t kAutoSleepLightSleepTimeoutSeconds =
    CONFIG_FOLLOWUP_AUTO_SLEEP_LIGHT_SLEEP_TIMEOUT_SECONDS;
// The power task (shutdown + dialog idle timeout) runs on a PSRAM stack: it draws the power
// screen synchronously and does no flash writes, and internal RAM is tight (Issue #3).
constexpr uint32_t kShutdownTaskStackBytes = 8192;
constexpr TickType_t kPowerButtonReleaseSettleDelay = pdMS_TO_TICKS(500);
// Dialogs nobody answers are cancelled after this long, so they can't hold off sleep.
constexpr uint32_t kOverlayIdleTimeoutMs = 30 * 1000;
constexpr TickType_t kPowerTaskPollPeriod = pdMS_TO_TICKS(1000);
constexpr TickType_t kUnplugPollPeriod = pdMS_TO_TICKS(250);

TaskHandle_t s_shutdown_task = nullptr;
// True from the moment shutdown teardown starts. While the board waits for USB to be
// unplugged, any button or power-key press cancels by restarting (the services are gone).
std::atomic<bool> s_shutdown_teardown_started{false};
std::atomic<bool> s_startup_complete = false;
std::atomic<bool> s_gemini_ready = false;
// Internal heap free at "startup complete", for /api/status: comparing it with the live int_free
// over uptime shows whether internal RAM drifts down (a leak) or only dips during requests.
std::atomic<uint32_t> s_boot_internal_free{0};

std::mutex s_recording_session_feedback_mutex;
recording_session_service::Phase s_last_recording_session_feedback_phase =
    recording_session_service::Phase::kIdle;
std::string s_last_recording_session_feedback_status = {};

std::mutex s_summary_feedback_mutex;
bool s_summary_feedback_seen = false;
uint32_t s_last_summary_feedback_generation = 0;

void PlayFeedback(feedback_service::FeedbackEvent event)
{
    (void)feedback_service::Play(event);
}

app_interaction::InputResult MakeFeedbackResult(app_interaction::FeedbackCue cue)
{
    app_interaction::InputResult result = {};
    result.play_feedback = true;
    result.feedback_cue = cue;
    return result;
}

void PlayInteractionFeedback(const app_interaction::InputResult& result)
{
    if (!result.play_feedback) {
        return;
    }

    switch (result.feedback_cue) {
        case app_interaction::FeedbackCue::kClick:
            PlayFeedback(feedback_service::FeedbackEvent::kButtonClick);
            break;
        case app_interaction::FeedbackCue::kTouchContact:
            PlayFeedback(feedback_service::FeedbackEvent::kTouchContact);
            break;
        case app_interaction::FeedbackCue::kModalOpen:
            PlayFeedback(feedback_service::FeedbackEvent::kModalOpen);
            break;
        case app_interaction::FeedbackCue::kError:
            PlayFeedback(feedback_service::FeedbackEvent::kError);
            break;
        case app_interaction::FeedbackCue::kRecordingStart:
            PlayFeedback(feedback_service::FeedbackEvent::kRecordingStart);
            break;
        case app_interaction::FeedbackCue::kNone:
        default:
            break;
    }
}

bool InputsEnabled(void*)
{
    return s_startup_complete.load(std::memory_order_relaxed);
}

void FlushOverlayFeedback()
{
    app_interaction::FeedbackCue cue = app_interaction::FeedbackCue::kNone;
    while (overlay_runtime::TakePendingFeedback(&cue)) {
        PlayInteractionFeedback(MakeFeedbackResult(cue));
    }
}

void SyncStatusBarState(const char* source)
{
    const esp_err_t status_bar_err = status_bar_runtime::UpdateDisplayState();
    if (status_bar_err != ESP_OK && status_bar_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Status bar update before display refresh from %s failed: %s",
                 source, esp_err_to_name(status_bar_err));
    }
}

// A page may only request its own partial refresh once boot has painted the initial
// full screen. Before s_startup_complete, ShowHomeScreen(kFull) at the end of Run()
// repaints everything, so any earlier partial is redundant work — and ghosts on a
// freshly-powered panel that has no full-flush baseline yet. Folding the startup gate
// into the "is this screen active" check keeps every event handler from firing a
// boot-time partial.
bool ScreenActiveForRefresh(display_service::ScreenId screen)
{
    return s_startup_complete.load(std::memory_order_relaxed) &&
           display_service::GetCurrentScreen() == screen;
}

footer_runtime::LayoutState FooterLayoutForScreen(display_service::ScreenId screen)
{
    footer_runtime::LayoutState layout = {};
    layout.visible = true;
    // Footer order left -> right: Home, Todos, Sticky, Settings, Mute (global_footer.cpp).
    // Time and Wi-Fi moved into Settings (Time & sleep, Wi-Fi); Notes stays on the Home menu.
    // Home button is always visible, including on the home screen itself (tapping it
    // there does a full-screen refresh via HandleFooterActivate -> ShowHomeScreen(kFull)).
    layout.show_home = true;
    layout.show_todos = true;
    // Sticky opens the follow-up sticky-note overlay from any page.
    layout.show_sticky = true;
    layout.show_settings = true;
    layout.show_wifi = false;
    layout.show_time = false;
    // Mute toggle sits right of Settings on the dashboard only (the other pages' navigation
    // models have no Mute slot).
    layout.show_mute = screen == display_service::ScreenId::kHome;
    layout.show_mic = true;
    return layout;
}

esp_err_t SyncSettingsPageState(bool request_refresh_if_active)
{
    const bool active = ScreenActiveForRefresh(display_service::ScreenId::kSettings);
    const esp_err_t err =
        request_refresh_if_active && active
            ? settings_page_runtime::UpdateDisplayStateAndRequestRefresh(
                  display_service::RefreshMode::kPartial)
            : settings_page_runtime::UpdateDisplayState();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Settings page state sync failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t SyncWifiPageState(bool request_refresh_if_active)
{
    const bool active = ScreenActiveForRefresh(display_service::ScreenId::kWifi);
    const esp_err_t err = wifi_page_runtime::SyncFromService(request_refresh_if_active && active);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "WiFi page state sync failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t ShowHomeScreen(display_service::RefreshMode refresh_mode)
{
    SyncStatusBarState("show_home_screen");
    page_input_runtime::ResetFocusForScreen(display_service::ScreenId::kHome);
    footer_runtime::SetLayoutState(FooterLayoutForScreen(display_service::ScreenId::kHome));
    footer_runtime::SetProjectionState(
        page_input_runtime::BuildFooterProjectionForScreen(display_service::ScreenId::kHome));
    const esp_err_t footer_err = footer_runtime::UpdateDisplayState();
    if (footer_err != ESP_OK && footer_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Footer sync before home screen failed: %s", esp_err_to_name(footer_err));
    }
    const esp_err_t dashboard_err = dashboard_page_runtime::SyncFromService(false);
    if (dashboard_err != ESP_OK && dashboard_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Dashboard sync before home screen failed: %s",
                 esp_err_to_name(dashboard_err));
    }
    // Reconcile the archive counts against the SD card once, off the boot path: the dashboard
    // rendered from the NVS-cached snapshot above; this background scan repaints only if the
    // counts actually changed (e.g. first boot, or the card was edited externally).
    static std::atomic<bool> s_archive_reconcile_started{false};
    if (!s_archive_reconcile_started.exchange(true)) {
        recording_archive_service::RefreshAsync();
    }
    return display_service::SetCurrentScreen(display_service::ScreenId::kHome, refresh_mode,
                                             "show_home_screen");
}

esp_err_t ShowSettingsScreen(display_service::RefreshMode refresh_mode)
{
    SyncStatusBarState("show_settings_screen");
    page_input_runtime::ResetFocusForScreen(display_service::ScreenId::kSettings);
    footer_runtime::SetLayoutState(FooterLayoutForScreen(display_service::ScreenId::kSettings));
    footer_runtime::SetProjectionState(
        page_input_runtime::BuildFooterProjectionForScreen(display_service::ScreenId::kSettings));
    const esp_err_t footer_err = footer_runtime::UpdateDisplayState();
    if (footer_err != ESP_OK && footer_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Footer sync before settings screen failed: %s",
                 esp_err_to_name(footer_err));
    }
    const esp_err_t settings_err = settings_page_runtime::UpdateDisplayState();
    if (settings_err != ESP_OK && settings_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Settings page sync before show failed: %s",
                 esp_err_to_name(settings_err));
    }
    return display_service::SetCurrentScreen(display_service::ScreenId::kSettings, refresh_mode,
                                             "show_settings_screen");
}

void HandleSummaryEvent(const summary_service::Event& event, void* context);

esp_err_t ShowSummarizeScreen(display_service::RefreshMode refresh_mode)
{
    SyncStatusBarState("show_summarize_screen");
    page_input_runtime::ResetFocusForScreen(display_service::ScreenId::kSummarize);
    footer_runtime::SetLayoutState(FooterLayoutForScreen(display_service::ScreenId::kSummarize));
    footer_runtime::SetProjectionState(
        page_input_runtime::BuildFooterProjectionForScreen(display_service::ScreenId::kSummarize));
    const esp_err_t footer_err = footer_runtime::UpdateDisplayState();
    if (footer_err != ESP_OK && footer_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Footer sync before summarize screen failed: %s",
                 esp_err_to_name(footer_err));
    }
    // Lazily start the summary service (seeds its cache from SD) and subscribe for updates.
    (void)summary_service::Init();
    summary_service::SetEventHandler(HandleSummaryEvent, nullptr);
    const esp_err_t sync_err = summarize_page_runtime::SyncFromService(false);
    if (sync_err != ESP_OK && sync_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Summarize page sync before show failed: %s", esp_err_to_name(sync_err));
    }
    return display_service::SetCurrentScreen(display_service::ScreenId::kSummarize, refresh_mode,
                                             "show_summarize_screen");
}

esp_err_t ShowNotesScreen(display_service::RefreshMode refresh_mode)
{
    SyncStatusBarState("show_notes_screen");
    page_input_runtime::ResetFocusForScreen(display_service::ScreenId::kNotes);
    footer_runtime::SetLayoutState(FooterLayoutForScreen(display_service::ScreenId::kNotes));
    footer_runtime::SetProjectionState(
        page_input_runtime::BuildFooterProjectionForScreen(display_service::ScreenId::kNotes));
    const esp_err_t footer_err = footer_runtime::UpdateDisplayState();
    if (footer_err != ESP_OK && footer_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Footer sync before notes screen failed: %s", esp_err_to_name(footer_err));
    }
    // Build the timeline from the archive (SD read) before showing.
    const esp_err_t sync_err = notes_page_runtime::SyncFromArchive(false);
    if (sync_err != ESP_OK && sync_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Notes page sync before show failed: %s", esp_err_to_name(sync_err));
    }
    return display_service::SetCurrentScreen(display_service::ScreenId::kNotes, refresh_mode,
                                             "show_notes_screen");
}

esp_err_t ShowTodosScreen(display_service::RefreshMode refresh_mode)
{
    SyncStatusBarState("show_todos_screen");
    page_input_runtime::ResetFocusForScreen(display_service::ScreenId::kTodos);
    footer_runtime::SetLayoutState(FooterLayoutForScreen(display_service::ScreenId::kTodos));
    footer_runtime::SetProjectionState(
        page_input_runtime::BuildFooterProjectionForScreen(display_service::ScreenId::kTodos));
    const esp_err_t footer_err = footer_runtime::UpdateDisplayState();
    if (footer_err != ESP_OK && footer_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Footer sync before todos screen failed: %s", esp_err_to_name(footer_err));
    }
    // Build the timeline from the archive (SD read) before showing.
    todoist_service::RequestRefreshIfStale();
    const esp_err_t sync_err = todos_page_runtime::SyncFromArchive(false);
    if (sync_err != ESP_OK && sync_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Todos page sync before show failed: %s", esp_err_to_name(sync_err));
    }
    return display_service::SetCurrentScreen(display_service::ScreenId::kTodos, refresh_mode,
                                             "show_todos_screen");
}

esp_err_t ShowFollowUpScreen(display_service::RefreshMode refresh_mode)
{
    SyncStatusBarState("show_follow_up_screen");
    page_input_runtime::ResetFocusForScreen(display_service::ScreenId::kFollowUp);
    footer_runtime::SetLayoutState(FooterLayoutForScreen(display_service::ScreenId::kFollowUp));
    footer_runtime::SetProjectionState(
        page_input_runtime::BuildFooterProjectionForScreen(display_service::ScreenId::kFollowUp));
    const esp_err_t footer_err = footer_runtime::UpdateDisplayState();
    if (footer_err != ESP_OK && footer_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Footer sync before follow-up screen failed: %s",
                 esp_err_to_name(footer_err));
    }
    // Build the timeline from the archive (SD read) before showing.
    const esp_err_t sync_err = follow_up_page_runtime::SyncFromArchive(false);
    if (sync_err != ESP_OK && sync_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Follow-up page sync before show failed: %s", esp_err_to_name(sync_err));
    }
    return display_service::SetCurrentScreen(display_service::ScreenId::kFollowUp, refresh_mode,
                                             "show_follow_up_screen");
}

// Persisted first-run flag. Device/firmware state (not tied to the SD card), so it survives an SD
// format; a future Settings action can clear it to replay onboarding.
constexpr const char* kOnboardingNvsNamespace = "app_state";
constexpr const char* kOnboardingNvsKey = "onboarded";

// True while onboarding was opened via Settings > About & help > "Show tutorial" (as opposed to first boot). In
// that mode dismissal returns to Settings and does NOT touch the "onboarded" flag.
bool s_onboarding_from_settings = false;

bool OnboardingViewed()
{
    nvs_handle_t handle = 0;
    if (nvs_open(kOnboardingNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    uint8_t viewed = 0;
    const esp_err_t err = nvs_get_u8(handle, kOnboardingNvsKey, &viewed);
    nvs_close(handle);
    return err == ESP_OK && viewed != 0;
}

void MarkOnboardingViewed()
{
    nvs_handle_t handle = 0;
    if (nvs_open(kOnboardingNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        ESP_LOGW(kTag, "Onboarding flag: nvs_open failed");
        return;
    }
    if (nvs_set_u8(handle, kOnboardingNvsKey, 1) == ESP_OK) {
        (void)nvs_commit(handle);
    }
    nvs_close(handle);
}

esp_err_t ShowOnboardingScreen(display_service::RefreshMode refresh_mode)
{
    SyncStatusBarState("show_onboarding_screen");
    // The carousel's own control row replaces the footer. Hide the footer's layout so its touch
    // layer stops intercepting taps in the bottom band (where the carousel controls live).
    footer_runtime::LayoutState hidden_footer = {};
    hidden_footer.visible = false;
    hidden_footer.show_mic = false;
    footer_runtime::SetLayoutState(hidden_footer);
    page_input_runtime::ResetFocusForScreen(display_service::ScreenId::kOnboarding);
    const esp_err_t page_err = onboarding_page_runtime::UpdateDisplayState();
    if (page_err != ESP_OK && page_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Onboarding page state build failed: %s", esp_err_to_name(page_err));
    }
    return display_service::SetCurrentScreen(display_service::ScreenId::kOnboarding, refresh_mode,
                                             "show_onboarding_screen");
}

// Open onboarding from Settings > About & help > "Show tutorial", deferred out of input dispatch. Does not touch
// the "onboarded" flag; dismissal returns to Settings (see HandleOnboardingDismissIfRequested).
void ShowOnboardingFromSettingsIfRequested()
{
    if (!onboarding_page_runtime::ConsumePendingManualLaunch()) {
        return;
    }
    s_onboarding_from_settings = true;
    const esp_err_t err = ShowOnboardingScreen(display_service::RefreshMode::kFull);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Manual onboarding launch failed: %s", esp_err_to_name(err));
    }
}

// Finish onboarding, deferred out of input dispatch. First-run onboarding persists the flag and
// goes to the dashboard; a manual launch from Settings just returns to Settings, flag untouched.
void HandleOnboardingDismissIfRequested()
{
    if (!onboarding_page_runtime::ConsumePendingDismiss()) {
        return;
    }
    if (s_onboarding_from_settings) {
        s_onboarding_from_settings = false;
        settings_page_runtime::RequestSection(SettingsSection::kAbout, SettingsAction::kShowTutorial);
        const esp_err_t err = ShowSettingsScreen(display_service::RefreshMode::kFull);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(kTag, "Onboarding dismiss -> settings failed: %s", esp_err_to_name(err));
        }
        return;
    }
    MarkOnboardingViewed();
    const esp_err_t err = ShowHomeScreen(display_service::RefreshMode::kFull);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Onboarding dismiss -> home failed: %s", esp_err_to_name(err));
    }
}

esp_err_t ShowDetailsScreen(const std::string& recording_id, DetailsPageSource source,
                            display_service::RefreshMode refresh_mode)
{
    SyncStatusBarState("show_details_screen");
    details_page_runtime::QueueShow(recording_id, source);
    page_input_runtime::ResetFocusForScreen(display_service::ScreenId::kDetails);
    footer_runtime::SetLayoutState(FooterLayoutForScreen(display_service::ScreenId::kDetails));
    footer_runtime::SetProjectionState(
        page_input_runtime::BuildFooterProjectionForScreen(display_service::ScreenId::kDetails));
    const esp_err_t footer_err = footer_runtime::UpdateDisplayState();
    if (footer_err != ESP_OK && footer_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Footer sync before details screen failed: %s", esp_err_to_name(footer_err));
    }
    // Load the recording from the archive (SD read) before showing.
    const esp_err_t sync_err = details_page_runtime::SyncFromArchive(false);
    if (sync_err != ESP_OK && sync_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Details page sync before show failed: %s", esp_err_to_name(sync_err));
    }
    return display_service::SetCurrentScreen(display_service::ScreenId::kDetails, refresh_mode,
                                             "show_details_screen");
}

// Open the Details page for a recording requested via the Notes item-actions modal.
void ShowDetailsScreenIfRequested()
{
    std::string recording_id = notes_page_runtime::ConsumePendingViewDetails();
    DetailsPageSource source = DetailsPageSource::kNotes;
    if (recording_id.empty()) {
        recording_id = todos_page_runtime::ConsumePendingViewDetails();
        source = DetailsPageSource::kTodos;
    }
    if (recording_id.empty()) {
        recording_id = follow_up_page_runtime::ConsumePendingViewDetails();
        source = DetailsPageSource::kFollowUp;
    }
    if (recording_id.empty()) {
        return;
    }
    const esp_err_t err =
        ShowDetailsScreen(recording_id, source, display_service::RefreshMode::kFull);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Show details screen failed: %s", esp_err_to_name(err));
    }
}

// Return from the Details page to whichever page opened it.
esp_err_t ShowDetailsSourceScreen();

void HandleDetailsBackIfRequested()
{
    if (!details_page_runtime::ConsumePendingBack()) {
        return;
    }
    const esp_err_t err = ShowDetailsSourceScreen();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Details back navigation failed: %s", esp_err_to_name(err));
    }
}

// The list page Details was opened from (Home if unknown).
esp_err_t ShowDetailsSourceScreen()
{
    esp_err_t err = ESP_OK;
    switch (details_page_runtime::SourcePage()) {
        case DetailsPageSource::kNotes:
            err = ShowNotesScreen(display_service::RefreshMode::kFull);
            break;
        case DetailsPageSource::kTodos:
            err = ShowTodosScreen(display_service::RefreshMode::kFull);
            break;
        case DetailsPageSource::kFollowUp:
            err = ShowFollowUpScreen(display_service::RefreshMode::kFull);
            break;
        default:
            err = ShowHomeScreen(display_service::RefreshMode::kFull);
            break;
    }
    return err;
}

esp_err_t ShowWifiScreen(display_service::RefreshMode refresh_mode)
{
    SyncStatusBarState("show_wifi_screen");
    page_input_runtime::ResetFocusForScreen(display_service::ScreenId::kWifi);
    footer_runtime::SetLayoutState(FooterLayoutForScreen(display_service::ScreenId::kWifi));
    footer_runtime::SetProjectionState(
        page_input_runtime::BuildFooterProjectionForScreen(display_service::ScreenId::kWifi));
    const esp_err_t footer_err = footer_runtime::UpdateDisplayState();
    if (footer_err != ESP_OK && footer_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Footer sync before WiFi screen failed: %s",
                 esp_err_to_name(footer_err));
    }
    const esp_err_t wifi_err = wifi_page_runtime::SyncFromService(false);
    if (wifi_err != ESP_OK && wifi_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "WiFi page sync before show failed: %s", esp_err_to_name(wifi_err));
    }
    // Kick off a scan on entry so the list fills with all nearby networks (not just
    // the connected one, which is all the empty snapshot yields). The scan is async;
    // when it completes wifi_service fires an event -> HandleWifiEvent -> the page
    // re-syncs with the results. Safe to call unconditionally: StartNetworkScan is a
    // no-op when WiFi is disabled or a scan is already running.
    (void)wifi_service::StartNetworkScan();
    return display_service::SetCurrentScreen(display_service::ScreenId::kWifi, refresh_mode,
                                             "show_wifi_screen");
}

esp_err_t ShowTimeScreen(display_service::RefreshMode refresh_mode)
{
    SyncStatusBarState("show_time_screen");
    page_input_runtime::ResetFocusForScreen(display_service::ScreenId::kTime);
    footer_runtime::SetLayoutState(FooterLayoutForScreen(display_service::ScreenId::kTime));
    footer_runtime::SetProjectionState(
        page_input_runtime::BuildFooterProjectionForScreen(display_service::ScreenId::kTime));
    const esp_err_t footer_err = footer_runtime::UpdateDisplayState();
    if (footer_err != ESP_OK && footer_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Footer sync before time screen failed: %s",
                 esp_err_to_name(footer_err));
    }
    const esp_err_t time_err = time_page_runtime::SyncFromService(false);
    if (time_err != ESP_OK && time_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Time page sync before show failed: %s", esp_err_to_name(time_err));
    }
    return display_service::SetCurrentScreen(display_service::ScreenId::kTime, refresh_mode,
                                             "show_time_screen");
}

// Gather every follow-up recording (newest first) as sticky-note items, reusing the same content
// shape as the Follow-up timeline rows.
std::vector<overlay_runtime::StickyNoteItem> BuildFollowUpStickyItems()
{
    esp_err_t status = ESP_OK;
    const std::vector<recording_archive_service::RecordingEntry> entries =
        recording_archive_service::ListRecordings(&status);

    std::vector<const recording_archive_service::RecordingEntry*> follow_ups;
    for (const recording_archive_service::RecordingEntry& entry : entries) {
        if (entry.metadata.follow_up) {
            follow_ups.push_back(&entry);
        }
    }
    const auto entry_time = [](const recording_archive_service::RecordingEntry* entry) {
        return entry->metadata.created_unix_seconds > 0 ? entry->metadata.created_unix_seconds
                                                        : entry->modified_unix_seconds;
    };
    std::sort(follow_ups.begin(), follow_ups.end(),
              [&](const recording_archive_service::RecordingEntry* a,
                  const recording_archive_service::RecordingEntry* b) {
                  return entry_time(a) > entry_time(b);
              });

    std::vector<overlay_runtime::StickyNoteItem> items;
    items.reserve(follow_ups.size());
    for (const recording_archive_service::RecordingEntry* entry_ptr : follow_ups) {
        const recording_archive_service::RecordingEntry& entry = *entry_ptr;
        const std::string transcript = timeline_format::TrimTranscript(entry.transcript_text);
        const bool has_transcription = entry.metadata.has_transcript && !transcript.empty();

        overlay_runtime::StickyNoteItem item = {};
        // Recorded date on top (plain text); the tag sits in the header row, after the pin icon.
        item.date_text = timeline_format::FormatDateLabel(entry.metadata.created_local_date);
        item.header.icon_asset = project_assets::GetIcon(
            has_transcription ? EmbeddedIconId::kTranscribe : EmbeddedIconId::kAudio);
        item.header.tag_icon_asset = project_assets::GetIcon(EmbeddedIconId::kPin);
        item.header.tag_text = timeline_format::TagText(entry.metadata.tag);
        item.header.time_text = timeline_format::FormatTimeLabel(
            entry.metadata.time_valid, entry.metadata.created_unix_seconds);
        item.header.minute_seconds_text =
            timeline_format::FormatDurationLabel(entry.metadata.duration_ms);
        item.body_text = has_transcription ? transcript : "Audio only follow-up item.";
        items.push_back(std::move(item));
    }
    return items;
}

// Footer "Sticky" action: show the follow-up notes in the sticky overlay, or a nudge toast when
// there are none yet.
void ShowFollowUpStickyNotes()
{
    const std::vector<overlay_runtime::StickyNoteItem> items = BuildFollowUpStickyItems();
    if (items.empty()) {
        epaper_ui::ToastState toast = {};
        toast.visible = true;
        toast.body_text = "Follow up on a thought to view";
        toast.leading_icon = project_assets::GetIcon(EmbeddedIconId::kPin);
        (void)overlay_runtime::ShowToastForDuration(toast, 2000);
        return;
    }
    const esp_err_t err = overlay_runtime::ShowStickyNotes(items);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Show sticky notes failed: %s", esp_err_to_name(err));
    }
}

app_interaction::InputResult HandleFooterActivate(footer_runtime::FooterFocusItem item, void*)
{
    app_interaction::InputResult result = {};
    result.consumed = true;

    ESP_LOGI(kTag, "Footer activate: item=%d", static_cast<int>(item));

    esp_err_t err = ESP_OK;
    switch (item) {
        case footer_runtime::FooterFocusItem::kHome:
            result.play_feedback = true;
            result.feedback_cue = app_interaction::FeedbackCue::kClick;
            err = ShowHomeScreen(display_service::RefreshMode::kFull);
            break;
        case footer_runtime::FooterFocusItem::kSettings:
            result.play_feedback = true;
            result.feedback_cue = app_interaction::FeedbackCue::kClick;
            err = ShowSettingsScreen(display_service::RefreshMode::kFull);
            break;
        case footer_runtime::FooterFocusItem::kWifi:
            result.play_feedback = true;
            result.feedback_cue = app_interaction::FeedbackCue::kClick;
            err = ShowWifiScreen(display_service::RefreshMode::kFull);
            break;
        case footer_runtime::FooterFocusItem::kTime:
            result.play_feedback = true;
            result.feedback_cue = app_interaction::FeedbackCue::kClick;
            err = ShowTimeScreen(display_service::RefreshMode::kFull);
            break;
        case footer_runtime::FooterFocusItem::kTodos:
            result.play_feedback = true;
            result.feedback_cue = app_interaction::FeedbackCue::kClick;
            err = ShowTodosScreen(display_service::RefreshMode::kFull);
            break;
        case footer_runtime::FooterFocusItem::kSticky:
            // Opens the follow-up sticky overlay (or a nudge toast). The overlay owns its own
            // refresh + feedback, and there is no underlying screen change, so return directly.
            ShowFollowUpStickyNotes();
            return result;
        case footer_runtime::FooterFocusItem::kMute: {
            // Toggle system sounds, persist to NVS, and repaint just the footer glyph with a
            // partial refresh. The click cue is played by the caller after this returns, so it
            // is silent when muting and audible when unmuting.
            const bool muted = !feedback_service::IsMuted();
            (void)feedback_service::SetMuted(muted);
            result.play_feedback = true;
            result.feedback_cue = app_interaction::FeedbackCue::kClick;
            err = footer_runtime::UpdateDisplayStateAndRequestRefresh(
                display_service::RefreshMode::kPartial);
            break;
        }
        case footer_runtime::FooterFocusItem::kFolder:
        case footer_runtime::FooterFocusItem::kMic:
        case footer_runtime::FooterFocusItem::kNone:
        default:
            return result;
    }

    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Footer activation failed for item=%d: %s",
                 static_cast<int>(item), esp_err_to_name(err));
    }
    return result;
}

// Routes a dashboard menu tap/press to its page. Returns false for items whose destination
// page does not exist yet, letting dashboard_page_runtime fall back to its "coming soon" toast.
bool HandleDashboardMenuItem(int menu_index, void*)
{
    if (menu_index == static_cast<int>(epaper_ui::DashboardMenuItem::kSummarize)) {
        const esp_err_t err = ShowSummarizeScreen(display_service::RefreshMode::kFull);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(kTag, "Show summarize screen failed: %s", esp_err_to_name(err));
        }
        return true;
    }
    if (menu_index == static_cast<int>(epaper_ui::DashboardMenuItem::kNotes)) {
        const esp_err_t err = ShowNotesScreen(display_service::RefreshMode::kFull);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(kTag, "Show notes screen failed: %s", esp_err_to_name(err));
        }
        return true;
    }
    if (menu_index == static_cast<int>(epaper_ui::DashboardMenuItem::kTodos)) {
        const esp_err_t err = ShowTodosScreen(display_service::RefreshMode::kFull);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(kTag, "Show todos screen failed: %s", esp_err_to_name(err));
        }
        return true;
    }
    if (menu_index == static_cast<int>(epaper_ui::DashboardMenuItem::kFollowUp)) {
        const esp_err_t err = ShowFollowUpScreen(display_service::RefreshMode::kFull);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(kTag, "Show follow-up screen failed: %s", esp_err_to_name(err));
        }
        return true;
    }
    return false;
}

void ConfirmPendingOtaImage()
{
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;

    if (running != nullptr &&
        esp_ota_get_state_partition(running, &ota_state) == ESP_OK &&
        ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_ERROR_CHECK(esp_ota_mark_app_valid_cancel_rollback());
    }
}

const char* ButtonIdName(button_service::ButtonId button)
{
    switch (button) {
        case button_service::ButtonId::kAction:
            return "ACTION";
        case button_service::ButtonId::kFunction:
            return "FN";
        case button_service::ButtonId::kUp:
            return "UP";
        case button_service::ButtonId::kDown:
            return "DOWN";
        default:
            return "UNKNOWN";
    }
}

const char* ButtonEventName(button_service::ButtonEvent event)
{
    switch (event) {
        case button_service::ButtonEvent::kPressDown:
            return "PRESS_DOWN";
        case button_service::ButtonEvent::kPressUp:
            return "PRESS_UP";
        case button_service::ButtonEvent::kPressRepeat:
            return "PRESS_REPEAT";
        case button_service::ButtonEvent::kSingleClick:
            return "SINGLE_CLICK";
        case button_service::ButtonEvent::kDoubleClick:
            return "DOUBLE_CLICK";
        case button_service::ButtonEvent::kLongPressStart:
            return "LONG_PRESS_START";
        case button_service::ButtonEvent::kLongPressUp:
            return "LONG_PRESS_UP";
        default:
            return "UNKNOWN";
    }
}

const char* RecordingStateName(recording_service::State state)
{
    switch (state) {
        case recording_service::State::kIdle:
            return "IDLE";
        case recording_service::State::kArmed:
            return "ARMED";
        case recording_service::State::kRecording:
            return "RECORDING";
        case recording_service::State::kClipReady:
            return "CLIP_READY";
        default:
            return "UNKNOWN";
    }
}

recording_session_service::Context BuildRecordingSessionContext()
{
    recording_session_service::Context context = {};
    context.lock_screen_active = lock_screen_runtime::IsActive();
    context.overlay_visible =
        overlay_runtime::IsShutdownModalVisible() || overlay_runtime::IsStorageModalVisible() ||
        overlay_runtime::IsSelectModalVisible() || overlay_runtime::IsKeyboardVisible();
    return context;
}

epaper_ui::SelectModalState BuildRecordingTagSelectModalState(
    const recording_session_service::Snapshot& snapshot)
{
    epaper_ui::SelectModalState state = {};
    state.visible = true;
    state.title_text = "Save recording as";
    // The session event handler runs while the session mutex is held, so this
    // reads the snapshot it was given instead of calling GetSnapshot.
    if (snapshot.stop_reason == recording_service::StopReason::kMaxDuration) {
        const uint32_t total_seconds = snapshot.max_recording_ms / 1000U;
        const uint32_t minutes = total_seconds / 60U;
        const uint32_t seconds = total_seconds % 60U;
        char title[40];
        if (seconds == 0) {
            std::snprintf(title, sizeof(title), "Stopped at %lu min limit",
                          static_cast<unsigned long>(minutes));
        } else {
            std::snprintf(title, sizeof(title), "Stopped at %lu:%02lu limit",
                          static_cast<unsigned long>(minutes),
                          static_cast<unsigned long>(seconds));
        }
        state.title_text = title;
    } else if (snapshot.stop_reason == recording_service::StopReason::kError) {
        state.title_text = "Stopped, memory full";
    }
    state.selected_index = 0;
    for (const auto& option : recording_session_service::TagOptions()) {
        state.items.push_back({
            .label_text = std::string(option.label_text),
        });
    }
    return state;
}

epaper_ui::ToastState BuildToast(const char* text, EmbeddedIconId icon)
{
    epaper_ui::ToastState state = {};
    state.visible = true;
    state.body_text = text != nullptr ? text : "";
    state.leading_icon = project_assets::GetIcon(icon);
    return state;
}

bool IsShutdownPending(void*)
{
    return overlay_runtime::IsShutdownPending();
}

void HandleRecordingEvent(const recording_service::Event& event, void*)
{
    ESP_LOGI(kTag,
             "Recording intent: state=%s armed=%d recording=%d has_clip=%d saving=%d exporting=%d samples=%u duration_ms=%lu level=%u",
             RecordingStateName(event.state),
             event.ui_state.armed ? 1 : 0,
             event.ui_state.recording ? 1 : 0,
             event.ui_state.has_clip ? 1 : 0,
             event.ui_state.saving ? 1 : 0,
             event.ui_state.exporting ? 1 : 0,
             static_cast<unsigned>(event.ui_state.recorded_samples),
             static_cast<unsigned long>(event.ui_state.duration_ms),
             static_cast<unsigned>(event.ui_state.input_level_percent));

    recording_session_service::HandleRecordingEvent(event);

    const esp_err_t footer_err =
        s_startup_complete.load(std::memory_order_relaxed)
            ? footer_runtime::UpdateDisplayStateAndRequestRefresh(
                  display_service::RefreshMode::kPartial)
            : footer_runtime::UpdateDisplayState();
    if (footer_err != ESP_OK && footer_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Footer update after recording event failed: %s",
                 esp_err_to_name(footer_err));
    }
}

void HandleTranscriptionEvent(const transcription_service::Event& event, void*)
{
    ESP_LOGI(kTag,
             "Transcription intent: ready=%d in_flight=%d http=%d status=%s error=%s chars=%u",
             event.snapshot.provider_ready ? 1 : 0,
             event.snapshot.request_in_flight ? 1 : 0,
             event.snapshot.last_http_status,
             event.snapshot.last_status_message.empty()
                 ? "<none>"
                 : event.snapshot.last_status_message.c_str(),
             event.snapshot.last_error_code.empty()
                 ? "<none>"
                 : event.snapshot.last_error_code.c_str(),
             static_cast<unsigned>(event.snapshot.last_transcript.size()));
    recording_session_service::HandleTranscriptionEvent(event);
}

void HandleRecordingSessionEvent(const recording_session_service::Event& event, void*)
{
    ESP_LOGI(kTag,
             "Recording session: phase=%s allowed=%d clip_saved=%d transcript_saved=%d in_flight=%d status=%s error=%s",
             recording_session_service::PhaseName(event.snapshot.phase),
             event.snapshot.allowed ? 1 : 0,
             event.snapshot.clip_saved ? 1 : 0,
             event.snapshot.transcript_saved ? 1 : 0,
             event.snapshot.request_in_flight ? 1 : 0,
             event.snapshot.last_status_message.empty()
                 ? "<none>"
                 : event.snapshot.last_status_message.c_str(),
             event.snapshot.last_error_code.empty()
                 ? "<none>"
                 : event.snapshot.last_error_code.c_str());

    bool should_emit_feedback = false;
    {
        std::lock_guard<std::mutex> lock(s_recording_session_feedback_mutex);
        should_emit_feedback =
            event.snapshot.phase != s_last_recording_session_feedback_phase ||
            event.snapshot.last_status_message != s_last_recording_session_feedback_status;
        if (should_emit_feedback) {
            s_last_recording_session_feedback_phase = event.snapshot.phase;
            s_last_recording_session_feedback_status = event.snapshot.last_status_message;
        }
    }
    if (!should_emit_feedback) {
        return;
    }

    switch (event.snapshot.phase) {
        case recording_session_service::Phase::kAwaitingTagSelection: {
            time_page_runtime::ClearPendingSelectModal();
            const esp_err_t err =
                overlay_runtime::ShowSelectModal(
                    BuildRecordingTagSelectModalState(event.snapshot));
            FlushOverlayFeedback();
            if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(kTag, "Show recording select modal failed: %s", esp_err_to_name(err));
            }
            break;
        }
        case recording_session_service::Phase::kTranscribing: {
            const esp_err_t err = overlay_runtime::ShowToast(
                BuildToast("Transcribing recording...", EmbeddedIconId::kTranscribe));
            FlushOverlayFeedback();
            if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(kTag, "Show transcription toast failed: %s", esp_err_to_name(err));
            }
            break;
        }
        case recording_session_service::Phase::kComplete: {
            epaper_ui::ToastState toast = {};
            if (event.snapshot.transcript_saved) {
                toast = BuildToast("Transcript saved to SD", EmbeddedIconId::kFileTranscript);
            } else if (!event.snapshot.last_error_code.empty()) {
                // Transcription was attempted but failed. Surface it as a failure (the recording
                // itself is still on SD) with a specific message for a quota/rate-limit error.
                const bool quota_exceeded =
                    event.snapshot.last_error_code == "RESOURCE_EXHAUSTED";
                toast = BuildToast(quota_exceeded ? "Gemini quota exceeded" : "Transcription failed",
                                   EmbeddedIconId::kClose);
            } else if (event.snapshot.clip_saved) {
                toast = BuildToast("Recording saved to SD", EmbeddedIconId::kCheck);
            } else {
                toast = BuildToast(event.snapshot.last_status_message.c_str(), EmbeddedIconId::kClose);
            }
            const esp_err_t err = overlay_runtime::ShowToastForDuration(toast, 2500);
            FlushOverlayFeedback();
            if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(kTag, "Show recording completion toast failed: %s",
                         esp_err_to_name(err));
            }
            // A saved transcript flips the recording's has_transcript flag, which fires an archive
            // event; HandleRecordingArchiveEvent re-syncs whichever page is on screen (so the card
            // swaps "audio only" for the transcript). No page-specific reload is needed here.
            break;
        }
        case recording_session_service::Phase::kFailed: {
            const char* text = event.snapshot.last_status_message.empty()
                                   ? "Recording failed"
                                   : event.snapshot.last_status_message.c_str();
            const esp_err_t err = overlay_runtime::ShowToastForDuration(
                BuildToast(text, EmbeddedIconId::kClose), 2500);
            FlushOverlayFeedback();
            if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(kTag, "Show recording failure toast failed: %s",
                         esp_err_to_name(err));
            }
            break;
        }
        // kStartCue/kStopCue own their own audio, and kRecording is now reached only after
        // the start cue has finished -- emitting kRecordingStart here as well would put two
        // sounds back to back on every take. kPlayingBack is the clip itself.
        case recording_session_service::Phase::kStartCue:
        case recording_session_service::Phase::kRecording:
        case recording_session_service::Phase::kStopCue:
        case recording_session_service::Phase::kPlayingBack:
        case recording_session_service::Phase::kIdle:
        case recording_session_service::Phase::kArmed:
        case recording_session_service::Phase::kSaving:
        default:
            break;
    }
}

void HandleSummaryEvent(const summary_service::Event& event, void*)
{
    const summary_service::Snapshot& snapshot = event.snapshot;
    const summary_service::RequestSnapshot& request = snapshot.request;

    // Keep the summarize page's cached snapshot fresh; refresh it live only when it's on screen.
    const bool page_active = ScreenActiveForRefresh(display_service::ScreenId::kSummarize);
    (void)summarize_page_runtime::OnSummarySnapshot(snapshot, page_active);

    // Toast once per request transition (request_generation bumps on start/success/failure).
    bool new_transition = false;
    {
        std::lock_guard<std::mutex> lock(s_summary_feedback_mutex);
        new_transition =
            !s_summary_feedback_seen || snapshot.request_generation != s_last_summary_feedback_generation;
        if (new_transition) {
            s_summary_feedback_seen = true;
            s_last_summary_feedback_generation = snapshot.request_generation;
        }
    }
    if (!new_transition) {
        return;
    }

    esp_err_t err = ESP_OK;
    switch (request.phase) {
        case summary_service::RequestPhase::kStarted:
            err = overlay_runtime::ShowToast(
                BuildToast(request.status_message.c_str(), EmbeddedIconId::kTranscribe));
            break;
        case summary_service::RequestPhase::kSucceeded:
            err = overlay_runtime::ShowToastForDuration(
                BuildToast(request.status_message.c_str(), EmbeddedIconId::kCheck), 2500);
            break;
        case summary_service::RequestPhase::kFailed: {
            // Say why (no transcribed notes, DNS, quota, ...), not just "Unable to summarize".
            const std::string text = summarize_page_runtime::SummaryFailureText(request);
            ESP_LOGW(kTag, "Summary failed: code=%s message=%s -> \"%s\"",
                     request.error_code.c_str(), request.error_message.c_str(), text.c_str());
            err = overlay_runtime::ShowToastForDuration(
                BuildToast(text.c_str(), EmbeddedIconId::kClose), 3000);
            break;
        }
        case summary_service::RequestPhase::kIdle:
        default:
            break;
    }
    FlushOverlayFeedback();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Show summary toast failed: %s", esp_err_to_name(err));
    }
}

void HandleStorageEvent(const storage_service::Event& event, void*)
{
    ESP_LOGI(kTag, "Storage intent: mode=%s operation=%s phase=%s err=%s",
             storage_service::ModeName(event.snapshot.mode),
             storage_service::OperationName(event.snapshot.operation),
             storage_service::OperationPhaseName(event.snapshot.phase),
             esp_err_to_name(event.snapshot.last_error));

    if (event.snapshot.operation == storage_service::Operation::kFormatSd) {
        esp_err_t overlay_err = ESP_OK;
        switch (event.snapshot.phase) {
            case storage_service::OperationPhase::kStarted:
                overlay_err = overlay_runtime::ShowStorageModalFormatting();
                break;
            case storage_service::OperationPhase::kSucceeded:
                // The format wiped every recording and cached summary; reset both services so the
                // dashboard badges/progress and the Summarize page don't render stale state when
                // the user returns to them.
                recording_archive_service::ResetForFormat();
                summary_service::ResetForFormat();
                overlay_err = overlay_runtime::ShowStorageModalFormatSuccess();
                break;
            case storage_service::OperationPhase::kFailed:
                overlay_err =
                    event.snapshot.last_error == ESP_ERR_NOT_FOUND
                        ? overlay_runtime::ShowStorageModalNoSdCard()
                        : overlay_runtime::ShowStorageModalFormatError();
                break;
            case storage_service::OperationPhase::kIdle:
            default:
                break;
        }
        if (overlay_err != ESP_OK && overlay_err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(kTag, "Storage modal update failed: %s", esp_err_to_name(overlay_err));
        }
        FlushOverlayFeedback();
    }

    // OTG drives its own modal chain: entering -> active, or straight to an error card.
    // The active card is the only way back out, so it must always be the terminal state of
    // a successful enter.
    if (event.snapshot.operation == storage_service::Operation::kEnterUsbMode ||
        event.snapshot.operation == storage_service::Operation::kExitUsbMode) {
        const bool entering =
            event.snapshot.operation == storage_service::Operation::kEnterUsbMode;
        esp_err_t overlay_err = ESP_OK;
        switch (event.snapshot.phase) {
            case storage_service::OperationPhase::kStarted:
                overlay_err = entering ? overlay_runtime::ShowStorageModalUsbEntering()
                                       : ESP_OK;
                break;
            case storage_service::OperationPhase::kSucceeded:
                overlay_err = entering ? overlay_runtime::ShowStorageModalUsbActive()
                                       : overlay_runtime::DismissStorageModal();
                break;
            case storage_service::OperationPhase::kFailed:
                overlay_err = overlay_runtime::ShowStorageModalUsbError();
                break;
            case storage_service::OperationPhase::kIdle:
            default:
                break;
        }
        if (overlay_err != ESP_OK && overlay_err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(kTag, "OTG modal update failed: %s", esp_err_to_name(overlay_err));
        }
        FlushOverlayFeedback();
        (void)SyncSettingsPageState(true);
    }

    const bool formatting_in_progress =
        event.snapshot.operation == storage_service::Operation::kFormatSd &&
        event.snapshot.phase == storage_service::OperationPhase::kStarted;
    if (!formatting_in_progress) {
        (void)SyncSettingsPageState(true);
        return;
    }

    ESP_LOGI(kTag, "Storage intent: skipping settings page refresh during active format");
}

void HandleTimezoneEvent(const timezone_service::Event& event, void*)
{
    ESP_LOGI(kTag,
             "Time intent: enabled=%d timezone=%s valid=%d source=%s ntp_synced=%d syncing=%d date=%s time=%s",
             event.snapshot.settings.enabled ? 1 : 0,
             event.snapshot.settings.timezone_name.empty()
                 ? "<unset>"
                 : event.snapshot.settings.timezone_name.c_str(),
             event.snapshot.runtime.time_valid ? 1 : 0,
             timezone_service::TimeSourceName(event.snapshot.runtime.time_source),
             event.snapshot.runtime.has_network_sync ? 1 : 0,
             event.snapshot.runtime.sync_in_progress ? 1 : 0,
             event.snapshot.runtime.current_date.empty()
                 ? "--"
                 : event.snapshot.runtime.current_date.c_str(),
             event.snapshot.runtime.current_time.empty()
                 ? "--:--"
                 : event.snapshot.runtime.current_time.c_str());

    const esp_err_t lock_screen_err = lock_screen_runtime::SyncClockState(true);
    if (lock_screen_err != ESP_OK && lock_screen_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Lock screen clock update after time event failed: %s",
                 esp_err_to_name(lock_screen_err));
    }

    // Keep the time page in sync on clock events when it is the active screen. If an overlay
    // is open over it, ui_refresh_runtime suppresses the underlay repaint globally (the state
    // is still applied), so we don't need to special-case overlays here.
    const bool time_active = ScreenActiveForRefresh(display_service::ScreenId::kTime);
    const esp_err_t time_page_err = time_page_runtime::SyncFromService(time_active);
    if (time_page_err != ESP_OK && time_page_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Time page update after time event failed: %s",
                 esp_err_to_name(time_page_err));
    }

    const esp_err_t status_bar_err =
        s_startup_complete.load(std::memory_order_relaxed)
            ? status_bar_runtime::UpdateDisplayStateAndRequestRefresh(
                  display_service::RefreshMode::kPartial)
            : status_bar_runtime::UpdateDisplayState();
    if (status_bar_err != ESP_OK && status_bar_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Status bar update after time event failed: %s",
                 esp_err_to_name(status_bar_err));
    }

    // Roll the dashboard welcome message over to the next variant when its interval elapses.
    if (ScreenActiveForRefresh(display_service::ScreenId::kHome)) {
        const esp_err_t welcome_err = dashboard_page_runtime::RefreshWelcomeIfRotated();
        if (welcome_err != ESP_OK && welcome_err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(kTag, "Dashboard welcome rotation after time event failed: %s",
                     esp_err_to_name(welcome_err));
        }
    }
}

void RegisterWifiBackendRoutes(httpd_handle_t server, void*)
{
    timezone_service::RegisterPortalRoutes(server);
    gemini_service::RegisterPortalRoutes(server);
    todoist_service::RegisterPortalRoutes(server);
    action_wheel_runtime::RegisterPortalRoutes(server);
    log_capture::RegisterPortalRoutes(server);
}

void HandleGeminiEvent(const gemini_service::Event& event, void*)
{
    ESP_LOGI(kTag,
             "Gemini intent: configured=%d source=%s ready=%d auth_checked=%d in_flight=%d http=%d status=%s error=%s",
             event.snapshot.settings.configured ? 1 : 0,
             gemini_service::ApiKeySourceName(event.snapshot.settings.api_key_source),
             event.snapshot.runtime.ready ? 1 : 0,
             event.snapshot.runtime.auth_checked ? 1 : 0,
             event.snapshot.runtime.request_in_flight ? 1 : 0,
             event.snapshot.runtime.last_http_status,
             event.snapshot.runtime.last_status_message.empty()
                 ? "<none>"
                 : event.snapshot.runtime.last_status_message.c_str(),
             event.snapshot.runtime.last_error_code.empty()
                 ? "<none>"
                 : event.snapshot.runtime.last_error_code.c_str());

    const bool ready = event.snapshot.runtime.ready;
    const bool was_ready = s_gemini_ready.exchange(ready, std::memory_order_relaxed);
    if (ready && !was_ready) {
        PlayFeedback(feedback_service::FeedbackEvent::kGeminiConnected);
    }

    const esp_err_t status_bar_err =
        s_startup_complete.load(std::memory_order_relaxed)
            ? status_bar_runtime::UpdateDisplayStateAndRequestRefresh(
                  display_service::RefreshMode::kPartial)
            : status_bar_runtime::UpdateDisplayState();
    if (status_bar_err != ESP_OK && status_bar_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Status bar update after Gemini event failed: %s",
                 esp_err_to_name(status_bar_err));
    }
    // A summary waiting on the key check starts (or reports the failure); the Summarize page's
    // hint line follows Gemini's state.
    summarize_page_runtime::OnGeminiStateChanged(event.snapshot);
    if (s_startup_complete.load(std::memory_order_relaxed) &&
        ScreenActiveForRefresh(display_service::ScreenId::kSummarize)) {
        (void)summarize_page_runtime::UpdateDisplayStateAndRequestRefresh(
            display_service::RefreshMode::kPartial);
    }

    // Settings > Gemini key shows the key status: follow a key saved from the portal or cleared
    // on the device. Off-screen the page gathers fresh values when it is next shown.
    if (s_startup_complete.load(std::memory_order_relaxed) &&
        ScreenActiveForRefresh(display_service::ScreenId::kSettings)) {
        (void)SyncSettingsPageState(true);
    }
}

void HandleWifiEvent(const wifi_service::Event& event, void*)
{
    ESP_LOGI(kTag,
             "Wi-Fi intent: state=%s detail=%s enabled=%d connected=%d ap=%d ssid=%s ip=%s ap_ssid=%s ap_url=%s rssi=%d",
             wifi_service::StateName(event.state),
             event.detail.empty() ? "" : event.detail.c_str(),
             event.ui_state.wifi_enabled ? 1 : 0,
             event.ui_state.connected ? 1 : 0,
             event.ui_state.access_point_mode ? 1 : 0,
             event.ui_state.ssid.empty() ? "<none>" : event.ui_state.ssid.c_str(),
             event.ui_state.ip_address.empty() ? "<none>" : event.ui_state.ip_address.c_str(),
             event.ui_state.ap_ssid.empty() ? "<none>" : event.ui_state.ap_ssid.c_str(),
             event.ui_state.ap_url.empty() ? "<none>" : event.ui_state.ap_url.c_str(),
             event.ui_state.rssi);
    timezone_service::SetNetworkConnected(event.ui_state.connected);
    todoist_service::SetPortalActive(event.ui_state.access_point_mode);
    todoist_service::SetNetworkUp(event.ui_state.connected);
    gemini_service::SetNetworkState(event.ui_state.connected,
                                    event.ui_state.access_point_mode);

    // Region scope, not screen scope. Wi-Fi events fire during and right after the page
    // transition, and a screen-scope partial re-inits the panel and drives it whatever the
    // content -- landing a second, weaker drive on top of a page the transition already
    // rendered correctly. RefreshChangedRegion compares against the glass first and does
    // nothing when only the status bar's own pixels are unchanged.
    const esp_err_t status_bar_err =
        s_startup_complete.load(std::memory_order_relaxed)
            ? status_bar_runtime::UpdateDisplayStateAndRequestRefresh(
                  display_service::RefreshRequest{
                      .refresh_mode = display_service::RefreshMode::kPartial,
                      .scope = display_service::RefreshScope::kRegion,
                  })
            : status_bar_runtime::UpdateDisplayState();
    if (status_bar_err != ESP_OK && status_bar_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Status bar update after Wi-Fi event failed: %s",
                 esp_err_to_name(status_bar_err));
    }

    (void)SyncSettingsPageState(true);
    (void)SyncWifiPageState(true);
    if (ScreenActiveForRefresh(display_service::ScreenId::kHome)) {
        (void)dashboard_page_runtime::SyncFromService(true);
    }
}

// Up one page level from `screen`; shared by ACTION double-click, FN double-click, and the
// on-screen back chevrons.
// Settings sub-page -> Settings root; Wi-Fi network -> Settings > Wi-Fi; Time setting ->
// Settings > Time & sleep; Details -> the list it came from; tutorial opened from Settings ->
// Settings > About & help; everything else (Settings root included) -> Home.
void ShowParentScreen(display_service::ScreenId screen, const char* source)
{
    esp_err_t err = ESP_OK;
    if (screen == display_service::ScreenId::kDetails) {
        ESP_LOGI(kTag, "%s: Details -> source page", source);
        err = ShowDetailsSourceScreen();
    } else if (screen == display_service::ScreenId::kOnboarding && s_onboarding_from_settings) {
        ESP_LOGI(kTag, "%s: Onboarding -> Settings > About & help", source);
        s_onboarding_from_settings = false;
        settings_page_runtime::RequestSection(SettingsSection::kAbout, SettingsAction::kShowTutorial);
        err = ShowSettingsScreen(display_service::RefreshMode::kFull);
    } else if (screen == display_service::ScreenId::kWifi) {
        ESP_LOGI(kTag, "%s: Wi-Fi network -> Settings > Wi-Fi", source);
        settings_page_runtime::RequestSection(SettingsSection::kConnect,
                                              SettingsAction::kOpenWifiNetwork);
        err = ShowSettingsScreen(display_service::RefreshMode::kFull);
    } else if (screen == display_service::ScreenId::kTime) {
        ESP_LOGI(kTag, "%s: Time setting -> Settings > Time & sleep", source);
        settings_page_runtime::RequestSection(SettingsSection::kTimeSleep,
                                              SettingsAction::kOpenTimeSetting);
        err = ShowSettingsScreen(display_service::RefreshMode::kFull);
    } else if (screen == display_service::ScreenId::kSettings &&
               settings_page_runtime::RequestParentSection()) {
        ESP_LOGI(kTag, "%s: Settings sub-page -> Settings", source);
        err = ShowSettingsScreen(display_service::RefreshMode::kFull);
    } else {
        if (screen == display_service::ScreenId::kOnboarding) {
            // First-run onboarding: leaving it is the same as finishing it.
            MarkOnboardingViewed();
        }
        ESP_LOGI(kTag, "%s: screen=%d -> Home", source, static_cast<int>(screen));
        err = ShowHomeScreen(display_service::RefreshMode::kFull);
    }
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "%s navigation failed: %s", source, esp_err_to_name(err));
    }
}

// Double-click = "back one level". Skipped while recording/saving, during playback, with
// a dialog open (select list, keyboard, confirm/storage card; those consume input before
// this runs, checked again here), or on the lock screen (backing out would bypass the lock).
// Returns the skip reason, or nullptr when the gesture may run.
const char* FunctionDoubleClickBackSkipReason(bool allow_sticky_overlay)
{
    if (recording_service::IsInitialized()) {
        const recording_service::UiState recording = recording_service::GetUiState();
        if (recording.armed || recording.recording || recording.saving || recording.exporting) {
            return "recording";
        }
    }
    if (playback_service::IsPlaying()) {
        return "playback";
    }
    if (lock_screen_runtime::IsActive()) {
        return "lock screen";
    }
    if (overlay_runtime::IsInputCaptured() &&
        !(allow_sticky_overlay && overlay_runtime::IsStickyNoteVisible() &&
          !overlay_runtime::IsSelectModalVisible() && !overlay_runtime::IsKeyboardVisible() &&
          !overlay_runtime::IsShutdownModalVisible() && !overlay_runtime::IsStorageModalVisible())) {
        return "dialog open";
    }
    return nullptr;
}

bool IsBackDoubleClick(const button_service::ButtonEventInfo& event)
{
    return event.event == button_service::ButtonEvent::kDoubleClick &&
           event.button == button_service::ButtonId::kAction;
}

const char* BackGestureLabel(button_service::ButtonId button)
{
    return button == button_service::ButtonId::kAction ? "ACTION double-click back"
                                                       : "FN double-click back";
}

// The sticky-note viewer is a full-page overlay, not a dialog, so it takes part in "back":
// first leave transcript scroll, then close it. Runs ahead of overlay input dispatch (which
// would otherwise swallow the event). Returns true when consumed.
bool HandleDoubleClickStickyBack(const button_service::ButtonEventInfo& event)
{
    if (!IsBackDoubleClick(event) || !overlay_runtime::IsStickyNoteVisible()) {
        return false;
    }
    const char* label = BackGestureLabel(event.button);
    const char* skip = FunctionDoubleClickBackSkipReason(true);
    if (skip != nullptr) {
        ESP_LOGI(kTag, "%s skipped: %s", label, skip);
        return false;
    }
    if (overlay_runtime::StickyNoteBack()) {
        ESP_LOGI(kTag, "%s: left sticky note", label);
        PlayFeedback(feedback_service::FeedbackEvent::kButtonDoubleClick);
        return true;
    }
    return false;
}

// Levels, innermost first: entered row/card/scroll/network list -> page top level ->
// parent page (ShowParentScreen) -> ... -> Home. On Home it does nothing. Repeated
// double-clicks therefore always reach Home.
bool HandleDoubleClickBack(const button_service::ButtonEventInfo& event)
{
    if (!IsBackDoubleClick(event)) {
        return false;
    }
    const char* label = BackGestureLabel(event.button);
    const char* skip = FunctionDoubleClickBackSkipReason(false);
    if (skip != nullptr) {
        ESP_LOGI(kTag, "%s skipped: %s", label, skip);
        return false;
    }
    const display_service::ScreenId screen = display_service::GetCurrentScreen();
    if (screen == display_service::ScreenId::kHome) {
        ESP_LOGI(kTag, "%s: already home", label);
        return true;
    }
    if (page_input_runtime::ExitActiveControlForCurrentScreen()) {
        ESP_LOGI(kTag, "%s: left entered control on screen=%d", label,
                 static_cast<int>(screen));
        PlayFeedback(feedback_service::FeedbackEvent::kButtonDoubleClick);
        return true;
    }

    PlayFeedback(feedback_service::FeedbackEvent::kButtonDoubleClick);
    ShowParentScreen(screen, label);
    return true;
}

void JumpFromWheel(action_wheel_runtime::Slot slot)
{
    using Slot = action_wheel_runtime::Slot;
    switch (slot) {
        case Slot::kRecord:
            break;
        case Slot::kTodos:
        case Slot::kTodoist:
            (void)ShowTodosScreen(display_service::RefreshMode::kFull);
            return;
        case Slot::kSummarize:
            (void)ShowSummarizeScreen(display_service::RefreshMode::kFull);
            return;
        case Slot::kSettings:
            (void)ShowSettingsScreen(display_service::RefreshMode::kFull);
            return;
        case Slot::kHome:
            (void)ShowHomeScreen(display_service::RefreshMode::kFull);
            return;
        case Slot::kNotes:
            (void)ShowNotesScreen(display_service::RefreshMode::kFull);
            return;
        case Slot::kFollowUp:
            (void)ShowFollowUpScreen(display_service::RefreshMode::kFull);
            return;
        case Slot::kSticky:
            ShowFollowUpStickyNotes();
            return;
    }
}

void StartRecordingFromWheel()
{
    const recording_session_service::Context context = {
        .lock_screen_active = lock_screen_runtime::IsActive(),
        .overlay_visible = overlay_runtime::IsInputCaptured(),
    };
    if (recording_session_service::HandlePowerPressDown(context)) {
        (void)recording_session_service::HandlePowerLongPressStart(context);
    }
}

void HandleDispatchedButtonEvent(const button_service::ButtonEventInfo& event)
{
    ESP_LOGI(kTag, "Button intent: button=%s event=%s pressed_ms=%lu",
             ButtonIdName(event.button), ButtonEventName(event.event),
             static_cast<unsigned long>(event.pressed_ms));

    const action_wheel_runtime::ButtonEffect wheel = action_wheel_runtime::HandleButton(event);
    switch (wheel.kind) {
        case action_wheel_runtime::ButtonKind::kPass:
            break;
        case action_wheel_runtime::ButtonKind::kEat:
            device_sleep_runtime::NotifyUserActivity();
            return;
        case action_wheel_runtime::ButtonKind::kOpen:
            device_sleep_runtime::NotifyUserActivity();
            PlayFeedback(feedback_service::FeedbackEvent::kButtonLongPress);
            return;
        case action_wheel_runtime::ButtonKind::kClose:
            device_sleep_runtime::NotifyUserActivity();
            PlayFeedback(feedback_service::FeedbackEvent::kButtonClick);
            return;
        case action_wheel_runtime::ButtonKind::kJump:
            device_sleep_runtime::NotifyUserActivity();
            PlayFeedback(feedback_service::FeedbackEvent::kButtonClick);
            JumpFromWheel(wheel.slot);
            return;
        case action_wheel_runtime::ButtonKind::kRecord:
            device_sleep_runtime::NotifyUserActivity();
            StartRecordingFromWheel();
            return;
        case action_wheel_runtime::ButtonKind::kBack:
            device_sleep_runtime::NotifyUserActivity();
            break;
    }

    if (HandleDoubleClickStickyBack(event)) {
        device_sleep_runtime::NotifyUserActivity();
        return;
    }

    const app_interaction::InputResult overlay_result =
        input_focus_runtime::HandleButtonEvent(event);
    PlayInteractionFeedback(overlay_result);
    if (overlay_result.select_modal_submitted) {
        if (!notes_page_runtime::HandleItemActionSelection(
                overlay_result.select_modal_selected_index) &&
            !todos_page_runtime::HandleItemActionSelection(
                overlay_result.select_modal_selected_index) &&
            !follow_up_page_runtime::HandleItemActionSelection(
                overlay_result.select_modal_selected_index) &&
            !time_page_runtime::HandleSelectModalSubmit(
                overlay_result.select_modal_selected_index)) {
            (void)recording_session_service::SubmitTagSelection(
                overlay_result.select_modal_selected_index);
        }
        ShowDetailsScreenIfRequested();
    }
    if (overlay_result.request_format_sd_card) {
        const esp_err_t err = storage_service::RequestFormatSdCard();
        if (err != ESP_OK) {
            ESP_LOGW(kTag, "Format SD request failed: %s", esp_err_to_name(err));
            const storage_service::Snapshot snapshot = storage_service::GetSnapshot();
            const esp_err_t overlay_err =
                (!snapshot.inserted || err == ESP_ERR_NOT_FOUND)
                    ? overlay_runtime::ShowStorageModalNoSdCard()
                    : overlay_runtime::ShowStorageModalFormatError();
            FlushOverlayFeedback();
            if (overlay_err != ESP_OK && overlay_err != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(kTag, "Format SD error modal failed: %s",
                         esp_err_to_name(overlay_err));
            }
        }
    }
    if (overlay_result.request_exit_usb_mode) {
        const esp_err_t err = storage_service::RequestExitUsbMode();
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(kTag, "Exit USB mode request failed: %s", esp_err_to_name(err));
        }
    }
    if (overlay_result.request_shutdown && s_shutdown_task != nullptr) {
        xTaskNotifyGive(s_shutdown_task);
    }
    if (overlay_result.consumed) {
        return;
    }

    if (device_sleep_runtime::ConsumeWakeOnlyPowerButtonEvent(event)) {
        return;
    }

    if (storage_service::IsWriteBusy()) {
        ESP_LOGI(kTag, "Button ignored while storage write is active");
        return;
    }

    // No UP+power shutdown chord on this board. That gesture existed for the Sticky's
    // discrete power latch; here the AXP2101 owns power-off through its own key, so a
    // chord would only duplicate it and can misfire during navigation.

    const device_sleep_service::Stage stage_before =
        device_sleep_service::GetSnapshot().runtime.stage;
    device_sleep_runtime::NotifyUserActivity();
    if (event.button == button_service::ButtonId::kAction &&
        stage_before == device_sleep_service::Stage::kDisplaySleeping) {
        device_sleep_runtime::ArmPowerButtonWakeGesture("display-sleep wake");
        return;
    }

    // Global: ACTION double-click goes back one level from any page, ahead of the page
    // handlers. FN double-click does the same when it lands. A double-click is not a
    // SINGLE_CLICK, so it does not also activate the focused item.
    if (HandleDoubleClickBack(event)) {
        return;
    }

    // The ACTION press/hold gesture (arm on press-down, start on long-press,
    // stop/cancel on release) is a global recording control, so it must be
    // evaluated before per-screen page input. Taps (single/double click) fall
    // through the switch's default below and are routed to the page handlers.
    if (event.button == button_service::ButtonId::kAction) {
        // A click on the details page is Transcribe/Play, not a recording.
        // Press-down would arm and press-up would cancel before the click lands.
        const bool details_click =
            display_service::GetCurrentScreen() == display_service::ScreenId::kDetails &&
            (event.event == button_service::ButtonEvent::kPressDown ||
             event.event == button_service::ButtonEvent::kPressUp);
        if (details_click) {
            // Fall through to the page. A hold still reaches long-press below,
            // but without an arm it does not start a take.
        } else {
        const recording_session_service::Context recording_context =
            BuildRecordingSessionContext();
        bool handled = false;
        switch (event.event) {
            case button_service::ButtonEvent::kPressDown:
                handled = recording_session_service::HandlePowerPressDown(recording_context);
                break;
            case button_service::ButtonEvent::kLongPressStart:
                handled = recording_session_service::HandlePowerLongPressStart(recording_context);
                break;
            case button_service::ButtonEvent::kPressUp:
                handled = recording_session_service::HandlePowerPressUp(recording_context);
                break;
            default:
                break;
        }
        if (handled) {
            return;
        }
        }
    }

    const page_input_runtime::ButtonResult page_button_result =
        page_input_runtime::HandleButtonEventForCurrentScreen(event);
    if (page_button_result.handled) {
        PlayInteractionFeedback(page_button_result.interaction_result);
        if (page_button_result.footer_item != footer_runtime::FooterFocusItem::kNone) {
            const app_interaction::InputResult footer_result =
                HandleFooterActivate(page_button_result.footer_item, nullptr);
            PlayInteractionFeedback(footer_result);
        }
        if (page_button_result.navigate_back) {
            ShowParentScreen(display_service::GetCurrentScreen(), "Back chevron");
        }
        HandleDetailsBackIfRequested();
        HandleOnboardingDismissIfRequested();
        ShowOnboardingFromSettingsIfRequested();
        FlushOverlayFeedback();
        return;
    }

    switch (event.event) {
        case button_service::ButtonEvent::kSingleClick:
            // Intentionally inert. UP/DOWN navigation is driven on press-down/
            // repeat via input_focus_runtime, and POWER_OK activation via page
            // input above. In particular, UP/DOWN must not drive anything while
            // the lock screen is active -- this previously buzzed and forced a
            // lock-screen refresh, making the keys feel live behind the lock.
            break;
        case button_service::ButtonEvent::kDoubleClick:
            // ACTION and FN double-click ("back one level") are handled globally above.
            // They only land here when skipped (recording, playback, dialog, lock screen).
            // Lock/unlock lives on the PMIC power key. DOWN is excluded because holding it
            // is the app-wide "exit an entered UI" gesture and the page input owns its cue.
            // Everything else just plays the double-click cue.
            if (event.button != button_service::ButtonId::kDown &&
                event.button != button_service::ButtonId::kAction &&
                event.button != button_service::ButtonId::kFunction) {
                PlayFeedback(feedback_service::FeedbackEvent::kButtonDoubleClick);
            }
            break;
        case button_service::ButtonEvent::kLongPressStart:
            // FN has no long-press action either -- shutdown moved to the power key.
            // ACTION's long press starts a recording and plays its own cue.
            if (event.button != button_service::ButtonId::kAction) {
                PlayFeedback(feedback_service::FeedbackEvent::kButtonLongPress);
            }
            break;
        default:
            break;
    }

}

// Power-key policy: what each press does. power_key_runtime owns the PMIC plumbing and
// hands us a decoded press.
void HandlePowerKeyPress(power_key_runtime::Press press, void*)
{
    if (s_shutdown_teardown_started.load()) {
        ESP_LOGW(kTag, "Power key during shutdown teardown: cancelling by restart");
        vTaskDelay(pdMS_TO_TICKS(50));
        esp_restart();
    }
    action_wheel_runtime::CloseAll();
    if (press == power_key_runtime::Press::kLong) {
        if constexpr (!kEnablePowerButtonShutdown) {
            ESP_LOGW(kTag, "Power key long press ignored; shutdown is disabled");
            return;
        }
        if (s_shutdown_task == nullptr) {
            ESP_LOGW(kTag, "Power key long press ignored; shutdown task unavailable");
            return;
        }

        const esp_err_t err = overlay_runtime::ShowShutdownModal();
        FlushOverlayFeedback();
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(kTag, "Show shutdown modal failed: %s", esp_err_to_name(err));
        }
        return;
    }

    // Don't toggle the lock underneath a shutdown confirmation the user is answering.
    if (overlay_runtime::IsShutdownModalVisible()) {
        return;
    }

    // Clear any overlay that captures input first, so unlocking never lands the user back
    // in a keyboard or select list whose context is long gone.
    (void)overlay_runtime::DismissSelectModal();
    (void)overlay_runtime::DismissKeyboard();

    const bool was_active = lock_screen_runtime::IsActive();
    const esp_err_t err = lock_screen_runtime::Toggle();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Power key lock toggle failed: %s", esp_err_to_name(err));
        return;
    }
    PlayFeedback(was_active ? feedback_service::FeedbackEvent::kUnlock
                            : feedback_service::FeedbackEvent::kLock);
}

void HandleButtonEvent(const button_service::ButtonEventInfo& event, void*)
{
    if (s_shutdown_teardown_started.load()) {
        ESP_LOGW(kTag, "Button during shutdown teardown: cancelling by restart");
        vTaskDelay(pdMS_TO_TICKS(50));
        esp_restart();
    }
    button_input_runtime::HandleHardwareEvent(
        event,
        [](const button_service::ButtonEventInfo& dispatched_event) {
            HandleDispatchedButtonEvent(dispatched_event);
        });
}

// Everything that draws current or could re-wake the board once the PMIC cuts the rails.
void TearDownForPowerOff()
{
    s_shutdown_teardown_started.store(true);
    ESP_LOGW(kTag, "Power-off teardown: begin");
    if (recording_service::IsInitialized()) {
        const recording_service::UiState recording = recording_service::GetUiState();
        if (recording.recording) {
            ESP_LOGW(kTag, "Power-off teardown: finishing active recording");
            (void)recording_service::Finish();
        } else if (recording.armed) {
            (void)recording_service::Cancel();
        }
        for (int i = 0; i < 100 && recording_service::GetUiState().saving; ++i) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    if (playback_service::IsPlaying()) {
        playback_service::Stop();
    }

    const bool wifi_clean = wifi_service::ShutdownForPowerOff(3000);
    ESP_LOGI(kTag, "Power-off teardown: Wi-Fi/AP stopped (%s)", wifi_clean ? "clean" : "forced");

    const esp_err_t imu_err = imu_service::PowerDown();
    ESP_LOGI(kTag, "Power-off teardown: IMU power-down %s", esp_err_to_name(imu_err));

    AudioCodec* codec = waveshare_board::GetAudioCodec();
    if (codec != nullptr) {
        codec->EnableInput(false);
        codec->EnableOutput(false);
        vTaskDelay(pdMS_TO_TICKS(100));  // let an in-flight I2S read/write return
        codec->Shutdown();               // mutes, closes the ES8311 and drops the amp enable
    }
    ESP_LOGI(kTag, "Power-off teardown: codec + amp off");

    const esp_err_t sd_err = storage_service::UnmountForShutdown();
    ESP_LOGI(kTag, "Power-off teardown: SD unmount %s", esp_err_to_name(sd_err));
    power_service::StopTelemetryForShutdown();
    ESP_LOGW(kTag, "Power-off teardown: done");
}

void ShowPowerScreenOrLog(epaper_ui::PowerScreenKind kind)
{
    const esp_err_t err = display_service::ShowPowerScreen(kind);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Power screen draw failed: %s", esp_err_to_name(err));
    }
}

// Shutdown confirmed. On battery: "Powered off" screen, teardown, verified PMIC power-off.
// On USB (the PMIC won't cut the rails while VBUS is up): "Unplug to finish", teardown, then
// wait for VBUS to go away and power off. Never returns.
[[noreturn]] void RunConfirmedShutdown()
{
    ESP_LOGW(kTag, "Shutdown request accepted; waiting for power button release settle");
    PlayFeedback(feedback_service::FeedbackEvent::kShutdown);
    vTaskDelay(kPowerButtonReleaseSettleDelay);

    const bool usb = power_service::IsUsbPowerPresentNow();
    ESP_LOGW(kTag, "Shutdown: power source=%s", usb ? "USB" : "battery");
    ShowPowerScreenOrLog(usb ? epaper_ui::PowerScreenKind::kUnplugToFinish
                             : epaper_ui::PowerScreenKind::kPoweredOff);
    TearDownForPowerOff();

    bool showing_powered_off = !usb;
    while (true) {
        if (power_service::IsUsbPowerPresentNow()) {
            if (showing_powered_off) {
                ShowPowerScreenOrLog(epaper_ui::PowerScreenKind::kUnplugToFinish);
                showing_powered_off = false;
            }
            ESP_LOGW(kTag, "Shutdown: waiting for USB unplug (any button cancels)");
            while (power_service::IsUsbPowerPresentNow()) {
                vTaskDelay(kUnplugPollPeriod);
            }
            ESP_LOGW(kTag, "Shutdown: USB unplugged; powering off");
        }
        if (!showing_powered_off) {
            ShowPowerScreenOrLog(epaper_ui::PowerScreenKind::kPoweredOff);
            showing_powered_off = true;
        }
        const esp_err_t err = power_service::PowerOffVerified(3);
        if (err == ESP_ERR_INVALID_STATE) {
            continue;  // USB came back between the check and the write
        }
        // Every write was ignored on battery. Say so on screen; the 6 s hold still works.
        ShowPowerScreenOrLog(epaper_ui::PowerScreenKind::kPowerOffFailed);
        showing_powered_off = false;
        while (!power_service::IsUsbPowerPresentNow()) {
            vTaskDelay(pdMS_TO_TICKS(5000));
            if (power_service::PowerOffVerified(1) != ESP_FAIL) {
                break;
            }
        }
    }
}

void ShutdownTask(void*)
{
    while (true) {
        if (ulTaskNotifyTake(pdTRUE, kPowerTaskPollPeriod) > 0) {
            RunConfirmedShutdown();
        }
        (void)overlay_runtime::DismissIdleOverlays(kOverlayIdleTimeoutMs);
    }
}

void DecorateStatusJson(cJSON* root, void*)
{
    // Build identifier: same version string as Settings > About & help > Firmware.
    const esp_app_desc_t* app = esp_app_get_description();
    cJSON_AddStringToObject(root, "build", app != nullptr ? app->version : "unknown");
    cJSON_AddStringToObject(root, "build_branch", FOLLOUP_BUILD_BRANCH);
    if (app != nullptr) {
        char built[40] = {};
        std::snprintf(built, sizeof(built), "%s %s", app->date, app->time);
        cJSON_AddStringToObject(root, "build_time", built);
    }
#if CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC
    cJSON_AddStringToObject(root, "tls_alloc", "psram");
#else
    cJSON_AddStringToObject(root, "tls_alloc", "internal");
#endif

    // Heap: the same one-line summary as the portal heartbeat (incl. the task whose allocation
    // failed last), plus the startup baseline to compare int_free against.
    char heap[256];
    portal_net::FormatHeap(heap, sizeof(heap));
    cJSON_AddStringToObject(root, "heap", heap);
    cJSON_AddNumberToObject(root, "int_free_at_boot",
                            s_boot_internal_free.load(std::memory_order_relaxed));

    // Gemini: readiness and the last failed call (any of auth / summary / transcription).
    const gemini_service::Snapshot gemini = gemini_service::GetSnapshot();
    const gemini_service::LastFailure failure = gemini_service::GetLastFailure();
    cJSON_AddBoolToObject(root, "gemini_ready", gemini.runtime.ready);
    cJSON_AddBoolToObject(root, "gemini_auth_checked", gemini.runtime.auth_checked);
    cJSON_AddStringToObject(root, "gemini_last_error", failure.code);
    cJSON_AddStringToObject(root, "gemini_last_error_detail", failure.detail);
    cJSON_AddNumberToObject(root, "gemini_last_error_http", failure.http_status);
    cJSON_AddNumberToObject(root, "gemini_last_error_ms", failure.at_ms);
    cJSON_AddNumberToObject(root, "gemini_error_count", failure.count);
    todoist_service::AppendStatusJson(root);

    const power_service::PmicPowerReason reason = power_service::GetPmicPowerReason();
    cJSON* pmic = cJSON_AddObjectToObject(root, "pmic");
    if (pmic == nullptr) {
        return;
    }
    cJSON_AddNumberToObject(pmic, "power_on_raw", reason.on_raw);
    cJSON_AddStringToObject(pmic, "power_on_source", reason.on_text);
    cJSON_AddNumberToObject(pmic, "last_power_off_raw", reason.off_raw);
    cJSON_AddStringToObject(pmic, "last_power_off_source", reason.off_text);
}

void StartShutdownTask()
{
    if (s_shutdown_task != nullptr) {
        return;
    }

    const BaseType_t created = xTaskCreatePinnedToCoreWithCaps(
        ShutdownTask,
        "app_shutdown",
        kShutdownTaskStackBytes,
        nullptr,
        followup_task_config::kPriorityAppShutdown,
        &s_shutdown_task,
        followup_task_config::kAppCore,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (created != pdPASS) {
        s_shutdown_task = nullptr;
        ESP_LOGW(kTag, "Failed to create shutdown task");
    }
}

void InitButtonService()
{
    const esp_err_t err = input_runtime_setup::InitButtonInput();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Button input init failed: %s", esp_err_to_name(err));
    }
}

void InitFeedbackService()
{
    const esp_err_t err = feedback_service::Init();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Feedback service init failed: %s", esp_err_to_name(err));
        return;
    }
}

void InitDisplayService()
{
    const esp_err_t err = display_service::Init();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Display service init failed: %s", esp_err_to_name(err));
    }
}

void InitUiRefreshRuntime()
{
    const esp_err_t err = ui_refresh_runtime::Init();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "UI refresh runtime init failed: %s", esp_err_to_name(err));
    }
}

void InitLockScreenRuntime()
{
    const esp_err_t err = lock_screen_runtime::Init();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Lock screen runtime init failed: %s", esp_err_to_name(err));
    }
}

void InitOverlayRuntime()
{
    const esp_err_t err = overlay_runtime::Init();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Overlay runtime init failed: %s", esp_err_to_name(err));
    }
}

void InitStorageService()
{
    storage_service::SetEventHandler(HandleStorageEvent, nullptr);
    const esp_err_t err = storage_service::Init();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Storage service init failed: %s", esp_err_to_name(err));
    }
    storage_service::LogDebugStatus();
}

void InitTimezoneService()
{
    timezone_service::SetEventHandler(HandleTimezoneEvent, nullptr);
    const esp_err_t err = timezone_service::Init();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Timezone service init failed: %s", esp_err_to_name(err));
    }
}

void HandleTodoistEvent(const todoist_service::Event& event, void*)
{
    if (event.test_finished && !event.message.empty()) {
        epaper_ui::ToastState toast = {};
        toast.visible = true;
        toast.body_text = event.message;
        (void)overlay_runtime::ShowToastForDuration(toast, 2500);
    }
    if (event.inbox_changed && ScreenActiveForRefresh(display_service::ScreenId::kTodos)) {
        (void)todos_page_runtime::SyncFromArchive(true);
    }
    if (event.inbox_changed && ScreenActiveForRefresh(display_service::ScreenId::kHome)) {
        (void)dashboard_page_runtime::SyncFromService(true);
    }
    if (event.promote == todoist_service::PromoteOutcome::kSent) {
        epaper_ui::ToastState toast = {};
        toast.visible = true;
        toast.body_text = "Sent to Todoist";
        (void)overlay_runtime::ShowToastForDuration(toast, 2500);
        todos_page_runtime::ShowTodoistTab();
    } else if (event.promote == todoist_service::PromoteOutcome::kOffline) {
        epaper_ui::ToastState toast = {};
        toast.visible = true;
        toast.body_text = "Offline. Todo kept.";
        (void)overlay_runtime::ShowToastForDuration(toast, 2500);
    } else if (event.promote == todoist_service::PromoteOutcome::kFailed) {
        epaper_ui::ToastState toast = {};
        toast.visible = true;
        toast.body_text = "Could not send. Todo kept.";
        (void)overlay_runtime::ShowToastForDuration(toast, 2500);
    }
    if (ScreenActiveForRefresh(display_service::ScreenId::kSettings)) {
        (void)SyncSettingsPageState(true);
    }
}

void HandleRecordingArchiveEvent(const recording_archive_service::Event&, void*)
{
    const bool home_active = ScreenActiveForRefresh(display_service::ScreenId::kHome);
    const esp_err_t err = dashboard_page_runtime::SyncFromService(home_active);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Dashboard update after archive event failed: %s", esp_err_to_name(err));
    }

    // The archive changed (recording saved / deleted / re-tagged / follow-up toggled). If one of
    // the archive-backed feature pages is on screen, re-sync it so it does not show stale data.
    // Non-active pages re-sync on entry (ShowXScreen), so only the current screen is refreshed.
    esp_err_t page_err = ESP_OK;
    switch (display_service::GetCurrentScreen()) {
        case display_service::ScreenId::kNotes:
            page_err = notes_page_runtime::SyncFromArchive(true);
            break;
        case display_service::ScreenId::kTodos:
            page_err = todos_page_runtime::SyncFromArchive(true);
            break;
        case display_service::ScreenId::kFollowUp:
            page_err = follow_up_page_runtime::SyncFromArchive(true);
            break;
        case display_service::ScreenId::kSummarize:
            page_err = summarize_page_runtime::SyncFromService(true);
            break;
        case display_service::ScreenId::kDetails:
            // Re-sync so a just-finished transcription replaces the empty state (and drops the
            // Transcribe button) without leaving the page.
            page_err = details_page_runtime::SyncFromArchive(true);
            break;
        default:
            break;
    }
    if (page_err != ESP_OK && page_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Active page update after archive event failed: %s",
                 esp_err_to_name(page_err));
    }
}

void InitRecordingArchiveService()
{
    recording_archive_service::SetEventHandler(HandleRecordingArchiveEvent, nullptr);
    recording_archive_service::Init();
}

void InitTodoistService()
{
    todoist_service::SetEventHandler(HandleTodoistEvent, nullptr);
    todoist_service::Init();
}

void InitGeminiService()
{
    gemini_service::SetEventHandler(HandleGeminiEvent, nullptr);
    const esp_err_t err = gemini_service::Init();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Gemini service init failed: %s", esp_err_to_name(err));
    }
}

void InitWifiService()
{
    wifi_service::SetEventHandler(HandleWifiEvent, nullptr);
    // Keep scans off the air while the panel is refreshing.
    wifi_service::SetScanDeferProvider(
        [](void*) { return display_service::IsRefreshInProgress(); }, nullptr);
    wifi_service::SetPortalRouteRegistrar(RegisterWifiBackendRoutes, nullptr);
    const esp_err_t err = wifi_service::Init();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Wi-Fi service init failed: %s", esp_err_to_name(err));
        return;
    }
    wifi_service::Start();
}

void InitRecordingService()
{
    recording_service::SetEventHandler(HandleRecordingEvent, nullptr);
    const esp_err_t err = recording_service::Init();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Recording service init failed: %s", esp_err_to_name(err));
        return;
    }

    recording_service::LogDebugStatus();
}

void InitTranscriptionService()
{
    transcription_service::SetEventHandler(HandleTranscriptionEvent, nullptr);
    const esp_err_t err = transcription_service::Init();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Transcription service init failed: %s", esp_err_to_name(err));
    }
}

void InitRecordingSessionService()
{
    recording_session_service::SetEventHandler(HandleRecordingSessionEvent, nullptr);
    const esp_err_t err = recording_session_service::Init();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Recording session service init failed: %s", esp_err_to_name(err));
    }
}

void InitFooterRuntime()
{
    footer_runtime::SetActivateHandler(HandleFooterActivate, nullptr);
    dashboard_page_runtime::SetMenuItemHandler(HandleDashboardMenuItem, nullptr);
    footer_runtime::SetLayoutState(FooterLayoutForScreen(display_service::ScreenId::kHome));
    footer_runtime::SetProjectionState(
        page_input_runtime::BuildFooterProjectionForScreen(display_service::ScreenId::kHome));
    const esp_err_t err = footer_runtime::UpdateDisplayState();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Footer runtime init failed: %s", esp_err_to_name(err));
    }

    const esp_err_t settings_err = settings_page_runtime::UpdateDisplayState();
    if (settings_err != ESP_OK && settings_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Settings page runtime init failed: %s",
                 esp_err_to_name(settings_err));
    }

    const esp_err_t wifi_err = wifi_page_runtime::SyncFromService(false);
    if (wifi_err != ESP_OK && wifi_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "WiFi page runtime init failed: %s", esp_err_to_name(wifi_err));
    }
}

// Must run after the display, lock screen and shutdown task exist, since a press can reach
// all three immediately.
void InitPowerKeyRuntime()
{
    power_key_runtime::SetPressHandler(&HandlePowerKeyPress, nullptr);
    const esp_err_t err = power_key_runtime::Init();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Power key runtime init failed: %s", esp_err_to_name(err));
    }
}

void InitImuService()
{
    const esp_err_t err = imu_service::Init();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "IMU service init failed: %s", esp_err_to_name(err));
        return;
    }
    imu_service::LogDebugStatus();
}

void InitDeviceSleepRuntime()
{
    device_sleep_runtime::SetShutdownPendingProvider(IsShutdownPending, nullptr);

    device_sleep_runtime::AutoSleepSettings settings = {};
    settings.enabled = true;
    settings.display_sleep_timeout_seconds = kAutoSleepDisplaySleepTimeoutSeconds;
    settings.light_sleep_timeout_seconds = kAutoSleepLightSleepTimeoutSeconds;
    settings.motion_wake_enabled = true;
    settings.interaction_wake_enabled = true;

    const esp_err_t err = device_sleep_runtime::StartAutoSleep(settings);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Device auto-sleep init failed: %s", esp_err_to_name(err));
    }

    const esp_err_t motion_err = device_sleep_runtime::StartMotionPolling();
    if (motion_err != ESP_OK) {
        ESP_LOGW(kTag, "Device sleep motion polling init failed: %s",
                 esp_err_to_name(motion_err));
    }
}

}  // namespace

static void LogBootHeap(const char* when)
{
    ESP_LOGI(kTag,
             "Boot heap (%s): internal_free=%u largest=%u min_ever=%u dma_free=%u dma_largest=%u "
             "psram_free=%u",
             when,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(
                 heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(
                 heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_DMA)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
}

void Run()
{
    LogBootHeap("start");
    ESP_ERROR_CHECK(power_service::EnablePowerHold());
    ConfirmPendingOtaImage();
    ESP_ERROR_CHECK(power_service::Init());
    power_service::LogDebugStatus();
    InitFeedbackService();
    // On this board the SD card needs to enter and stay in SPI mode before
    // the shared-bus display path is brought up. Settings state has to exist
    // first: storage init emits a mount event that syncs the Settings page.
    const esp_err_t settings_state_err = settings_page_runtime::Init();
    if (settings_state_err != ESP_OK) {
        ESP_LOGW(kTag, "Settings page state init failed: %s",
                 esp_err_to_name(settings_state_err));
    }
    InitStorageService();
    InitDisplayService();
    InitUiRefreshRuntime();
    action_wheel_runtime::Init();
    InitLockScreenRuntime();
    InitOverlayRuntime();
    input_runtime_setup::Configure({
        .inputs_enabled = &InputsEnabled,
        .inputs_enabled_context = nullptr,
        .button_handler = &HandleButtonEvent,
        .button_handler_context = nullptr,
    });
    PlayFeedback(feedback_service::FeedbackEvent::kStartup);
    InitImuService();
    InitDeviceSleepRuntime();
    InitTimezoneService();
    InitRecordingArchiveService();
    InitGeminiService();
    InitTodoistService();
    InitWifiService();
    wifi_service::SetStatusJsonDecorator(&DecorateStatusJson, nullptr);
    InitRecordingService();
    InitTranscriptionService();
    InitRecordingSessionService();
    InitFooterRuntime();
    StartShutdownTask();
    InitPowerKeyRuntime();
    InitButtonService();
    const esp_err_t status_bar_err = status_bar_runtime::UpdateDisplayState();
    if (status_bar_err != ESP_OK && status_bar_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Initial status bar update failed: %s", esp_err_to_name(status_bar_err));
    }
    const esp_err_t footer_err = footer_runtime::UpdateDisplayState();
    if (footer_err != ESP_OK && footer_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Initial footer update failed: %s", esp_err_to_name(footer_err));
    }
    // First-run users see the onboarding carousel; returning users go straight to the dashboard.
    const bool show_onboarding = !OnboardingViewed();
    const esp_err_t initial_err =
        show_onboarding ? ShowOnboardingScreen(display_service::RefreshMode::kFull)
                        : ShowHomeScreen(display_service::RefreshMode::kFull);
    if (initial_err != ESP_OK && initial_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Initial %s show failed: %s", show_onboarding ? "onboarding" : "home screen",
                 esp_err_to_name(initial_err));
    }
    s_startup_complete.store(true, std::memory_order_relaxed);
    // After the first screen is requested. This must not run during init: a
    // storage notify from that read re-enters settings, which takes the Todoist lock.
    todoist_service::LoadDiskAsync();
    // Wi-Fi is up but not associated yet, so the large internal hole still
    // exists. Take the TLS record buffer before a BA session splits it.
    gemini_service::ReserveTlsRecordBuffer();
    LogBootHeap("startup complete");
    s_boot_internal_free.store(
        static_cast<uint32_t>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        std::memory_order_relaxed);
}

}  // namespace app_shell
