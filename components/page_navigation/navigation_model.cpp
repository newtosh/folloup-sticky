#include "page_navigation/navigation_model.h"

namespace page_navigation {
namespace {

void AddItem(NavigationModel& model,
             NavigationItemSection section,
             NavigationItemRole role,
             int item_index)
{
    model.items.push_back({
        .section = section,
        .role = role,
        .item_index = item_index,
    });
    model.item_count = static_cast<int>(model.items.size());
}

// Footer focus order, matching the footer's visual order left -> right: Home, Todos, Sticky,
// Settings (then Mute on the dashboard). item_index is the footer item's identity, not its
// position (0 Home, 1 Settings, 2 Wifi, 3 Time, 4 Sticky, 5 Mute, 6 Todos). Wifi and Time
// moved into Settings and are no longer footer items.
void AddFooterItems(NavigationModel& model)
{
    AddItem(model, NavigationItemSection::kFooter, NavigationItemRole::kFooterHome, 0);
    AddItem(model, NavigationItemSection::kFooter, NavigationItemRole::kFooterTodos, 6);
    AddItem(model, NavigationItemSection::kFooter, NavigationItemRole::kFooterSticky, 4);
    AddItem(model, NavigationItemSection::kFooter, NavigationItemRole::kFooterSettings, 1);
}

// item_index of a page's back chevron (never collides with a row or footer identity).
constexpr int kBackItemIndex = 100;

}  // namespace

const NavigationItemDescriptor* NavigationModel::ItemAt(int index) const
{
    if (index < 0 || index >= item_count) {
        return nullptr;
    }
    return &items[static_cast<size_t>(index)];
}

int NavigationModel::IndexOfRole(NavigationItemRole role) const
{
    for (int index = 0; index < item_count; ++index) {
        if (items[static_cast<size_t>(index)].role == role) {
            return index;
        }
    }
    return -1;
}

bool NavigationModel::IsRoleSelected(int selected_index, NavigationItemRole role) const
{
    const NavigationItemDescriptor* item = ItemAt(selected_index);
    return item != nullptr && item->role == role;
}

NavigationModel BuildSettingsPageNavigationModel(bool with_back,
                                                 const int* entry_indexes,
                                                 int entry_count,
                                                 bool include_footer)
{
    NavigationModel model = {};
    model.scope = NavigationScope::kSettings;
    model.items.reserve(static_cast<size_t>((with_back ? 1 : 0) + entry_count +
                                            (include_footer ? 4 : 0)));

    if (with_back) {
        AddItem(model, NavigationItemSection::kSettingsPageMenu,
                NavigationItemRole::kSettingsBack, kBackItemIndex);
    }
    for (int index = 0; entry_indexes != nullptr && index < entry_count; ++index) {
        AddItem(model, NavigationItemSection::kSettingsPageMenu,
                NavigationItemRole::kSettingsListItem, entry_indexes[index]);
    }
    if (include_footer) {
        AddFooterItems(model);
    }
    return model;
}

NavigationModel BuildWifiPageNavigationModel()
{
    NavigationModel model = {};
    model.scope = NavigationScope::kWifi;

    // Back chevron (child of Settings > Wi-Fi): first focus stop, one UP above the list.
    AddItem(model,
            NavigationItemSection::kWifiPageControls,
            NavigationItemRole::kWifiPageBack,
            kBackItemIndex);

    AddItem(model,
            NavigationItemSection::kWifiPageControls,
            NavigationItemRole::kWifiPageNetworkList,
            0);
    AddItem(model,
            NavigationItemSection::kWifiPageControls,
            NavigationItemRole::kWifiPagePasswordInput,
            1);
    AddItem(model,
            NavigationItemSection::kWifiPageControls,
            NavigationItemRole::kWifiPagePasswordVisibilityButton,
            2);
    AddItem(model,
            NavigationItemSection::kWifiPageControls,
            NavigationItemRole::kWifiPageScanButton,
            3);
    AddItem(model,
            NavigationItemSection::kWifiPageControls,
            NavigationItemRole::kWifiPageConnectButton,
            4);
    AddFooterItems(model);
    return model;
}

NavigationModel BuildTimePageNavigationModel()
{
    NavigationModel model = {};
    model.scope = NavigationScope::kTime;

    // Back chevron (child of Settings > Time & sleep): first focus stop.
    AddItem(model, NavigationItemSection::kTimePageControls, NavigationItemRole::kTimePageBack,
            kBackItemIndex);

    AddItem(model, NavigationItemSection::kTimePageControls,
            NavigationItemRole::kTimePageTimezone, 0);
    AddItem(model, NavigationItemSection::kTimePageControls, NavigationItemRole::kTimePageHour, 1);
    AddItem(model, NavigationItemSection::kTimePageControls,
            NavigationItemRole::kTimePageMinute, 2);
    AddItem(model, NavigationItemSection::kTimePageControls,
            NavigationItemRole::kTimePageMeridiem, 3);
    AddItem(model, NavigationItemSection::kTimePageControls, NavigationItemRole::kTimePageMonth, 4);
    AddItem(model, NavigationItemSection::kTimePageControls, NavigationItemRole::kTimePageDay, 5);
    AddItem(model, NavigationItemSection::kTimePageControls, NavigationItemRole::kTimePageYear, 6);
    AddItem(model, NavigationItemSection::kTimePageControls, NavigationItemRole::kTimePageSave, 7);
    AddFooterItems(model);
    return model;
}

NavigationModel BuildDashboardPageNavigationModel()
{
    NavigationModel model = {};
    model.scope = NavigationScope::kDashboard;

    for (int index = 0; index < 4; ++index) {
        AddItem(model, NavigationItemSection::kDashboardPageMenu,
                NavigationItemRole::kDashboardMenuItem, index);
    }
    AddFooterItems(model);
    // Mute toggle: dashboard only, last in the footer row (right of Settings).
    AddItem(model, NavigationItemSection::kFooter, NavigationItemRole::kFooterMute, 5);
    return model;
}

NavigationModel BuildSummarizePageNavigationModel()
{
    NavigationModel model = {};
    model.scope = NavigationScope::kSummarize;

    AddItem(model, NavigationItemSection::kSummarizePageControls,
            NavigationItemRole::kSummarizePageSegmentControl, 0);
    AddItem(model, NavigationItemSection::kSummarizePageControls,
            NavigationItemRole::kSummarizePageScrollContainer, 1);
    AddItem(model, NavigationItemSection::kSummarizePageControls,
            NavigationItemRole::kSummarizePageGetSummaryButton, 2);
    AddFooterItems(model);
    return model;
}

NavigationModel BuildNotesPageNavigationModel(int timeline_group_count)
{
    NavigationModel model = {};
    model.scope = NavigationScope::kNotes;

    const int group_count = timeline_group_count > 0 ? timeline_group_count : 0;
    for (int index = 0; index < group_count; ++index) {
        AddItem(model, NavigationItemSection::kNotesPageTimelineGroups,
                NavigationItemRole::kNotesPageTimelineGroup, index);
    }
    AddFooterItems(model);
    return model;
}

NavigationModel BuildTodosPageNavigationModel(int timeline_group_count, bool with_tabs)
{
    NavigationModel model = {};
    model.scope = NavigationScope::kTodos;

    if (with_tabs) {
        AddItem(model, NavigationItemSection::kTodosPageTimelineGroups,
                NavigationItemRole::kTodosPageTabs, 0);
    }
    const int group_count = timeline_group_count > 0 ? timeline_group_count : 0;
    for (int index = 0; index < group_count; ++index) {
        AddItem(model, NavigationItemSection::kTodosPageTimelineGroups,
                NavigationItemRole::kTodosPageTimelineGroup, index);
    }
    AddFooterItems(model);
    return model;
}

NavigationModel BuildFollowUpPageNavigationModel(int timeline_group_count)
{
    NavigationModel model = {};
    model.scope = NavigationScope::kFollowUp;

    const int group_count = timeline_group_count > 0 ? timeline_group_count : 0;
    for (int index = 0; index < group_count; ++index) {
        AddItem(model, NavigationItemSection::kFollowUpPageTimelineGroups,
                NavigationItemRole::kFollowUpPageTimelineGroup, index);
    }
    AddFooterItems(model);
    return model;
}

NavigationModel BuildOnboardingPageNavigationModel()
{
    NavigationModel model = {};
    model.scope = NavigationScope::kOnboarding;

    // The carousel's own control row replaces the footer: Close, Prev, Next (visual left -> right).
    AddItem(model, NavigationItemSection::kOnboardingPageControls,
            NavigationItemRole::kOnboardingPageClose, 0);
    AddItem(model, NavigationItemSection::kOnboardingPageControls,
            NavigationItemRole::kOnboardingPagePrev, 1);
    AddItem(model, NavigationItemSection::kOnboardingPageControls,
            NavigationItemRole::kOnboardingPageNext, 2);
    return model;
}

NavigationModel BuildDetailsPageNavigationModel(bool with_transcribe)
{
    NavigationModel model = {};
    model.scope = NavigationScope::kDetails;

    AddItem(model, NavigationItemSection::kDetailsPageControls,
            NavigationItemRole::kDetailsPageScrollContainer, 0);
    AddItem(model, NavigationItemSection::kDetailsPageControls,
            NavigationItemRole::kDetailsPageBackButton, 1);
    // Audio-only recordings (no transcript yet) gain a Transcribe button to the right of Back.
    if (with_transcribe) {
        AddItem(model, NavigationItemSection::kDetailsPageControls,
                NavigationItemRole::kDetailsPageTranscribeButton, 2);
    }
    AddFooterItems(model);
    return model;
}

}  // namespace page_navigation
