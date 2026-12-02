#include "epaper_ui/todos_page.h"

#include <algorithm>
#include <cstdio>
#include <string>

#include "epaper_ui/button.h"
#include "render_utils.h"

namespace epaper_ui {
namespace {

constexpr int kMargin = design::spacing::k16;
constexpr int kContentTopGap = design::spacing::k16;
constexpr int kHeadingTimelineGap = design::spacing::k24;
constexpr int kTimelineFooterGap = design::spacing::k16;
constexpr auto kHeadingRole = design::TypographyRole::kHeadingH1;
constexpr auto kBodyRole = design::TypographyRole::kBody;
constexpr int kBodyLineGap = design::spacing::k4;
constexpr int kDetailBlockGap = design::spacing::k16;
constexpr int kButtonGap = design::spacing::k16;
constexpr int kMaxTitleLines = 3;

int PageWidth(int portrait_width)
{
    return std::max(0, portrait_width - (2 * kMargin));
}

int FooterTop(int portrait_height)
{
    return portrait_height - design::global_footer::kBottomPadding -
           design::global_footer::kButtonSize;
}

struct Layout {
    UiRect heading = {};
    UiRect timeline = {};
};

Layout BuildLayout(int portrait_width, int portrait_height)
{
    const int page_width = PageWidth(portrait_width);
    const int content_top = StatusBarHeight() + kContentTopGap;

    Layout layout = {};
    layout.heading = {kMargin, content_top, page_width, LineHeight(kHeadingRole)};

    const int timeline_top = layout.heading.bottom() + kHeadingTimelineGap;
    const int footer_top = FooterTop(portrait_height);
    const int timeline_height = std::max(0, footer_top - kTimelineFooterGap - timeline_top);
    layout.timeline = {kMargin, timeline_top, page_width, timeline_height};
    return layout;
}

TimelineListStyle TimelineStyle(const UiRect& timeline)
{
    TimelineListStyle style = {};
    style.width = timeline.width;
    style.height = timeline.height;
    return style;
}

const ListItemState* SelectedItem(const TodosPageState& state)
{
    const int group_index = state.timeline.active_group_index;
    const int item_index = state.timeline.selected_item_index;
    if (group_index < 0 || item_index < 0 ||
        group_index >= static_cast<int>(state.timeline.groups.size())) {
        return nullptr;
    }
    const std::vector<ListItemState>& items =
        state.timeline.groups[static_cast<size_t>(group_index)].items;
    if (item_index >= static_cast<int>(items.size())) {
        return nullptr;
    }
    return &items[static_cast<size_t>(item_index)];
}

std::vector<std::string> TitleLines(const std::string& title, int width)
{
    std::vector<std::string> lines =
        title.empty() ? std::vector<std::string>{"Task"} : WrapTextToWidth(kBodyRole, title, width);
    if (lines.empty()) {
        lines.push_back("Task");
    }
    if (static_cast<int>(lines.size()) <= kMaxTitleLines) {
        return lines;
    }
    lines.resize(kMaxTitleLines);
    std::string& last = lines.back();
    constexpr const char* kEllipsis = "...";
    while (!last.empty() && MeasureText(kBodyRole, std::string(last) + kEllipsis) > width) {
        last.pop_back();
    }
    last += kEllipsis;
    return lines;
}

void DrawTaskDetail(uint8_t* framebuffer, int raw_width, int raw_height, int portrait_width,
                    int portrait_height, const TodosPageState& state, const Layout& layout)
{
    const int page_width = PageWidth(portrait_width);
    const ListItemState* item = SelectedItem(state);
    const std::string empty;
    const std::string& title = item != nullptr ? item->body_text : empty;
    const int line_height = LineHeight(kBodyRole);
    int y = layout.heading.bottom() + kDetailBlockGap;
    for (const std::string& line : TitleLines(title, page_width)) {
        DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                           kMargin, y, line, kBodyRole, design::color::kBlack);
        y += line_height + kBodyLineGap;
    }

    y += kDetailBlockGap - kBodyLineGap;
    char due_line[32] = "No date";
    if (item != nullptr && !item->header.time_text.empty()) {
        std::snprintf(due_line, sizeof(due_line), "Due %.16s", item->header.time_text.c_str());
    }
    DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height, kMargin,
                       y, due_line, kBodyRole, design::color::kBlack);
    y += line_height + kDetailBlockGap;

    const char* priority = "p1";
    if (item != nullptr && !item->header.tag_text.empty()) {
        priority = item->header.tag_text.c_str();
    }
    DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height, kMargin,
                       y, priority, kBodyRole, design::color::kBlack);
    y += line_height + kDetailBlockGap;
    DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height, kMargin,
                       y, "No description", kBodyRole, design::color::kBlack);

    const int button_top = FooterTop(portrait_height) - kDetailBlockGap - design::button::kHeight;
    const int half = std::max(0, (page_width - kButtonGap) / 2);
    ButtonStyle complete_style = {};
    complete_style.width = half;
    complete_style.variant = ButtonVariant::kPrimary;
    ButtonStyle back_style = {};
    back_style.width = half;
    back_style.variant = ButtonVariant::kDefault;
    const bool complete_focused = state.task_detail_focus == 0;
    DrawButton(framebuffer, raw_width, raw_height, portrait_width, portrait_height, kMargin,
               button_top, {.label_text = "Complete", .selected = complete_focused},
               complete_style);
    DrawButton(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
               kMargin + half + kButtonGap, button_top,
               {.label_text = "Back", .selected = !complete_focused}, back_style);
}

}  // namespace

TodosTimelineHit HitTestTodosTimeline(int portrait_width,
                                      int portrait_height,
                                      const TodosPageState& state,
                                      int x,
                                      int y)
{
    if (state.task_detail) {
        return {};
    }
    const Layout layout = BuildLayout(portrait_width, portrait_height);
    if (layout.timeline.IsEmpty() || !layout.timeline.Contains(x, y)) {
        return {};
    }
    const TimelineLayout timeline_layout =
        BuildTimelineLayout(portrait_width, portrait_height, layout.timeline.x, layout.timeline.y,
                            state.timeline, TimelineStyle(layout.timeline));
    for (const TimelineGroupHit& group : timeline_layout.groups) {
        for (const TimelineItemHit& item : group.items) {
            if (!item.bounds.IsEmpty() && item.bounds.Contains(x, y)) {
                return {NotesTimelineHitKind::kItem, group.group_index, item.item_index};
            }
        }
    }
    for (const TimelineGroupHit& group : timeline_layout.groups) {
        if (!group.chip_bounds.IsEmpty() && group.chip_bounds.Contains(x, y)) {
            return {NotesTimelineHitKind::kGroupChip, group.group_index, -1};
        }
    }
    return {};
}

void DrawTodosPage(uint8_t* framebuffer,
                   int raw_width,
                   int raw_height,
                   int portrait_width,
                   int portrait_height,
                   const TodosPageState& state,
                   const StatusBarState& status_bar_state,
                   const GlobalFooterState& footer_state)
{
    if (framebuffer == nullptr) {
        return;
    }

    FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                     {0, 0, portrait_width, portrait_height}, design::color::kWhite);
    DrawStatusBar(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                  status_bar_state);

    const Layout layout = BuildLayout(portrait_width, portrait_height);

    if (!state.title_text.empty()) {
        DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                           layout.heading.x, layout.heading.y, state.title_text, kHeadingRole,
                           design::color::kBlack);
    }

    if (state.task_detail) {
        DrawTaskDetail(framebuffer, raw_width, raw_height, portrait_width, portrait_height, state,
                       layout);
    } else {
        DrawTimelineList(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                         layout.timeline.x, layout.timeline.y, state.timeline,
                         TimelineStyle(layout.timeline));
    }

    DrawGlobalFooter(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                     footer_state);
}

}  // namespace epaper_ui
