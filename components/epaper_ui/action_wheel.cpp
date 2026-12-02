#include "epaper_ui/action_wheel.h"

#include "design_tokens.h"
#include "epaper_ui/font_renderer.h"
#include "render_utils.h"

namespace epaper_ui {
namespace {

constexpr int kOrbit = 160;
constexpr int kSatRadius = 52;
constexpr int kHubRadius = 92;
constexpr int kCenterY = kActionWheelBoxY + 236;
constexpr int kIconPx = 46;
constexpr int kBorderPx = 2;
// Highlight grows the disk by 4px. The hint starts 32px below the lowest disk.
constexpr int kHintGap = 32;
constexpr int kLowestDisk = kCenterY + kOrbit + kSatRadius + 4;
constexpr int kHintY = kLowestDisk + kHintGap;

static_assert(kCenterY - kOrbit - kSatRadius - 4 >= kActionWheelBoxY + 6);
static_assert(kOrbit >= kHubRadius + kSatRadius + 4 + 8);
static_assert(kHintY + 64 < kActionWheelBoxY + kActionWheelBoxH);

void FillDisk(uint8_t* framebuffer,
              int raw_width,
              int raw_height,
              int portrait_width,
              int portrait_height,
              int cx,
              int cy,
              int radius,
              uint8_t tone)
{
    const int r2 = radius * radius;
    for (int dy = -radius; dy <= radius; ++dy) {
        for (int dx = -radius; dx <= radius; ++dx) {
            if (dx * dx + dy * dy > r2) {
                continue;
            }
            DrawPortraitPixel(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                              cx + dx, cy + dy, ShouldDrawBlackForTone(cx + dx, cy + dy, tone));
        }
    }
}

void DrawCentered(uint8_t* framebuffer,
                  int raw_width,
                  int raw_height,
                  int portrait_width,
                  int portrait_height,
                  int cx,
                  int y,
                  const char* text,
                  design::TypographyRole role,
                  uint8_t tone)
{
    if (text == nullptr) {
        return;
    }
    const int width = MeasureText(role, text);
    DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                       cx - width / 2, y, text, role, tone);
}

void DrawWheel(uint8_t* framebuffer,
               int raw_width,
               int raw_height,
               int portrait_width,
               int portrait_height,
               const ActionWheelView& wheel)
{
    const UiRect box{kActionWheelBoxX, kActionWheelBoxY, kActionWheelBoxW, kActionWheelBoxH};
    FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height, box,
                     design::color::kWhite);
    DrawPortraitBorder(framebuffer, raw_width, raw_height, portrait_width, portrait_height, box,
                       kBorderPx, design::color::kBlack);
    const int cx = kActionWheelBoxX + kActionWheelBoxW / 2;
    const int count = wheel.count < 0 ? 0 : (wheel.count > 8 ? 8 : wheel.count);
    int lowest = kCenterY;
    // Bhaskara I sine, degrees, scaled by 1024. Off by about one pixel at r=160.
    auto sin1024 = [](int degrees) {
        int d = ((degrees % 360) + 360) % 360;
        int sign = 1;
        if (d >= 180) {
            sign = -1;
            d -= 180;
        }
        const int prod = d * (180 - d);
        const int den = 40500 - prod;
        if (den == 0) {
            return 0;
        }
        return sign * (1024 * 4 * prod) / den;
    };
    for (int i = 0; i < count; ++i) {
        const int deg = count == 0 ? -90 : (i * 360) / count - 90;
        const int x = cx + (kOrbit * sin1024(deg + 90)) / 1024;
        const int y = kCenterY + (kOrbit * sin1024(deg)) / 1024;
        const bool on = i == wheel.highlight;
        const int radius = kSatRadius + (on ? 4 : 0);
        if (y + radius > lowest) {
            lowest = y + radius;
        }
        if (on) {
            FillDisk(framebuffer, raw_width, raw_height, portrait_width, portrait_height, x, y,
                     radius, design::color::kBlack);
        } else {
            FillDisk(framebuffer, raw_width, raw_height, portrait_width, portrait_height, x, y,
                     radius, design::color::kBlack);
            FillDisk(framebuffer, raw_width, raw_height, portrait_width, portrait_height, x, y,
                     radius - kBorderPx, design::color::kWhite);
        }
        const EmbeddedImageAsset* icon = wheel.slots[i].icon;
        if (icon != nullptr) {
            const UiRect dest{x - kIconPx / 2, y - kIconPx / 2, kIconPx, kIconPx};
            DrawScaledPortraitMonoAsset(framebuffer, raw_width, raw_height, portrait_width,
                                        portrait_height, dest, icon,
                                        on ? design::color::kWhite : design::color::kBlack);
        }
    }
    FillDisk(framebuffer, raw_width, raw_height, portrait_width, portrait_height, cx, kCenterY,
             kHubRadius, design::color::kBlack);
    FillDisk(framebuffer, raw_width, raw_height, portrait_width, portrait_height, cx, kCenterY,
             kHubRadius - kBorderPx, design::color::kWhite);
    if (count > 0) {
        const int index = wheel.highlight >= 0 && wheel.highlight < count ? wheel.highlight : 0;
        DrawCentered(framebuffer, raw_width, raw_height, portrait_width, portrait_height, cx,
                     kCenterY - 26, wheel.slots[index].name, design::TypographyRole::kLabelSmallBold,
                     design::color::kBlack);
        DrawCentered(framebuffer, raw_width, raw_height, portrait_width, portrait_height, cx,
                     kCenterY + 2, wheel.slots[index].detail, design::TypographyRole::kBody,
                     design::color::kBlack);
    }
    const int hint_y = lowest + kHintGap;
    DrawCentered(framebuffer, raw_width, raw_height, portrait_width, portrait_height, cx, hint_y,
                 "Up/Down move. BOOT jumps.", design::TypographyRole::kBody, design::color::kBlack);
    DrawCentered(framebuffer, raw_width, raw_height, portrait_width, portrait_height, cx,
                 hint_y + LineHeight(design::TypographyRole::kBody), "Center closes.",
                 design::TypographyRole::kBody, design::color::kBlack);
}

void DrawEditor(uint8_t* framebuffer,
                int raw_width,
                int raw_height,
                int portrait_width,
                int portrait_height,
                const ActionWheelEditorView& editor)
{
    const UiRect body{0, 44, portrait_width, 682};
    FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height, body,
                     design::color::kWhite);
    DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height, 16, 52,
                       "Action wheel", design::TypographyRole::kHeadingH1, design::color::kBlack);
    DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height, 16, 104,
                       "Hold center, then release, to open.", design::TypographyRole::kBody,
                       design::color::kBlack);
    DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height, 16, 132,
                       "BOOT selects. Double-click goes back.", design::TypographyRole::kBody,
                       design::color::kBlack);
    const int count = editor.count < 0 ? 0 : (editor.count > 12 ? 12 : editor.count);
    int y = 168;
    for (int i = 0; i < count; ++i) {
        const bool on = i == editor.focus;
        if (on) {
            const UiRect row{16, y, portrait_width - 32, 40};
            FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                             row, design::color::kBlack);
        }
        int text_x = 24;
        const EmbeddedImageAsset* icon = editor.rows[i].icon;
        if (icon != nullptr) {
            DrawPortraitMonoAsset(framebuffer, raw_width, raw_height, portrait_width,
                                  portrait_height, 24, y + (40 - icon->height) / 2, icon,
                                  on ? design::color::kWhite : design::color::kBlack);
            text_x = 24 + icon->width + 10;
        }
        DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                           text_x, y + 8, editor.rows[i].name,
                           design::TypographyRole::kLabelSmallBold,
                           on ? design::color::kWhite : design::color::kBlack);
        if (!on) {
            for (int x = 16; x < portrait_width - 16; ++x) {
                DrawPortraitPixel(framebuffer, raw_width, raw_height, portrait_width,
                                  portrait_height, x, y + 39, true);
            }
        }
        y += 42;
    }
}

}  // namespace

void DrawActionWheel(uint8_t* framebuffer,
                     int raw_width,
                     int raw_height,
                     int portrait_width,
                     int portrait_height,
                     const ActionWheelView& wheel,
                     const ActionWheelEditorView& editor)
{
    if (framebuffer == nullptr) {
        return;
    }
    if (editor.open) {
        DrawEditor(framebuffer, raw_width, raw_height, portrait_width, portrait_height, editor);
        return;
    }
    if (wheel.open) {
        DrawWheel(framebuffer, raw_width, raw_height, portrait_width, portrait_height, wheel);
    }
}

}  // namespace epaper_ui
