#include "epaper_ui/settings_page.h"

#include <algorithm>
#include <string_view>

#include "design_tokens.h"
#include "epaper_ui/button.h"
#include "epaper_ui/menu_toggle.h"
#include "epaper_ui/page_title.h"
#include "project_assets.h"
#include "render_utils.h"

namespace epaper_ui {
namespace {

constexpr auto kSectionRole = design::TypographyRole::kHeadingH2;
constexpr auto kRowLabelRole = design::TypographyRole::kLabelLargeBlack;
constexpr auto kRowValueRole = design::TypographyRole::kLabelMedium;
constexpr auto kNoteRole = design::TypographyRole::kLabelSmall;
constexpr int kSideInset = design::spacing::k16;
constexpr int kTopGap = design::spacing::k16;
constexpr int kTitleBottomGap = design::spacing::k16;
constexpr int kRowHeight = 60;
constexpr int kRowPadding = design::spacing::k12;
constexpr int kChevronSize = 36;
constexpr int kPillHeight = 32;
constexpr int kSdStatusBlockHeight = 60;

struct Canvas {
    uint8_t* framebuffer;
    int raw_width;
    int raw_height;
    int portrait_width;
    int portrait_height;

    void Fill(const UiRect& rect, uint8_t tone) const
    {
        FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height, rect,
                         tone);
    }

    void Text(int x, int y, std::string_view text, design::TypographyRole role,
              uint8_t tone) const
    {
        DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height, x,
                           y, text, role, tone);
    }
};

// Shortens `text` with a trailing "..." until it fits `max_width` (values such as long SSIDs).
std::string_view FitText(std::string_view text, int max_width, char* scratch, size_t scratch_size)
{
    if (max_width <= 0 || MeasureText(kRowValueRole, text) <= max_width) {
        return text;
    }
    size_t keep = std::min(text.size(), scratch_size - 4);
    while (keep > 0) {
        std::copy_n(text.data(), keep, scratch);
        std::copy_n("...", 3, scratch + keep);
        const std::string_view candidate(scratch, keep + 3);
        if (MeasureText(kRowValueRole, candidate) <= max_width) {
            return candidate;
        }
        --keep;
    }
    return {};
}

int DrawHeader(const Canvas& canvas, int y, const SettingsEntryState& entry)
{
    y += design::spacing::k8;
    canvas.Text(kSideInset, y, entry.label, kSectionRole, design::color::kBlack);
    return y + LineHeight(kSectionRole) + design::spacing::k4;
}

int DrawRow(const Canvas& canvas, int y, const SettingsEntryState& entry)
{
    const int width = std::max(0, canvas.portrait_width - (2 * kSideInset));
    const UiRect rect = {kSideInset, y, width, kRowHeight};
    const uint8_t fg = entry.selected ? design::color::kWhite : design::color::kBlack;
    if (entry.selected) {
        canvas.Fill(rect, design::color::kBlack);
    }
    canvas.Text(kSideInset + kRowPadding, y + (kRowHeight - LineHeight(kRowLabelRole)) / 2,
                entry.label, kRowLabelRole, fg);

    int right = kSideInset + width - design::spacing::k8;
    if (entry.chevron) {
        DrawPortraitMonoAsset(canvas.framebuffer, canvas.raw_width, canvas.raw_height,
                              canvas.portrait_width, canvas.portrait_height, right - kChevronSize,
                              y + (kRowHeight - kChevronSize) / 2,
                              project_assets::GetIcon(EmbeddedIconId::kChevronRight), fg);
        right -= kChevronSize + design::spacing::k4;
    }

    const std::string_view raw_value(entry.value);
    if (!raw_value.empty()) {
        const int label_right = kSideInset + kRowPadding + MeasureText(kRowLabelRole, entry.label);
        const int max_value_width = right - label_right - design::spacing::k16 -
                                    (entry.disabled ? design::spacing::k16 : 0);
        char scratch[kSettingsValueMaxLength + 4] = {};
        const std::string_view value =
            FitText(raw_value, max_value_width, scratch, sizeof(scratch));
        const int value_width = MeasureText(kRowValueRole, value);
        if (entry.disabled && !entry.selected) {
            // "future" pill: hatched (status-bar tone) fill, like disabled chrome elsewhere.
            canvas.Fill({right - value_width - design::spacing::k16, y + (kRowHeight - kPillHeight) / 2,
                         value_width + design::spacing::k16, kPillHeight},
                        design::status_bar::kBackgroundColor);
        }
        canvas.Text(right - value_width - (entry.disabled ? design::spacing::k8 : design::spacing::k4),
                    y + (kRowHeight - LineHeight(kRowValueRole)) / 2, value, kRowValueRole, fg);
    }
    if (!entry.selected) {
        canvas.Fill({kSideInset, y + kRowHeight - 1, width, 1}, design::color::kBlack);
    }
    return y + kRowHeight;
}

int DrawToggle(const Canvas& canvas, int y, const SettingsEntryState& entry)
{
    MenuToggleStyle style = {};
    style.width = std::max(0, canvas.portrait_width - (2 * kSideInset));
    style.horizontal_padding = kRowPadding;
    MenuToggleState state = {};
    state.label_text = entry.label;
    if (entry.selected) {
        state.toggle_state = entry.toggle_on ? ToggleVisualState::kFocusOn : ToggleVisualState::kFocusOff;
    } else {
        state.toggle_state = entry.toggle_on ? ToggleVisualState::kOn : ToggleVisualState::kOff;
    }
    DrawMenuToggle(canvas.framebuffer, canvas.raw_width, canvas.raw_height, canvas.portrait_width,
                   canvas.portrait_height, kSideInset, y, state, style);
    return MenuToggleBounds(kSideInset, y, style).bottom();
}

int DrawNote(const Canvas& canvas, int y, const SettingsEntryState& entry)
{
    canvas.Text(kSideInset + kRowPadding, y + 6, entry.label, kNoteRole, design::color::kBlack);
    return y + LineHeight(kNoteRole) + kRowPadding;
}

int DrawButtonEntry(const Canvas& canvas, int y, const SettingsEntryState& entry)
{
    ButtonStyle style = {};
    style.width = std::max(0, canvas.portrait_width - (2 * kSideInset));
    const ButtonState state = {.label_text = entry.label, .selected = entry.selected};
    y += design::spacing::k8;
    DrawButton(canvas.framebuffer, canvas.raw_width, canvas.raw_height, canvas.portrait_width,
               canvas.portrait_height, kSideInset, y, state, style);
    return y + style.height + design::spacing::k4;
}

// Approved landing geometry, portrait 480x800. The icon square is the same
// pixels in the outline, filled, and expanded states, so a partial refresh
// of the open box does not redraw the glyph.
constexpr int kInfoX = 28;
constexpr int kInfoY = 610;
constexpr int kInfoSize = 32;
constexpr int kBoxX = 16;
constexpr int kBoxY = 579;
constexpr int kBoxRight = 464;
constexpr int kBoxBottom = 675;  // exclusive; border ink ends at y 674
constexpr int kBodyLine = 28;
constexpr int kInfoPitch = 26;

void FillDisk(const Canvas& canvas, int cx, int cy, int radius, uint8_t tone, int inner)
{
    const int outer = radius * radius;
    const int hole = inner > 0 ? inner * inner : -1;
    for (int dy = -radius; dy <= radius; ++dy) {
        for (int dx = -radius; dx <= radius; ++dx) {
            const int distance = dx * dx + dy * dy;
            if (distance > outer || (hole >= 0 && distance < hole)) {
                continue;
            }
            canvas.Fill({cx + dx, cy + dy, 1, 1}, tone);
        }
    }
}

void DrawInfoIcon(const Canvas& canvas, int x, int y, bool selected)
{
    const int cx = x + (kInfoSize / 2);
    const int cy = y + (kInfoSize / 2);
    const int radius = (kInfoSize / 2) - 1;
    if (selected) {
        FillDisk(canvas, cx, cy, radius, design::color::kBlack, 0);
    } else {
        FillDisk(canvas, cx, cy, radius, design::color::kBlack, radius - 2);
    }
    const uint8_t ink = selected ? design::color::kWhite : design::color::kBlack;
    canvas.Fill({cx - 2, y + 7, 4, 4}, ink);
    canvas.Fill({cx - 2, y + 14, 4, 11}, ink);
}

int VersionY()
{
    // 22px ink ends on y 698, which is 28px above the footer line at 726.
    return (kBoxBottom - 1) + kBodyLine - LineHeight(design::TypographyRole::kLabelSmall) + 2;
}

void DrawInfoBox(const Canvas& canvas)
{
    const auto key_role = design::TypographyRole::kLabelSmallBold;
    const auto action_role = design::TypographyRole::kLabelSmall;
    const char* keys[] = {"Up/Down", "BOOT", "Double-click"};
    const char* actions[] = {"Move", "Open", "Back / Home"};
    const int width = kBoxRight - kBoxX;
    const int height = kBoxBottom - kBoxY;
    canvas.Fill({kBoxX, kBoxY, width, height}, design::color::kBlack);
    canvas.Fill({kBoxX + 2, kBoxY + 2, width - 4, height - 4}, design::color::kWhite);

    int key_w = 0;
    for (const char* key : keys) {
        key_w = std::max(key_w, MeasureText(key_role, key));
    }
    const int key_x = kInfoX + kInfoSize + 12;
    const int action_x = key_x + key_w + 12;
    // 26px pitch, centered on the fixed icon. The 22px font stays inside the box.
    const int icon_center = kInfoY + (kInfoSize / 2);
    int y = icon_center - kInfoPitch - (LineHeight(key_role) / 2);
    for (int i = 0; i < 3; ++i) {
        canvas.Text(key_x, y, keys[i], key_role, design::color::kBlack);
        canvas.Text(action_x, y, actions[i], action_role, design::color::kBlack);
        y += kInfoPitch;
    }
}

int DrawStorage(const Canvas& canvas, int y, const SdStatusState& storage)
{
    SdStatusStyle style = {};
    style.max_width = std::max(0, canvas.portrait_width - (2 * kSideInset));
    DrawSdStatus(canvas.framebuffer, canvas.raw_width, canvas.raw_height, canvas.portrait_width,
                 canvas.portrait_height, kSideInset, y + design::spacing::k4, storage, style);
    return y + kSdStatusBlockHeight;
}

}  // namespace

void DrawSettingsPage(uint8_t* framebuffer,
                      int raw_width,
                      int raw_height,
                      int portrait_width,
                      int portrait_height,
                      const SettingsPageState& state,
                      const StatusBarState& status_bar_state,
                      const GlobalFooterState& footer_state)
{
    if (framebuffer == nullptr) {
        return;
    }

    const Canvas canvas = {framebuffer, raw_width, raw_height, portrait_width, portrait_height};
    canvas.Fill({0, 0, portrait_width, portrait_height}, design::color::kWhite);
    DrawStatusBar(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                  status_bar_state);

    const int footer_top = design::FooterTop(portrait_height);
    int content_bottom = footer_top - design::spacing::k8;
    if (state.show_info) {
        content_bottom = kInfoY - design::spacing::k8;
    } else if (!state.footer_hint.empty()) {
        canvas.Text(kSideInset, footer_top - kBodyLine, state.footer_hint, kNoteRole,
                    design::color::kBlack);
        content_bottom = footer_top - kBodyLine - design::spacing::k8;
    }

    int y = DrawPageTitle(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                          kSideInset, StatusBarHeight() + kTopGap, state.title_text,
                          state.show_back, state.back_selected) +
            kTitleBottomGap;

    const int count = std::clamp(state.entry_count, 0, kSettingsMaxEntries);
    for (int index = 0; index < count; ++index) {
        const SettingsEntryState& entry = state.entries[static_cast<size_t>(index)];
        const int block = entry.kind == SettingsEntryKind::kHeader ||
                                  entry.kind == SettingsEntryKind::kNote
                              ? LineHeight(kNoteRole) + design::spacing::k8
                              : kRowHeight;
        if (y + block > content_bottom) {
            break;
        }
        switch (entry.kind) {
            case SettingsEntryKind::kHeader:
                y = DrawHeader(canvas, y, entry);
                break;
            case SettingsEntryKind::kRow:
                y = DrawRow(canvas, y, entry);
                break;
            case SettingsEntryKind::kToggle:
                y = DrawToggle(canvas, y, entry);
                break;
            case SettingsEntryKind::kButton:
                y = DrawButtonEntry(canvas, y, entry);
                break;
            case SettingsEntryKind::kNote:
                y = DrawNote(canvas, y, entry);
                break;
            case SettingsEntryKind::kSdStatus:
                y = DrawStorage(canvas, y, state.storage_status);
                break;
        }
    }

    if (state.show_info && !state.version_text.empty()) {
        const int version_w = MeasureText(design::TypographyRole::kLabelSmall, state.version_text);
        canvas.Text(portrait_width - kSideInset - version_w, VersionY(), state.version_text,
                    design::TypographyRole::kLabelSmall, design::color::kBlack);
    }
    if (state.show_info && state.info_open) {
        DrawInfoBox(canvas);
    }
    if (state.show_info) {
        // Same square when the box is open, so the glyph itself is not redrawn
        // as a moved icon. The panel diff is the border and the key text.
        DrawInfoIcon(canvas, kInfoX, kInfoY, state.info_selected || state.info_open);
    }

    DrawGlobalFooter(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                     footer_state);
}

}  // namespace epaper_ui
