#include "button_service.h"

#include <cstdint>

#include "button_gpio.h"
#include "esp_log.h"
#include "iot_button.h"
#include "waveshare_board_config.h"

namespace button_service {
namespace {

constexpr const char* kTag = "ButtonService";
// Time after a release before iot_button emits SINGLE_CLICK, and the gap allowed
// before a second press counts as a double-click. The second press must also be
// shorter than this. Other keys stay at 180 ms.
constexpr uint16_t kShortPressMs = 180;
// ACTION only. 300 ms is wide enough for a thumb double-click and still under the
// 500 ms hold that starts a recording. A single click therefore lands 300 ms after
// release, 120 ms later than the other keys.
constexpr uint16_t kActionShortPressMs = 300;
// Per-key hold thresholds, matching the reference firmware's NavigationSwitch:
//   - ACTION: 500ms, the hold-to-record latency. Well clear of the tap ceiling so a
//     normal click can never start a recording by accident.
//   - UP/DOWN: 350ms before hold-to-repeat scrolling kicks in.
//   - FN: 400 ms, the hold that opens the action wheel. Above the 180 ms click
//     and below BOOT's record hold.
constexpr uint16_t kActionLongPressMs = 500;
constexpr uint16_t kNavigationLongPressMs = 350;
// 400 ms: above the 180 ms click, below BOOT's 500 ms record hold. The action
// wheel appears when this hold is reached, while FN is still down. A shorter
// press stays a click and does nothing while the wheel is closed.
constexpr uint16_t kFunctionLongPressMs = 400;

struct ButtonContext {
    const char* label = nullptr;
    ButtonId id = ButtonId::kAction;
    gpio_num_t gpio = GPIO_NUM_NC;
    uint16_t long_press_ms = 0;
    uint16_t short_press_ms = kShortPressMs;
    button_handle_t handle = nullptr;
};

ButtonContext s_buttons[] = {
    {"ACTION", ButtonId::kAction, WAVESHARE_BUTTON_ACTION_PIN, kActionLongPressMs,
     kActionShortPressMs, nullptr},
    {"UP", ButtonId::kUp, WAVESHARE_BUTTON_UP_PIN, kNavigationLongPressMs, kShortPressMs,
     nullptr},
    {"FN", ButtonId::kFunction, WAVESHARE_BUTTON_FUNCTION_PIN, kFunctionLongPressMs,
     kShortPressMs, nullptr},
    {"DOWN", ButtonId::kDown, WAVESHARE_BUTTON_DOWN_PIN, kNavigationLongPressMs, kShortPressMs,
     nullptr},
};

bool s_initialized = false;
EventHandler s_event_handler = nullptr;
void* s_event_handler_context = nullptr;

const char* EventName(button_event_t event)
{
    switch (event) {
        case BUTTON_PRESS_DOWN:
            return "PRESS_DOWN";
        case BUTTON_PRESS_UP:
            return "PRESS_UP";
        case BUTTON_PRESS_REPEAT:
            return "PRESS_REPEAT";
        case BUTTON_SINGLE_CLICK:
            return "SINGLE_CLICK";
        case BUTTON_DOUBLE_CLICK:
            return "DOUBLE_CLICK";
        case BUTTON_LONG_PRESS_START:
            return "LONG_PRESS_START";
        case BUTTON_LONG_PRESS_UP:
            return "LONG_PRESS_UP";
        default:
            return iot_button_get_event_str(event);
    }
}

bool ToButtonEvent(button_event_t event, ButtonEvent* out_event)
{
    if (out_event == nullptr) {
        return false;
    }

    switch (event) {
        case BUTTON_PRESS_DOWN:
            *out_event = ButtonEvent::kPressDown;
            return true;
        case BUTTON_PRESS_UP:
            *out_event = ButtonEvent::kPressUp;
            return true;
        case BUTTON_PRESS_REPEAT:
            *out_event = ButtonEvent::kPressRepeat;
            return true;
        case BUTTON_SINGLE_CLICK:
            *out_event = ButtonEvent::kSingleClick;
            return true;
        case BUTTON_DOUBLE_CLICK:
            *out_event = ButtonEvent::kDoubleClick;
            return true;
        case BUTTON_LONG_PRESS_START:
            *out_event = ButtonEvent::kLongPressStart;
            return true;
        case BUTTON_LONG_PRESS_UP:
            *out_event = ButtonEvent::kLongPressUp;
            return true;
        default:
            return false;
    }
}

void ButtonEventCallback(void* button_handle, void* user_data)
{
    const auto* context = static_cast<const ButtonContext*>(user_data);
    const button_event_t event =
        iot_button_get_event(static_cast<button_handle_t>(button_handle));
    const uint32_t pressed_ms =
        iot_button_get_pressed_time(static_cast<button_handle_t>(button_handle));

    ESP_LOGI(kTag, "%s event=%s gpio=%d pressed_ms=%lu",
             context != nullptr ? context->label : "UNKNOWN",
             EventName(event),
             context != nullptr ? context->gpio : GPIO_NUM_NC,
             static_cast<unsigned long>(pressed_ms));

    ButtonEvent app_event = ButtonEvent::kPressDown;
    if (context != nullptr && s_event_handler != nullptr &&
        ToButtonEvent(event, &app_event)) {
        ButtonEventInfo event_info = {};
        event_info.button = context->id;
        event_info.event = app_event;
        event_info.pressed_ms = pressed_ms;
        s_event_handler(event_info, s_event_handler_context);
    }
}

esp_err_t RegisterEvent(ButtonContext* context, button_event_t event)
{
    if (context == nullptr || context->handle == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = iot_button_register_cb(context->handle, event, nullptr,
                                           ButtonEventCallback, context);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Register %s callback for %s failed: %s",
                 EventName(event), context->label, esp_err_to_name(err));
    }
    return err;
}

esp_err_t CreateButton(ButtonContext* context)
{
    if (context == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    button_config_t button_config = {};
    button_config.long_press_time = context->long_press_ms;
    button_config.short_press_time = context->short_press_ms;

    button_gpio_config_t gpio_config = {};
    gpio_config.gpio_num = context->gpio;
    gpio_config.active_level = 0;
    gpio_config.enable_power_save = false;
    gpio_config.disable_pull = false;

    esp_err_t err = iot_button_new_gpio_device(&button_config, &gpio_config,
                                               &context->handle);
    if (err != ESP_OK || context->handle == nullptr) {
        ESP_LOGE(kTag, "Create %s button on GPIO%d failed: %s",
                 context->label, context->gpio, esp_err_to_name(err));
        context->handle = nullptr;
        return err == ESP_OK ? ESP_FAIL : err;
    }

    ESP_LOGI(kTag, "Created %s button on GPIO%d short_press_ms=%u long_press_ms=%u",
             context->label, context->gpio, static_cast<unsigned>(context->short_press_ms),
             static_cast<unsigned>(context->long_press_ms));

    esp_err_t first_error = ESP_OK;
    const button_event_t events[] = {
        BUTTON_PRESS_DOWN,
        BUTTON_PRESS_UP,
        BUTTON_PRESS_REPEAT,
        BUTTON_SINGLE_CLICK,
        BUTTON_DOUBLE_CLICK,
        BUTTON_LONG_PRESS_START,
        BUTTON_LONG_PRESS_UP,
    };
    for (button_event_t event : events) {
        err = RegisterEvent(context, event);
        if (first_error == ESP_OK && err != ESP_OK) {
            first_error = err;
        }
    }

    return first_error;
}

}  // namespace

esp_err_t Init()
{
    if (s_initialized) {
        return ESP_OK;
    }

    esp_err_t first_error = ESP_OK;
    for (ButtonContext& button : s_buttons) {
        esp_err_t err = CreateButton(&button);
        if (first_error == ESP_OK && err != ESP_OK) {
            first_error = err;
        }
    }

    if (first_error != ESP_OK) {
        return first_error;
    }

    s_initialized = true;
    ESP_LOGI(kTag, "Button service initialized");
    return ESP_OK;
}

void SetEventHandler(EventHandler handler, void* context)
{
    s_event_handler = handler;
    s_event_handler_context = context;
}

esp_err_t Suspend()
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    const esp_err_t err = iot_button_stop();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Button polling suspend failed: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(kTag, "Button polling suspended");
    return ESP_OK;
}

esp_err_t Resume()
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    const esp_err_t err = iot_button_resume();
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Button polling resume failed; buttons are dead: %s",
                 esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(kTag, "Button polling resumed");
    return ESP_OK;
}

}  // namespace button_service
