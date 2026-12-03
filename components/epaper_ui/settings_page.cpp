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
    // Hint, then the version line above it. Both sit above the footer and are not rows.
    int content_bottom = footer_top - design::spacing::k8;
    if (!state.footer_hint.empty()) {
        canvas.Text(kSideInset, footer_top - 28, state.footer_hint, kNoteRole, design::color::kBlack);
        content_bottom = footer_top - 36;
    }
    if (!state.version_text.empty()) {
        canvas.Text(kSideInset, footer_top - 52, state.version_text,
                    design::TypographyRole::kLabelSmall, design::color::kBlack);
        content_bottom = footer_top - 60;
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

    DrawGlobalFooter(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                     footer_state);
}

}  // namespace epaper_ui
