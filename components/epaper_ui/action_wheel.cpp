#include "epaper_ui/action_wheel.h"

#include <cstdio>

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
constexpr int kAscent = 22;
// Fixed em-box tops. Baselines are top + ascent: title 332, detail 360,
// hint 606 and 634. Not derived from the highlighted disk.
constexpr int kTitleTop = 310;
constexpr int kDetailTop = 338;
constexpr int kHintTop = 584;
constexpr int kHint2Top = 612;
constexpr int kTextBoxX = 160;
constexpr int kTextBoxY = 310;
constexpr int kTextBoxW = 160;
constexpr int kTextBoxH = 56;

static_assert(kTitleTop + kAscent == 332);
static_assert(kDetailTop + kAscent == 360);
static_assert(kHintTop + kAscent == 606);
static_assert(kHint2Top + kAscent == 634);
static_assert(kTitleTop == kTextBoxY);
static_assert(kDetailTop + 28 <= kTextBoxY + kTextBoxH);
static_assert(kCenterY - kOrbit - kSatRadius - 4 >= kActionWheelBoxY + 6);
static_assert(kOrbit >= kHubRadius + kSatRadius + 4 + 8);
static_assert(kHint2Top + 28 < kActionWheelBoxY + kActionWheelBoxH);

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
    // Bhaskara I sine, degrees, scaled by 1024. Off by about one pixel at r=160.
    // A highlight move still redraws this whole overlay onto a fresh underlay.
    // Every circle, icon, and both hint lines are at fixed pixels, so the panel
    // diff is only the old satellite, the new satellite, and the center text box
    // {160, 310, 160, 56}.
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
                     kTitleTop, wheel.slots[index].name, design::TypographyRole::kLabelSmallBold,
                     design::color::kBlack);
        DrawCentered(framebuffer, raw_width, raw_height, portrait_width, portrait_height, cx,
                     kDetailTop, wheel.slots[index].detail, design::TypographyRole::kBody,
                     design::color::kBlack);
    }
    DrawCentered(framebuffer, raw_width, raw_height, portrait_width, portrait_height, cx, kHintTop,
                 "Up/Down move. BOOT jumps.", design::TypographyRole::kBody, design::color::kBlack);
    DrawCentered(framebuffer, raw_width, raw_height, portrait_width, portrait_height, cx, kHint2Top,
                 "Center closes.", design::TypographyRole::kBody, design::color::kBlack);
}

// Phosphor caret-up-down, Regular, U+E140, 22x22 1-bit. White when drawn on a
// black row. Source and MIT credit: NOTICE.
constexpr int kCaretPx = 22;
constexpr uint8_t kCaretData[] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x30, 0x00, 0x00, 0x78, 0x00, 0x00, 0xCC, 0x00, 0x01,
    0x86, 0x00, 0x03, 0x03, 0x00, 0x02, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x01, 0x00, 0x03, 0x03, 0x00,
    0x01, 0x86, 0x00, 0x00, 0xCC, 0x00, 0x00, 0x78, 0x00, 0x00, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00,
};
const EmbeddedImageAsset kCaretUpDown = {kCaretData, kCaretPx, kCaretPx, 3, ImageFormat::kMono1};

constexpr int kRowY0 = 176;
constexpr int kRowH = 48;
constexpr int kRowTextBase = 32;

int RowTop(int index)
{
    return kRowY0 + index * kRowH;
}

void DrawEditorRow(uint8_t* framebuffer,
                   int raw_width,
                   int raw_height,
                   int portrait_width,
                   int portrait_height,
                   int index,
                   const char* label,
                   const EmbeddedImageAsset* icon,
                   bool focused,
                   bool grabbed,
                   bool disabled)
{
    const int x = 16;
    const int y = RowTop(index);
    const int w = portrait_width - 32;
    const int h = kRowH - 4;
    const bool filled = focused || grabbed;
    if (filled) {
        const UiRect row{x, y, w, h};
        FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height, row,
                         design::color::kBlack);
    } else {
        for (int px = x; px < x + w; ++px) {
            DrawPortraitPixel(framebuffer, raw_width, raw_height, portrait_width, portrait_height, px,
                              y + h, true);
        }
    }
    const uint8_t ink = filled ? design::color::kWhite : design::color::kBlack;
    const uint8_t tone = disabled ? design::color::kGrayDark : ink;
    int text_x = x + 16;
    if (icon != nullptr) {
        DrawPortraitMonoAsset(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                              text_x, y + (h - icon->height) / 2, icon, tone);
        text_x += icon->width + 12;
    }
    if (label != nullptr) {
        DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height, text_x,
                           y + kRowTextBase - kAscent, label, design::TypographyRole::kLabelSmallBold,
                           tone);
    }
    if (grabbed) {
        const int caret_x = x + w - 12 - kCaretPx;
        const int move_w = MeasureText(design::TypographyRole::kBody, "MOVE");
        DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                           caret_x - 8 - move_w, y + kRowTextBase - kAscent, "MOVE",
                           design::TypographyRole::kBody, design::color::kWhite);
        DrawPortraitMonoAsset(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                              caret_x, y + kRowTextBase - kCaretPx + 2, &kCaretUpDown,
                              design::color::kWhite);
    }
}

void DrawRowMenu(uint8_t* framebuffer,
                 int raw_width,
                 int raw_height,
                 int portrait_width,
                 int portrait_height,
                 int row_index,
                 int menu_index)
{
    static constexpr const char* kItems[] = {"Move", "Remove", "Cancel"};
    const int x = 176;
    const int y = RowTop(row_index);
    const int w = portrait_width - 32 - x + 16;
    const int item_h = 40;
    const UiRect box{x, y, w, item_h * 3 + 4};
    FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height, box,
                     design::color::kWhite);
    DrawPortraitBorder(framebuffer, raw_width, raw_height, portrait_width, portrait_height, box, 2,
                       design::color::kBlack);
    for (int i = 0; i < 3; ++i) {
        const int iy = y + 2 + i * item_h;
        if (i == menu_index) {
            const UiRect item{x + 4, iy, w - 8, item_h - 4};
            FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                             item, design::color::kBlack);
        }
        DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height, x + 16,
                           iy + 8, kItems[i], design::TypographyRole::kLabelSmallBold,
                           i == menu_index ? design::color::kWhite : design::color::kBlack);
    }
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
    const char* title = editor.mode == ActionWheelEditorMode::kPicker ? "Add slot" : "Action wheel";
    DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height, 16, 52,
                       title, design::TypographyRole::kHeadingH1, design::color::kBlack);
    if (editor.hint1 != nullptr) {
        DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height, 16,
                           104, editor.hint1, design::TypographyRole::kBody, design::color::kBlack);
    }
    if (editor.hint2 != nullptr) {
        DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height, 16,
                           132, editor.hint2, design::TypographyRole::kBody, design::color::kBlack);
    }

    if (editor.mode == ActionWheelEditorMode::kPicker) {
        const int count = editor.picker_count < 0 ? 0 : (editor.picker_count > 9 ? 9 : editor.picker_count);
        for (int i = 0; i < count; ++i) {
            DrawEditorRow(framebuffer, raw_width, raw_height, portrait_width, portrait_height, i,
                          editor.picker[i].name, editor.picker[i].icon, i == editor.picker_focus,
                          false, false);
        }
        return;
    }

    const int count = editor.count < 0 ? 0 : (editor.count > 9 ? 9 : editor.count);
    for (int i = 0; i < count; ++i) {
        const bool add = i + 1 == count;
        const bool grabbed = editor.mode == ActionWheelEditorMode::kMoving && i == editor.focus;
        const bool focused = !grabbed && i == editor.focus;
        DrawEditorRow(framebuffer, raw_width, raw_height, portrait_width, portrait_height, i,
                      editor.rows[i].name, editor.rows[i].icon, focused, grabbed,
                      add && !editor.add_enabled);
    }
    if (editor.mode == ActionWheelEditorMode::kMenu) {
        DrawRowMenu(framebuffer, raw_width, raw_height, portrait_width, portrait_height, editor.focus,
                    editor.menu_index);
    }
    if (editor.mode == ActionWheelEditorMode::kConfirm) {
        const UiRect card{32, 612, portrait_width - 64, 100};
        FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height, card,
                         design::color::kWhite);
        DrawPortraitBorder(framebuffer, raw_width, raw_height, portrait_width, portrait_height, card,
                           2, design::color::kBlack);
        const char* name = editor.focus >= 0 && editor.focus < count ? editor.rows[editor.focus].name
                                                                      : "";
        char question[48] = "Remove?";
        if (name != nullptr && name[0] != '\0') {
            std::snprintf(question, sizeof(question), "Remove %s?", name);
        }
        DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height, 48,
                           628, question, design::TypographyRole::kLabelSmallBold,
                           design::color::kBlack);
        const UiRect remove_btn{48, 668, 152, 36};
        const UiRect back_btn{216, 668, 152, 36};
        if (editor.confirm_index == 0) {
            FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                             remove_btn, design::color::kBlack);
        } else {
            DrawPortraitBorder(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                               remove_btn, 2, design::color::kBlack);
        }
        if (editor.confirm_index == 1) {
            FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                             back_btn, design::color::kBlack);
        } else {
            DrawPortraitBorder(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                               back_btn, 2, design::color::kBlack);
        }
        DrawCentered(framebuffer, raw_width, raw_height, portrait_width, portrait_height, 124, 674,
                     "Remove", design::TypographyRole::kBody,
                     editor.confirm_index == 0 ? design::color::kWhite : design::color::kBlack);
        DrawCentered(framebuffer, raw_width, raw_height, portrait_width, portrait_height, 292, 674,
                     "Back", design::TypographyRole::kBody,
                     editor.confirm_index == 1 ? design::color::kWhite : design::color::kBlack);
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
