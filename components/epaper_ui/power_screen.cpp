#include "epaper_ui/power_screen.h"

#include <algorithm>
#include <cmath>
#include <string_view>

#include "design_tokens.h"
#include "epaper_ui/font_renderer.h"

namespace epaper_ui {
namespace {

struct Canvas {
    PowerScreenPixelFn set_black;
    void* context;
    int width;
    int height;

    void Black(int x, int y) const
    {
        if (x >= 0 && y >= 0 && x < width && y < height) {
            set_black(x, y, context);
        }
    }
};

// Standard power glyph: an open ring with a vertical bar through the gap at the top.
void DrawPowerGlyph(const Canvas& canvas, int cx, int cy, int radius, int stroke)
{
    const double inner = radius - stroke;
    const double gap_half_angle = 0.62;  // radians either side of straight up
    for (int y = cy - radius; y <= cy + radius; ++y) {
        for (int x = cx - radius; x <= cx + radius; ++x) {
            const double dx = x - cx;
            const double dy = y - cy;
            const double d = std::sqrt(dx * dx + dy * dy);
            if (d > radius || d < inner) {
                continue;
            }
            const double angle_from_up = std::atan2(dx, -dy);
            if (std::fabs(angle_from_up) < gap_half_angle) {
                continue;
            }
            canvas.Black(x, y);
        }
    }
    const int bar_half = std::max(1, stroke / 2);
    const int bar_top = cy - radius - stroke / 2;
    const int bar_bottom = cy - radius / 6;
    for (int y = bar_top; y <= bar_bottom; ++y) {
        for (int x = cx - bar_half; x <= cx + bar_half; ++x) {
            canvas.Black(x, y);
        }
    }
}

void DrawCentered(const Canvas& canvas, int y, std::string_view text, design::TypographyRole role)
{
    const int width = MeasureText(role, text);
    const int x = std::max(0, (canvas.width - width) / 2);
    DrawText(
        [&canvas](int px, int py, uint8_t color) {
            if (color <= design::color::kGray2) {
                canvas.Black(px, py);
            }
        },
        x, y, text, design::color::kBlack, role);
}

}  // namespace

void DrawPowerScreen(PowerScreenPixelFn set_black,
                     void* context,
                     int portrait_width,
                     int portrait_height,
                     PowerScreenKind kind)
{
    if (set_black == nullptr) {
        return;
    }
    const Canvas canvas{set_black, context, portrait_width, portrait_height};

    std::string_view title = "Powered off";
    std::string_view line1 = "Press and hold the power";
    std::string_view line2 = "button to turn on.";
    switch (kind) {
        case PowerScreenKind::kPoweredOff:
            break;
        case PowerScreenKind::kUnplugToFinish:
            title = "Unplug to finish";
            line1 = "Unplug USB to turn off.";
            line2 = "Press any button to cancel.";
            break;
        case PowerScreenKind::kPowerOffFailed:
            title = "Couldn't turn off";
            line1 = "Hold the power button";
            line2 = "for 6 seconds.";
            break;
    }

    const auto title_role = design::TypographyRole::kHeadingH1;
    const auto body_role = design::TypographyRole::kBody;
    const int radius = 64;
    const int stroke = 12;
    const int title_h = LineHeight(title_role);
    const int body_h = LineHeight(body_role);
    const int glyph_gap = 56;
    const int title_gap = 28;
    const int line_gap = 6;
    const int block_h = 2 * radius + glyph_gap + title_h + title_gap + body_h + line_gap + body_h;
    const int top = std::max(0, (portrait_height - block_h) / 2);

    DrawPowerGlyph(canvas, portrait_width / 2, top + radius, radius, stroke);
    int y = top + 2 * radius + glyph_gap;
    DrawCentered(canvas, y, title, title_role);
    y += title_h + title_gap;
    DrawCentered(canvas, y, line1, body_role);
    y += body_h + line_gap;
    DrawCentered(canvas, y, line2, body_role);
}

}  // namespace epaper_ui
