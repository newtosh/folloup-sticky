#include "settings_page_coordinator.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string_view>

#include "esp_app_desc.h"

#ifndef FOLLOUP_BUILD_BRANCH
#define FOLLOUP_BUILD_BRANCH "unknown"
#endif

namespace {

using epaper_ui::SettingsEntryKind;
using page_navigation::NavigationItemRole;

// What a row shows on its right side, filled from SettingsInputs at render time.
enum class Value : uint8_t {
    kNone = 0,
    kFixed,  // the table's fixed_value text
    kWifiSummary,
    kWifiNetwork,
    kIpAddress,
    kGeminiSummary,
    kGeminiDetail,
    kGeminiModel,
    kTodoistSummary,
    kTodoistUrl,
    kTodoistKey,
    kClock,
    kTimezoneCity,
    kTimeSource,
    kBatterySummary,
    kBatteryLevel,
    kLastPowerOff,
    kSoundOnOff,
    kMicrophone,
    kStorageFree,
    kFirmware,
    kBuildBranch,
};

struct EntryDef {
    SettingsEntryKind kind = SettingsEntryKind::kNote;
    const char* label = "";
    SettingsAction action = SettingsAction::kNone;
    Value value = Value::kNone;
    const char* fixed_value = nullptr;
    bool disabled = false;
};

struct SectionDef {
    SettingsSection section;
    const char* title;
    const EntryDef* entries;
    int count;
};

constexpr SettingsEntryKind kHeader = SettingsEntryKind::kHeader;
constexpr SettingsEntryKind kRow = SettingsEntryKind::kRow;
constexpr SettingsEntryKind kToggle = SettingsEntryKind::kToggle;
constexpr SettingsEntryKind kButton = SettingsEntryKind::kButton;
constexpr SettingsEntryKind kNote = SettingsEntryKind::kNote;
constexpr SettingsEntryKind kSdStatus = SettingsEntryKind::kSdStatus;

// Row tables: const, in flash. Layout follows settings-ia/DESIGN.md section 2 (final per section 5).
constexpr EntryDef kLandingEntries[] = {
    {kRow, "Connect", SettingsAction::kOpenConnectGroup},
    {kRow, "Device", SettingsAction::kOpenDeviceGroup},
    {kRow, "System", SettingsAction::kOpenSystemGroup},
};

constexpr EntryDef kConnectGroupEntries[] = {
    {kRow, "Wi-Fi", SettingsAction::kOpenConnect, Value::kWifiSummary},
    {kRow, "Gemini key", SettingsAction::kOpenGemini, Value::kGeminiSummary},
    {kRow, "Todoist", SettingsAction::kOpenTodoist, Value::kTodoistSummary},
};

constexpr EntryDef kDeviceGroupEntries[] = {
    {kRow, "Time & sleep", SettingsAction::kOpenTimeSleep, Value::kClock},
    {kRow, "Power & battery", SettingsAction::kOpenPower, Value::kBatterySummary},
    {kRow, "Sound", SettingsAction::kOpenSound, Value::kSoundOnOff},
    {kRow, "Action wheel", SettingsAction::kOpenActionWheel},
};

constexpr EntryDef kSystemGroupEntries[] = {
    {kRow, "Storage", SettingsAction::kOpenStorage, Value::kStorageFree},
    {kRow, "About & help", SettingsAction::kOpenAbout, Value::kFirmware},
};

constexpr EntryDef kConnectEntries[] = {
    {kHeader, "Wi-Fi"},
    {kToggle, "Wi-Fi", SettingsAction::kToggleWifi},
    {kRow, "Network", SettingsAction::kOpenWifiNetwork, Value::kWifiNetwork},
    {kHeader, "Portal"},
    {kToggle, "Access point", SettingsAction::kToggleAccessPoint},
    {kNote, "On Wi-Fi, open the device IP"},
    {kHeader, "Status"},
    {kRow, "IP address", SettingsAction::kNone, Value::kIpAddress},
};

constexpr EntryDef kGeminiEntries[] = {
    {kHeader, "API key"},
    {kRow, "Status", SettingsAction::kNone, Value::kGeminiDetail},
    {kRow, "Model", SettingsAction::kCycleGeminiModel, Value::kGeminiModel},
    {kNote, "Open the portal on Wi-Fi."},
    {kNote, "The address is on the Wi-Fi page."},
    {kNote, "Setup network only if Wi-Fi is down."},
    {kButton, "Turn on access point", SettingsAction::kTurnOnAccessPoint},
    {kButton, "Clear key", SettingsAction::kClearGeminiKey},
};

constexpr EntryDef kTodoistEntries[] = {
    {kHeader, "Relay"},
    {kToggle, "Enabled", SettingsAction::kToggleTodoist},
    {kRow, "URL", SettingsAction::kNone, Value::kTodoistUrl},
    {kRow, "Key", SettingsAction::kNone, Value::kTodoistKey},
    {kButton, "Test connection", SettingsAction::kTestTodoist},
    {kNote, "Set the URL and key in the"},
    {kNote, "portal on this Wi-Fi network."},
    {kButton, "Turn on access point", SettingsAction::kTurnOnAccessPoint},
};

constexpr EntryDef kTimeSleepEntries[] = {
    {kHeader, "Clock"},
    {kRow, "Set clock", SettingsAction::kOpenTimeSetting, Value::kTimezoneCity},
    {kRow, "Time source", SettingsAction::kNone, Value::kTimeSource},
    // Approved design, not built yet: shown greyed out, never focusable.
    {kHeader, "Sleep (future)"},
    {kRow, "Quiet hours", SettingsAction::kNone, Value::kFixed, "22:00-07:00", true},
    {kRow, "Sleep after idle", SettingsAction::kNone, Value::kFixed, "5 min", true},
    {kRow, "Off after asleep", SettingsAction::kNone, Value::kFixed, "3 days", true},
    {kNote, "Approved design, not built yet."},
};

constexpr EntryDef kPowerEntries[] = {
    {kHeader, "Battery"},
    {kRow, "Level", SettingsAction::kNone, Value::kBatteryLevel},
    {kRow, "Last power-off", SettingsAction::kNone, Value::kLastPowerOff},
    {kHeader, "Power"},
    {kRow, "Setup AP idle", SettingsAction::kNone, Value::kFixed, "10 min"},
    {kRow, "Dialogs close after", SettingsAction::kNone, Value::kFixed, "30 s"},
    {kNote, "Power key: tap lock, 1 s menu, 6 s off"},
    {kButton, "Shut down", SettingsAction::kShutDown},
};

constexpr EntryDef kSoundEntries[] = {
    {kHeader, "Feedback"},
    {kToggle, "Button sounds", SettingsAction::kToggleSounds},
    {kNote, "Same switch as the Mute button on Home."},
    {kHeader, "Recording"},
    {kRow, "Microphone", SettingsAction::kNone, Value::kMicrophone},
};

constexpr EntryDef kStorageEntries[] = {
    {kHeader, "SD card"},
    {kSdStatus, ""},
    {kButton, "Enable OTG (USB drive)", SettingsAction::kEnableOtg},
    {kButton, "Format SD", SettingsAction::kFormatSd},
};

constexpr EntryDef kAboutEntries[] = {
    {kHeader, "Device"},
    {kRow, "Firmware", SettingsAction::kNone, Value::kFirmware},
    {kRow, "Branch", SettingsAction::kNone, Value::kBuildBranch},
    {kRow, "Board", SettingsAction::kNone, Value::kFixed, "ESP32-S3 3.97\""},
    {kHeader, "Help"},
    {kRow, "Show tutorial", SettingsAction::kShowTutorial},
    {kRow, "Logs", SettingsAction::kNone, Value::kFixed, "On the portal"},
};

constexpr SectionDef kSections[] = {
    {SettingsSection::kRoot, "Settings", kLandingEntries,
     static_cast<int>(std::size(kLandingEntries))},
    {SettingsSection::kConnectGroup, "Connect", kConnectGroupEntries,
     static_cast<int>(std::size(kConnectGroupEntries))},
    {SettingsSection::kDeviceGroup, "Device", kDeviceGroupEntries,
     static_cast<int>(std::size(kDeviceGroupEntries))},
    {SettingsSection::kSystemGroup, "System", kSystemGroupEntries,
     static_cast<int>(std::size(kSystemGroupEntries))},
    {SettingsSection::kConnect, "Wi-Fi", kConnectEntries,
     static_cast<int>(std::size(kConnectEntries))},
    {SettingsSection::kGemini, "Gemini key", kGeminiEntries,
     static_cast<int>(std::size(kGeminiEntries))},
    {SettingsSection::kTodoist, "Todoist", kTodoistEntries,
     static_cast<int>(std::size(kTodoistEntries))},
    {SettingsSection::kTimeSleep, "Time & sleep", kTimeSleepEntries,
     static_cast<int>(std::size(kTimeSleepEntries))},
    {SettingsSection::kPower, "Power & battery", kPowerEntries,
     static_cast<int>(std::size(kPowerEntries))},
    {SettingsSection::kSound, "Sound", kSoundEntries, static_cast<int>(std::size(kSoundEntries))},
    {SettingsSection::kStorage, "Storage", kStorageEntries,
     static_cast<int>(std::size(kStorageEntries))},
    {SettingsSection::kAbout, "About & help", kAboutEntries,
     static_cast<int>(std::size(kAboutEntries))},
};

static_assert(std::size(kLandingEntries) <= epaper_ui::kSettingsMaxEntries);
static_assert(std::size(kConnectGroupEntries) <= epaper_ui::kSettingsMaxEntries);
static_assert(std::size(kDeviceGroupEntries) <= epaper_ui::kSettingsMaxEntries);
static_assert(std::size(kSystemGroupEntries) <= epaper_ui::kSettingsMaxEntries);
static_assert(std::size(kConnectEntries) <= epaper_ui::kSettingsMaxEntries);
static_assert(std::size(kGeminiEntries) <= epaper_ui::kSettingsMaxEntries);
static_assert(std::size(kTodoistEntries) <= epaper_ui::kSettingsMaxEntries);
static_assert(std::size(kTimeSleepEntries) <= epaper_ui::kSettingsMaxEntries);
static_assert(std::size(kPowerEntries) <= epaper_ui::kSettingsMaxEntries);
static_assert(std::size(kSoundEntries) <= epaper_ui::kSettingsMaxEntries);
static_assert(std::size(kStorageEntries) <= epaper_ui::kSettingsMaxEntries);
static_assert(std::size(kAboutEntries) <= epaper_ui::kSettingsMaxEntries);

const SectionDef& SectionFor(SettingsSection section)
{
    for (const SectionDef& def : kSections) {
        if (def.section == section) {
            return def;
        }
    }
    return kSections[0];
}

bool IsFocusable(const EntryDef& entry)
{
    if (entry.disabled || entry.action == SettingsAction::kNone) {
        return false;
    }
    return entry.kind == kRow || entry.kind == kToggle || entry.kind == kButton;
}

bool OpensPage(SettingsAction action)
{
    return SettingsPageCoordinator::SectionOpenedBy(action) != SettingsSection::kRoot ||
           action == SettingsAction::kOpenWifiNetwork ||
           action == SettingsAction::kOpenTimeSetting || action == SettingsAction::kShowTutorial ||
           action == SettingsAction::kOpenActionWheel;
}

page_navigation::NavigationModel BuildModel(SettingsSection section)
{
    const SectionDef& def = SectionFor(section);
    int indexes[epaper_ui::kSettingsMaxEntries] = {};
    int count = 0;
    for (int index = 0; index < def.count; ++index) {
        if (IsFocusable(def.entries[index])) {
            indexes[count++] = index;
        }
    }
    const bool landing = section == SettingsSection::kRoot;
    page_navigation::NavigationModel model =
        page_navigation::BuildSettingsPageNavigationModel(!landing, indexes, count, !landing);
    if (landing) {
        model.items.push_back({
            .section = page_navigation::NavigationItemSection::kSettingsPageMenu,
            .role = page_navigation::NavigationItemRole::kSettingsInfo,
            .item_index = 0,
        });
        model.item_count = static_cast<int>(model.items.size());
    }
    return model;
}

void Copy(char* out, std::string_view text)
{
    const size_t length = std::min(text.size(), static_cast<size_t>(epaper_ui::kSettingsValueMaxLength - 1));
    std::memcpy(out, text.data(), length);
    out[length] = '\0';
}

void FormatStorageBytes(uint64_t bytes, char* out)
{
    constexpr uint64_t kKilobyte = 1024ULL;
    constexpr uint64_t kMegabyte = 1024ULL * kKilobyte;
    constexpr uint64_t kGigabyte = 1024ULL * kMegabyte;
    constexpr size_t kSize = epaper_ui::kSettingsValueMaxLength;
    if (bytes >= kGigabyte) {
        std::snprintf(out, kSize, "%.1f GB free", static_cast<double>(bytes) / kGigabyte);
    } else if (bytes >= kMegabyte) {
        std::snprintf(out, kSize, "%.1f MB free", static_cast<double>(bytes) / kMegabyte);
    } else if (bytes >= kKilobyte) {
        std::snprintf(out, kSize, "%.1f KB free", static_cast<double>(bytes) / kKilobyte);
    } else {
        std::snprintf(out, kSize, "%llu B free", static_cast<unsigned long long>(bytes));
    }
}

// "America/New_York" -> "New York"; prefers the saved location label when there is one.
void FormatTimezoneCity(const timezone_service::Snapshot& time, char* out)
{
    std::string_view name = time.settings.location;
    if (name.empty()) {
        name = time.settings.timezone_name;
    }
    if (name.empty()) {
        Copy(out, "Not set");
        return;
    }
    const size_t slash = name.rfind('/');
    if (slash != std::string_view::npos && slash + 1 < name.size()) {
        name.remove_prefix(slash + 1);
    }
    Copy(out, name);
    for (char* cursor = out; *cursor != '\0'; ++cursor) {
        if (*cursor == '_') {
            *cursor = ' ';
        }
    }
}

const char* TimeSourceText(timezone_service::TimeSource source)
{
    switch (source) {
        case timezone_service::TimeSource::kNtp:
            return "Network";
        case timezone_service::TimeSource::kManual:
            return "Manual";
        case timezone_service::TimeSource::kRtc:
            return "Clock chip";
        case timezone_service::TimeSource::kUnknown:
        default:
            return "Not set";
    }
}

// PMIC REG21 (last power-off source, read at boot), lowest set bit, short form.
const char* LastPowerOffText(int raw)
{
    if (raw < 0) {
        return "Unknown";
    }
    if (raw == 0) {
        return "None recorded";
    }
    if ((raw & 0x01) != 0) {
        return "Power key hold";
    }
    if ((raw & 0x02) != 0) {
        return "Shut down";
    }
    if ((raw & 0x04) != 0) {
        return "EN pin";
    }
    if ((raw & 0x08) != 0) {
        return "Battery empty";
    }
    return "PMIC fault";
}

void FormatValue(const EntryDef& entry, const SettingsInputs& in, char* out)
{
    out[0] = '\0';
    switch (entry.value) {
        case Value::kNone:
            return;
        case Value::kFixed:
            Copy(out, entry.fixed_value != nullptr ? entry.fixed_value : "");
            return;
        case Value::kWifiSummary:
            if (!in.wifi.wifi_enabled) {
                Copy(out, "Off");
            } else if (in.wifi.connected && !in.wifi.ssid.empty()) {
                Copy(out, in.wifi.ssid);
            } else if (in.wifi.access_point_mode) {
                Copy(out, "Setup AP");
            } else {
                Copy(out, "Not connected");
            }
            return;
        case Value::kWifiNetwork:
            if (in.wifi.connected && !in.wifi.ssid.empty()) {
                Copy(out, in.wifi.ssid);
            } else {
                Copy(out, in.wifi.wifi_enabled ? "Not connected" : "Wi-Fi off");
            }
            return;
        case Value::kIpAddress:
            if (in.wifi.connected && !in.wifi.ip_address.empty()) {
                Copy(out, in.wifi.ip_address);
            } else if (in.wifi.access_point_mode && !in.wifi.ap_url.empty()) {
                const char* host = in.wifi.ap_url.c_str();
                if (std::strncmp(host, "http://", 7) == 0) {
                    host += 7;
                }
                Copy(out, host);
            } else {
                Copy(out, "-");
            }
            return;
        case Value::kGeminiSummary:
            Copy(out, in.gemini.configured ? "Set" : "Not set");
            return;
        case Value::kGeminiDetail:
            if (in.gemini.has_stored_api_key) {
                std::snprintf(out, epaper_ui::kSettingsValueMaxLength, "Set (...%.4s)",
                              in.gemini.api_key_last4.c_str());
            } else if (in.gemini.has_sdkconfig_api_key) {
                Copy(out, "Built in");
            } else {
                Copy(out, "Not set");
            }
            return;
        case Value::kGeminiModel: {
            std::string_view name = in.gemini.model_name;
            constexpr std::string_view prefix = "models/";
            if (name.size() >= prefix.size() && name.compare(0, prefix.size(), prefix) == 0) {
                name.remove_prefix(prefix.size());
            }
            Copy(out, name.empty() ? std::string_view("gemini-3.5-flash-lite") : name);
            return;
        }
        case Value::kTodoistSummary:
            Copy(out, in.todoist.enabled ? "On" : "Off");
            return;
        case Value::kTodoistUrl: {
            std::string_view url = in.todoist.url;
            if (url.compare(0, 8, "https://") == 0) {
                url.remove_prefix(8);
            }
            Copy(out, url.empty() ? std::string_view("Not set") : url);
            return;
        }
        case Value::kTodoistKey:
            if (in.todoist.has_key) {
                std::snprintf(out, epaper_ui::kSettingsValueMaxLength, "Set (...%.4s)",
                              in.todoist.key_last4.c_str());
            } else {
                Copy(out, "Not set");
            }
            return;
        case Value::kClock:
            Copy(out, in.clock_text.empty() ? std::string_view("--:--") : std::string_view(in.clock_text));
            return;
        case Value::kTimezoneCity:
            FormatTimezoneCity(in.time, out);
            return;
        case Value::kTimeSource:
            Copy(out, in.time.runtime.time_valid ? TimeSourceText(in.time.runtime.time_source)
                                                 : "Not set");
            return;
        case Value::kBatterySummary:
            if (in.battery_percent >= 0) {
                std::snprintf(out, epaper_ui::kSettingsValueMaxLength, "%d%%", in.battery_percent);
            } else {
                Copy(out, "-");
            }
            return;
        case Value::kBatteryLevel:
            if (in.battery_percent >= 0) {
                std::snprintf(out, epaper_ui::kSettingsValueMaxLength, "%d%%%s", in.battery_percent,
                              in.battery_charging ? "  charging" : "");
            } else {
                Copy(out, "Unknown");
            }
            return;
        case Value::kLastPowerOff:
            Copy(out, LastPowerOffText(in.last_power_off_raw));
            return;
        case Value::kSoundOnOff:
            Copy(out, in.sounds_muted ? "Off" : "On");
            return;
        case Value::kMicrophone:
            Copy(out, in.recording ? "Recording" : "Ready");
            return;
        case Value::kStorageFree:
            if (in.storage.inserted && in.storage.mounted && in.has_storage_stats) {
                FormatStorageBytes(in.storage_stats.free_bytes, out);
            } else if (in.storage.mode == storage_service::Mode::kUsbMounted) {
                Copy(out, "USB drive");
            } else {
                Copy(out, in.storage.inserted ? "Not ready" : "No SD card");
            }
            return;
        case Value::kFirmware: {
            const esp_app_desc_t* app = esp_app_get_description();
            Copy(out, app != nullptr ? app->version : "unknown");
            return;
        }
        case Value::kBuildBranch:
            Copy(out, FOLLOUP_BUILD_BRANCH);
            return;
    }
}

std::string_view OtgLabel(storage_service::Mode mode)
{
    switch (mode) {
        case storage_service::Mode::kUsbMounted:
            return "Disable OTG (USB drive)";
        case storage_service::Mode::kEnteringUsbMode:
            return "Enabling OTG";
        case storage_service::Mode::kExitingUsbMode:
            return "Disabling OTG";
        default:
            return "Enable OTG (USB drive)";
    }
}

}  // namespace

SettingsPageCoordinator::SettingsPageCoordinator() = default;

void SettingsPageCoordinator::Show(SettingsSection section, SettingsAction focus_action)
{
    section_ = section;
    clear_key_armed_ = false;
    info_open_ = false;
    navigation_model_ = BuildModel(section);

    // A new page opens on its first row (one UP reaches the back chevron); returning to a parent
    // lands on the row that opened the child.
    int focus_index = -1;
    const SectionDef& def = SectionFor(section);
    for (int index = 0; index < navigation_model_.item_count; ++index) {
        const page_navigation::NavigationItemDescriptor* item = navigation_model_.ItemAt(index);
        if (item == nullptr || item->role != NavigationItemRole::kSettingsListItem) {
            continue;
        }
        if (focus_index < 0) {
            focus_index = index;
        }
        if (focus_action != SettingsAction::kNone && item->item_index >= 0 &&
            item->item_index < def.count && def.entries[item->item_index].action == focus_action) {
            focus_index = index;
            break;
        }
    }
    focus_.Configure(navigation_model_.item_count, focus_index >= 0 ? focus_index : 0);
}

bool SettingsPageCoordinator::MoveFocus(int delta)
{
    const bool moved = focus_.Move(delta);
    if (moved) {
        clear_key_armed_ = false;
    }
    return moved;
}

bool SettingsPageCoordinator::SetFocusIndex(int index)
{
    const bool moved = focus_.SetIndex(index);
    if (moved) {
        clear_key_armed_ = false;
    }
    return moved;
}

bool SettingsPageCoordinator::IsRoleFocused(NavigationItemRole role) const
{
    return navigation_model_.IsRoleSelected(focus_.index(), role);
}

SettingsAction SettingsPageCoordinator::FocusedAction() const
{
    const page_navigation::NavigationItemDescriptor* item = navigation_model_.ItemAt(focus_.index());
    if (item == nullptr || item->role != NavigationItemRole::kSettingsListItem) {
        return SettingsAction::kNone;
    }
    const SectionDef& def = SectionFor(section_);
    if (item->item_index < 0 || item->item_index >= def.count) {
        return SettingsAction::kNone;
    }
    return def.entries[item->item_index].action;
}

void SettingsPageCoordinator::BuildState(const SettingsInputs& inputs,
                                         epaper_ui::SettingsPageState* out) const
{
    if (out == nullptr) {
        return;
    }
    const SectionDef& def = SectionFor(section_);
    const page_navigation::NavigationItemDescriptor* focused = navigation_model_.ItemAt(focus_.index());
    const int focused_entry = focused != nullptr && focused->role == NavigationItemRole::kSettingsListItem
                                  ? focused->item_index
                                  : -1;

    out->navigation_focus_index = focus_.index();
    out->title_text = def.title;
    out->show_back = section_ != SettingsSection::kRoot;
    out->back_selected = IsRoleFocused(NavigationItemRole::kSettingsBack);
    out->footer_hint = {};
    out->version_text = {};
    if (section_ == SettingsSection::kRoot) {
        const esp_app_desc_t* app = esp_app_get_description();
        Copy(version_, app != nullptr ? app->version : "unknown");
        out->version_text = version_;
        out->show_info = true;
        out->info_selected = IsRoleFocused(page_navigation::NavigationItemRole::kSettingsInfo);
        out->info_open = info_open_;
    } else if (section_ == SettingsSection::kConnectGroup ||
               section_ == SettingsSection::kDeviceGroup ||
               section_ == SettingsSection::kSystemGroup) {
        out->footer_hint = "BOOT opens. Double-click goes back.";
    }
    out->entry_count = std::min(def.count, epaper_ui::kSettingsMaxEntries);
    for (int index = 0; index < out->entry_count; ++index) {
        const EntryDef& entry = def.entries[index];
        epaper_ui::SettingsEntryState& state = out->entries[static_cast<size_t>(index)];
        state = {};
        state.kind = entry.kind;
        state.label = entry.label;
        state.selected = index == focused_entry;
        state.disabled = entry.disabled;
        state.chevron = entry.kind == kRow && OpensPage(entry.action);
        FormatValue(entry, inputs, state.value);
        if (entry.kind == kNote) {
            const wifi_service::UiState& wifi = inputs.wifi;
            const bool on_lan = wifi.connected && !wifi.ip_address.empty();
            const bool on_ap = wifi.access_point_mode && !on_lan;
            const char* ap_host = wifi.ap_url.c_str();
            if (std::strncmp(ap_host, "http://", 7) == 0) {
                ap_host += 7;
            }
            auto put = [&](int slot, const char* text) {
                std::snprintf(portal_hint_[slot], sizeof(portal_hint_[slot]), "%s",
                              text != nullptr ? text : "");
                state.label = portal_hint_[slot];
            };
            if (std::strcmp(entry.label, "On Wi-Fi, open the device IP") == 0) {
                if (on_lan) {
                    put(0, wifi.mdns_host.empty() ? wifi.ip_address.c_str() : wifi.mdns_host.c_str());
                } else if (on_ap) {
                    put(0, wifi.ap_ssid.c_str());
                }
            } else if (std::strcmp(entry.label, "Open the portal on Wi-Fi.") == 0) {
                if (on_ap) {
                    put(1, "Join the setup network");
                }
            } else if (std::strcmp(entry.label, "The address is on the Wi-Fi page.") == 0) {
                if (on_lan) {
                    std::snprintf(portal_hint_[2], sizeof(portal_hint_[2]), "http://%s",
                                  wifi.ip_address.c_str());
                    state.label = portal_hint_[2];
                } else if (on_ap) {
                    put(2, wifi.ap_ssid.c_str());
                }
            } else if (std::strcmp(entry.label, "Setup network only if Wi-Fi is down.") == 0) {
                if (on_lan && !wifi.mdns_host.empty()) {
                    put(3, wifi.mdns_host.c_str());
                } else if (on_ap) {
                    put(3, ap_host);
                }
            } else if (std::strcmp(entry.label, "portal on this Wi-Fi network.") == 0) {
                if (on_lan) {
                    std::snprintf(portal_hint_[5], sizeof(portal_hint_[5]), "http://%s",
                                  wifi.ip_address.c_str());
                    state.label = portal_hint_[5];
                } else if (on_ap) {
                    put(5, ap_host);
                }
            }
        }
        switch (entry.action) {
            case SettingsAction::kToggleWifi:
                state.toggle_on = inputs.wifi.wifi_enabled;
                break;
            case SettingsAction::kToggleAccessPoint:
                state.toggle_on = inputs.wifi.access_point_mode;
                break;
            case SettingsAction::kToggleSounds:
                state.toggle_on = !inputs.sounds_muted;
                break;
            case SettingsAction::kToggleTodoist:
                state.toggle_on = inputs.todoist.enabled;
                break;
            case SettingsAction::kEnableOtg:
                state.label = OtgLabel(inputs.storage.mode);
                break;
            case SettingsAction::kTurnOnAccessPoint:
                if (inputs.wifi.connected && !inputs.wifi.access_point_mode) {
                    state.label = "Portal is on Wi-Fi";
                } else {
                    state.label = inputs.wifi.access_point_mode ? "Turn off access point"
                                                                : "Turn on access point";
                }
                break;
            case SettingsAction::kClearGeminiKey:
                if (clear_key_armed_) {
                    state.label = "Press again to clear";
                }
                break;
            case SettingsAction::kFormatSd:
                if (inputs.storage.mode == storage_service::Mode::kFormatting ||
                    (inputs.storage.operation == storage_service::Operation::kFormatSd &&
                     inputs.storage.phase == storage_service::OperationPhase::kStarted)) {
                    state.label = "Formatting SD";
                }
                break;
            default:
                break;
        }
    }

    out->storage_status = {};
    out->storage_status.has_sd_card =
        inputs.storage.inserted && inputs.storage.mounted && inputs.has_storage_stats;
    if (out->storage_status.has_sd_card) {
        char free_text[epaper_ui::kSettingsValueMaxLength] = {};
        FormatStorageBytes(inputs.storage_stats.free_bytes, free_text);
        out->storage_status.free_space_text = free_text;
        out->storage_status.used_percent = inputs.storage_stats.used_percent;
    }
}

SettingsSection SettingsPageCoordinator::SectionOpenedBy(SettingsAction action)
{
    switch (action) {
        case SettingsAction::kOpenConnectGroup:
            return SettingsSection::kConnectGroup;
        case SettingsAction::kOpenDeviceGroup:
            return SettingsSection::kDeviceGroup;
        case SettingsAction::kOpenSystemGroup:
            return SettingsSection::kSystemGroup;
        case SettingsAction::kOpenConnect:
            return SettingsSection::kConnect;
        case SettingsAction::kOpenGemini:
            return SettingsSection::kGemini;
        case SettingsAction::kOpenTodoist:
            return SettingsSection::kTodoist;
        case SettingsAction::kOpenTimeSleep:
            return SettingsSection::kTimeSleep;
        case SettingsAction::kOpenPower:
            return SettingsSection::kPower;
        case SettingsAction::kOpenSound:
            return SettingsSection::kSound;
        case SettingsAction::kOpenStorage:
            return SettingsSection::kStorage;
        case SettingsAction::kOpenAbout:
            return SettingsSection::kAbout;
        default:
            return SettingsSection::kRoot;
    }
}

SettingsAction SettingsPageCoordinator::ActionOpening(SettingsSection section)
{
    switch (section) {
        case SettingsSection::kConnectGroup:
            return SettingsAction::kOpenConnectGroup;
        case SettingsSection::kDeviceGroup:
            return SettingsAction::kOpenDeviceGroup;
        case SettingsSection::kSystemGroup:
            return SettingsAction::kOpenSystemGroup;
        case SettingsSection::kConnect:
            return SettingsAction::kOpenConnect;
        case SettingsSection::kGemini:
            return SettingsAction::kOpenGemini;
        case SettingsSection::kTodoist:
            return SettingsAction::kOpenTodoist;
        case SettingsSection::kTimeSleep:
            return SettingsAction::kOpenTimeSleep;
        case SettingsSection::kPower:
            return SettingsAction::kOpenPower;
        case SettingsSection::kSound:
            return SettingsAction::kOpenSound;
        case SettingsSection::kStorage:
            return SettingsAction::kOpenStorage;
        case SettingsSection::kAbout:
            return SettingsAction::kOpenAbout;
        case SettingsSection::kRoot:
        default:
            return SettingsAction::kNone;
    }
}

SettingsSection SettingsPageCoordinator::ParentOf(SettingsSection section)
{
    switch (section) {
        case SettingsSection::kConnectGroup:
        case SettingsSection::kDeviceGroup:
        case SettingsSection::kSystemGroup:
            return SettingsSection::kRoot;
        case SettingsSection::kConnect:
        case SettingsSection::kGemini:
        case SettingsSection::kTodoist:
            return SettingsSection::kConnectGroup;
        case SettingsSection::kTimeSleep:
        case SettingsSection::kPower:
        case SettingsSection::kSound:
            return SettingsSection::kDeviceGroup;
        case SettingsSection::kStorage:
        case SettingsSection::kAbout:
            return SettingsSection::kSystemGroup;
        case SettingsSection::kRoot:
        default:
            return SettingsSection::kRoot;
    }
}

const char* SettingsPageCoordinator::SectionName(SettingsSection section)
{
    return SectionFor(section).title;
}
