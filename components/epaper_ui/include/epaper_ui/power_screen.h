#ifndef EPAPER_UI_POWER_SCREEN_H_
#define EPAPER_UI_POWER_SCREEN_H_

#include <cstdint>

namespace epaper_ui {

// Full-screen terminal states drawn just before (or instead of) the PMIC cutting power, so
// "off" never looks like the lock screen or a sleeping display.
enum class PowerScreenKind : uint8_t {
    kPoweredOff,      // battery: shown, then the rails drop
    kUnplugToFinish,  // USB present: board waits for VBUS to go away, then powers off
    kPowerOffFailed,  // PMIC ignored every power-off write
};

// Draws onto a white portrait canvas. set_black(x, y) marks a portrait pixel black.
using PowerScreenPixelFn = void (*)(int x, int y, void* context);
void DrawPowerScreen(PowerScreenPixelFn set_black,
                     void* context,
                     int portrait_width,
                     int portrait_height,
                     PowerScreenKind kind);

}  // namespace epaper_ui

#endif  // EPAPER_UI_POWER_SCREEN_H_
