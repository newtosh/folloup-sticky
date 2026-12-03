#ifndef ACTION_WHEEL_RUNTIME_H_
#define ACTION_WHEEL_RUNTIME_H_

#include "button_service.h"
#include "esp_err.h"
#include "esp_http_server.h"

namespace action_wheel_runtime {

enum class Slot : uint8_t {
    kRecord = 0,
    kTodos,
    kTodoist,
    kSummarize,
    kSettings,
    kHome,
    kNotes,
    kFollowUp,
    kSticky,
};

enum class ButtonKind : uint8_t {
    kPass = 0,
    kEat,
    kOpen,
    kClose,
    kJump,
    kRecord,
    kBack,
};

struct ButtonEffect {
    ButtonKind kind = ButtonKind::kPass;
    Slot slot = Slot::kHome;
};

void Init();
void RegisterPortalRoutes(httpd_handle_t server);
void ShowEditor();
void CloseAll();
ButtonEffect HandleButton(const button_service::ButtonEventInfo& event);

}  // namespace action_wheel_runtime

#endif  // ACTION_WHEEL_RUNTIME_H_
