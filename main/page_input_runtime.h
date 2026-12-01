#ifndef PAGE_INPUT_RUNTIME_H_
#define PAGE_INPUT_RUNTIME_H_

#include "app_interaction_target.h"
#include "app_interaction_result.h"
#include "button_service.h"
#include "display_service.h"
#include "footer_runtime.h"
#include "page_action_result.h"

namespace page_input_runtime {

struct FocusMoveResult {
    bool handled = false;
    app_interaction::InputResult interaction_result = {};
};

struct ButtonResult {
    bool handled = false;
    app_interaction::InputResult interaction_result = {};
    footer_runtime::FooterFocusItem footer_item = footer_runtime::FooterFocusItem::kNone;
    // A back chevron was activated: go up one level (app_shell, same as ACTION double-click).
    bool navigate_back = false;
};

footer_runtime::ProjectionState BuildFooterProjectionForScreen(display_service::ScreenId screen);
void ResetFocusForScreen(display_service::ScreenId screen);

FocusMoveResult MoveFocusForCurrentScreen(int delta, bool page_jump = false);
ButtonResult HandleButtonEventForCurrentScreen(const button_service::ButtonEventInfo& event);

// Back one level inside the current page: leave an entered list / card / scroll container /
// network list (the same state the DOWN-hold gesture exits). Repaints the page itself.
// Returns true if something was exited; false when the page is already at its top level.
bool ExitActiveControlForCurrentScreen();

}  // namespace page_input_runtime

#endif  // PAGE_INPUT_RUNTIME_H_
