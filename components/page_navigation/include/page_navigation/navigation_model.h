#ifndef PAGE_NAVIGATION_NAVIGATION_MODEL_H_
#define PAGE_NAVIGATION_NAVIGATION_MODEL_H_

#include <cstddef>
#include <cstdint>
#include <vector>

namespace page_navigation {

enum class NavigationScope : uint8_t {
    kSettings = 0,
    kWifi,
    kTime,
    kDashboard,
    kSummarize,
    kNotes,
    kTodos,
    kFollowUp,
    kDetails,
    kOnboarding,
};

enum class NavigationItemSection : uint8_t {
    kNone = 0,
    kFooter,
    kSettingsPageMenu,
    kWifiPageControls,
    kTimePageControls,
    kDashboardPageMenu,
    kSummarizePageControls,
    kNotesPageTimelineGroups,
    kTodosPageTimelineGroups,
    kFollowUpPageTimelineGroups,
    kDetailsPageControls,
    kOnboardingPageControls,
};

enum class NavigationItemRole : uint8_t {
    kUnknown = 0,
    kFooterHome,
    kFooterSettings,
    kFooterWifi,
    kFooterTime,
    kFooterSticky,
    kWifiPageNetworkList,
    kWifiPagePasswordInput,
    kWifiPagePasswordVisibilityButton,
    kWifiPageScanButton,
    kWifiPageConnectButton,
    kTimePageTimezone,
    kTimePageHour,
    kTimePageMinute,
    kTimePageMeridiem,
    kTimePageMonth,
    kTimePageDay,
    kTimePageYear,
    kTimePageSave,
    kDashboardMenuItem,
    kSummarizePageSegmentControl,
    kSummarizePageScrollContainer,
    kSummarizePageGetSummaryButton,
    kNotesPageTimelineGroup,
    kTodosPageTimelineGroup,
    kFollowUpPageTimelineGroup,
    kDetailsPageScrollContainer,
    kDetailsPageBackButton,
    kDetailsPageTranscribeButton,
    kOnboardingPageClose,
    kOnboardingPagePrev,
    kOnboardingPageNext,
    kFooterMute,
    kFooterTodos,
    // Settings list (root and sub-pages): the back chevron, then one item per focusable entry
    // (item_index = the entry's index in the page's row table).
    kSettingsBack,
    kSettingsListItem,
    kSettingsInfo,
    kWifiPageBack,
    kTimePageBack,
    kTodosPageTabs,
};

struct NavigationItemDescriptor {
    NavigationItemSection section = NavigationItemSection::kNone;
    NavigationItemRole role = NavigationItemRole::kUnknown;
    int item_index = -1;
};

struct NavigationModel {
    NavigationScope scope = NavigationScope::kSettings;
    std::vector<NavigationItemDescriptor> items = {};
    int item_count = 0;

    const NavigationItemDescriptor* ItemAt(int index) const;
    int IndexOfRole(NavigationItemRole role) const;
    bool IsRoleSelected(int selected_index, NavigationItemRole role) const;
};

// Settings list page: optional back chevron (sub-pages), then the focusable entries in order
// (entry_indexes[i] becomes item_index), then the footer unless include_footer is false.
// The landing passes false so up/down wrap only its rows.
NavigationModel BuildSettingsPageNavigationModel(bool with_back = false,
                                                 const int* entry_indexes = nullptr,
                                                 int entry_count = 0,
                                                 bool include_footer = true);
NavigationModel BuildWifiPageNavigationModel();
NavigationModel BuildTimePageNavigationModel();
NavigationModel BuildDashboardPageNavigationModel();
NavigationModel BuildSummarizePageNavigationModel();
NavigationModel BuildNotesPageNavigationModel(int timeline_group_count);
NavigationModel BuildTodosPageNavigationModel(int timeline_group_count, bool with_tabs = false);
NavigationModel BuildFollowUpPageNavigationModel(int timeline_group_count);
// with_transcribe adds a focusable Transcribe button (shown only for audio-only recordings that
// have no transcript yet); when false the page has just the Back button.
NavigationModel BuildDetailsPageNavigationModel(bool with_transcribe = false);
NavigationModel BuildOnboardingPageNavigationModel();

}  // namespace page_navigation

#endif  // PAGE_NAVIGATION_NAVIGATION_MODEL_H_
