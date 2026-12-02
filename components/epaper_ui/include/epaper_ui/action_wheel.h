#ifndef EPAPER_UI_ACTION_WHEEL_H_
#define EPAPER_UI_ACTION_WHEEL_H_

#include <cstdint>

#include "asset_types.h"

namespace epaper_ui {

// One fixed portrait rectangle. The SSD1677 cannot drive a sub-window, so the
// panel still does a whole-screen partial; only pixels inside this box change
// while the wheel is open, moved, or dismissed.
inline constexpr int kActionWheelBoxX = 40;
inline constexpr int kActionWheelBoxY = 176;
inline constexpr int kActionWheelBoxW = 400;
inline constexpr int kActionWheelBoxH = 520;

struct WheelSlotView {
    const EmbeddedImageAsset* icon = nullptr;
    const char* name = "";
    const char* detail = "";
};

struct ActionWheelView {
    bool open = false;
    int highlight = 0;
    int count = 0;
    WheelSlotView slots[8] = {};
};

struct ActionWheelEditorView {
    bool open = false;
    int focus = 0;
    int count = 0;
    bool action[12] = {};
    WheelSlotView rows[12] = {};
};

void DrawActionWheel(uint8_t* framebuffer,
                     int raw_width,
                     int raw_height,
                     int portrait_width,
                     int portrait_height,
                     const ActionWheelView& wheel,
                     const ActionWheelEditorView& editor);

}  // namespace epaper_ui

#endif  // EPAPER_UI_ACTION_WHEEL_H_
