#ifndef SUMMARIZE_PAGE_RUNTIME_H_
#define SUMMARIZE_PAGE_RUNTIME_H_

#include "app_interaction_target.h"
#include "display_service.h"
#include "esp_err.h"
#include "footer_runtime.h"
#include "gemini_service.h"
#include "page_action_result.h"
#include "summarize_page_interactions.h"
#include "summary_service.h"

#include <string>

namespace summarize_page_runtime {

esp_err_t UpdateDisplayState();
esp_err_t UpdateDisplayStateAndRequestRefresh(
    display_service::RefreshMode refresh_mode = display_service::RefreshMode::kPartial);
esp_err_t UpdateDisplayStateAndRequestRefresh(
    const display_service::RefreshRequest& refresh_request);

page_actions::FocusMoveOutcome MoveFocus(int delta);
summarize_page_interactions::ActivateResult ActivateFocusedItem();

footer_runtime::ProjectionState BuildFooterProjectionState();
page_actions::FocusUpdateOutcome FocusFooterItem(footer_runtime::FooterFocusItem item);
void ResetFocus();

// Load the current summary snapshot from the service and refresh (call on page entry).
esp_err_t SyncFromService(bool request_refresh_if_active);
// Adopt a summary snapshot delivered by an event (avoids re-entering the service's lock) and
// refresh if the page is active. app_shell calls this from the summary event handler.
esp_err_t OnSummarySnapshot(const summary_service::Snapshot& snapshot, bool request_refresh);

// Activation effects invoked from the page-input callbacks.
void ToggleSegment();
void EnterScroll();
void RequestNotesSummary();
void RequestTodosSummary();
// app_shell forwards Gemini events: a summary waiting on the key check starts when Gemini is
// ready, or the failure is shown.
void OnGeminiStateChanged(const gemini_service::Snapshot& gemini);
// Short, user-facing reasons (toasts and the page's hint line).
const char* GeminiProblemText(const gemini_service::Snapshot& gemini,
                              const gemini_service::LastFailure& failure);
std::string SummaryFailureText(const summary_service::RequestSnapshot& request);
// Leave an entered segment/scroll control (DOWN double-click). Returns true if one was active.
bool ExitActiveControl();

}  // namespace summarize_page_runtime

#endif  // SUMMARIZE_PAGE_RUNTIME_H_
