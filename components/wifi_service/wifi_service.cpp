#include "wifi_service.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "captive_dns.h"
#include "cJSON.h"
#include "esp_attr.h"
#include "ext_ram_bss.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "followup_task_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "portal_net.h"
#include "sdkconfig.h"
#include "wifi_known_networks.h"

namespace wifi_service {
namespace {

constexpr const char* kTag = "WifiService";
constexpr const char* kNvsNamespace = "wifi";
constexpr const char* kSsidKey = "ssid";
constexpr const char* kPasswordKey = "password";
// The Settings Wi-Fi switch, remembered across reboots (u8, default on when absent). The access
// point is never persisted: it is always off after a restart.
constexpr const char* kEnabledKey = "enabled";
// Soft-AP subnet. ESP-IDF's default 192.168.4.1/24 collides with home LANs that use 192.168.4.x
// (e.g. a 192.168.4.0/22 network whose gateway is 192.168.4.1): the board then has two routes
// to the same addresses and phones on the AP can't tell the portal from the router. Use an
// unusual /24 instead, and move to the second one if the station's network overlaps the first.
struct ApSubnet {
    uint8_t a, b, c, d;
};
constexpr ApSubnet kApSubnets[] = {{192, 168, 71, 1}, {10, 71, 71, 1}};
constexpr const char* kApUrl = "http://192.168.71.1";  // kApSubnets[0]
// Automatic reconnects while a phone is on the portal: every attempt is a scan + connect that
// takes the radio off the AP's channel and competes for internal DMA RAM, which starves the
// portal's sends. Space them out instead of retrying back to back (~3 s apart).
constexpr int64_t kReconnectDelayWithApClientFirstUs = 15 * 1000 * 1000;
constexpr int64_t kReconnectDelayWithApClientStepUs = 5 * 1000 * 1000;
constexpr int64_t kReconnectDelayWithApClientMaxUs = 30 * 1000 * 1000;
constexpr int64_t kReconnectDelayScanBusyUs = 5 * 1000 * 1000;
constexpr int kConnectTimeoutSec = 60;
// Consecutive automatic reconnect attempts before the loop gives up and waits for the
// user. Every attempt is a full radio stop/start/connect cycle, so out of range an
// unbounded loop churns the radio -- and the battery -- forever without ever succeeding.
constexpr int kMaxReconnectAttempts = 10;
// Safety net for a scan that never reports. esp_wifi_stop() and esp_wifi_connect() both
// abort a running scan without delivering WIFI_EVENT_SCAN_DONE, and without this the
// snapshot would latch at kRunning and silently swallow every later scan request.
constexpr int64_t kScanTimeoutUs = 12 * 1000 * 1000;
// esp_wifi_scan_start() is rejected with ESP_ERR_WIFI_STATE while the station is still
// tearing down an association, so give the driver a few short beats to settle.
constexpr int kScanStartAttempts = 5;
constexpr uint32_t kScanStartRetryDelayMs = 100;
constexpr size_t kMaxPortalPayloadLen = 512;
constexpr uint32_t kTransitionTaskStackWords = 8192;
constexpr UBaseType_t kTransitionQueueDepth = 8;
constexpr uint32_t kCallbackTaskStackWords = 6144;
constexpr size_t kMaxPendingCallbacks = 16;
constexpr const char* kPortalApiScanUri = "/api/scan";
constexpr const char* kPortalApiConfigureUri = "/api/configure";
constexpr const char* kPortalApiStatusUri = "/api/status";
constexpr const char* kPortalApiDisconnectUri = "/api/disconnect";
constexpr const char* kPortalApiForgetUri = "/api/forget";
constexpr const char* kPortalIndexJsUri = "/index.js";
constexpr const char* kPortalIndexCssUri = "/index.css";

// Captive-portal frontend, embedded from components/wifi_service/portal/ (built by the Vite app in
// //webserver; run `npm run build` there and copy dist/* into portal/). EMBED_FILES generates the
// _binary_<basename>_{start,end} symbols; the asm labels bind these declarations to them.
// portal_page.html is index.html with index.css and index.js inlined (portal/build_assets.py),
// so a page load is one request. *.gz are gzip -9 copies of the same bytes.
extern const uint8_t kPortalPageStart[] asm("_binary_portal_page_html_start");
extern const uint8_t kPortalPageEnd[] asm("_binary_portal_page_html_end");
extern const uint8_t kPortalPageGzStart[] asm("_binary_portal_page_html_gz_start");
extern const uint8_t kPortalPageGzEnd[] asm("_binary_portal_page_html_gz_end");
extern const uint8_t kIndexJsStart[] asm("_binary_index_js_start");
extern const uint8_t kIndexJsEnd[] asm("_binary_index_js_end");
extern const uint8_t kIndexJsGzStart[] asm("_binary_index_js_gz_start");
extern const uint8_t kIndexJsGzEnd[] asm("_binary_index_js_gz_end");
extern const uint8_t kIndexCssStart[] asm("_binary_index_css_start");
extern const uint8_t kIndexCssEnd[] asm("_binary_index_css_end");
extern const uint8_t kIndexCssGzStart[] asm("_binary_index_css_gz_start");
extern const uint8_t kIndexCssGzEnd[] asm("_binary_index_css_gz_end");

enum class TransitionRequest : uint8_t {
    kStart,
    kStartStation,
    kEnterAccessPoint,
    kDisableAccessPoint,
    kDisconnectStation,
    kStopWifi,
    kStartScan,
    kStationGotIp,
    kStationLost,
    kScanFinished,
};

struct TransitionItem {
    TransitionRequest request = TransitionRequest::kStopWifi;
    const char* reason = nullptr;
};

struct Credentials {
    std::string ssid;
    std::string password;

    bool valid() const { return !ssid.empty(); }
};

bool s_initialized = false;
bool s_stack_initialized = false;

// Soft-AP idle tracking. An AP nobody uses switches itself off after kApIdleOffUs, and only
// an AP that is actually in use (a phone joined, or HTTP traffic recently) holds the
// auto-sleep blocker. LAN clients reach the same httpd, so their requests count as use too.
constexpr int64_t kApIdleOffUs = 10LL * 60 * 1000 * 1000;
constexpr int64_t kApRecentHttpUs = 2LL * 60 * 1000 * 1000;
constexpr uint64_t kApIdleCheckPeriodUs = 30ULL * 1000 * 1000;
std::atomic<int> s_ap_station_count{0};
std::atomic<int64_t> s_ap_last_activity_us{0};
std::atomic<int64_t> s_last_http_us{0};
std::atomic<uint32_t> s_wifi_stop_generation{0};
// Bumped when a kDisableAccessPoint transition finishes, so a Gemini caller
// can wait until the portal and soft-AP are actually down.
std::atomic<uint32_t> s_ap_quiesce_done{0};
std::mutex s_outbound_pause_mutex;
int s_outbound_pause_depth = 0;

bool GeminiOutboundActive()
{
    std::lock_guard<std::mutex> pause(s_outbound_pause_mutex);
    return s_outbound_pause_depth > 0;
}
bool s_outbound_should_restore = false;
std::atomic<bool> s_power_off_requested{false};
esp_timer_handle_t s_ap_idle_timer = nullptr;
StatusJsonDecorator s_status_decorator = nullptr;
void* s_status_decorator_context = nullptr;

void TouchApActivity()
{
    s_ap_last_activity_us.store(esp_timer_get_time());
}

void RefreshApStationCount()
{
    wifi_sta_list_t stations = {};
    const int count = esp_wifi_ap_get_sta_list(&stations) == ESP_OK ? stations.num : 0;
    s_ap_station_count.store(count);
}
bool s_wifi_enabled = true;
bool s_connected = false;
bool s_access_point_mode = false;
bool s_suppress_disconnect_event = false;
bool s_connect_timer_active = false;
bool s_reconnecting = false;
// Consecutive failed automatic reconnects, and whether the loop has stood down. Reset by
// anything that counts as user intent (connect, scan, Wi-Fi toggle) or a successful
// association; see kMaxReconnectAttempts.
int s_reconnect_attempts = 0;
bool s_reconnect_suspended = false;
bool s_persist_active_credentials_on_success = false;
bool s_clear_saved_credentials_on_disconnect = true;
int s_rssi = 0;
std::string s_current_ssid;
std::string s_ip_address;
std::string s_ap_ssid;
std::string s_ap_url = kApUrl;
char s_mdns_host[32] = {};
char s_lan_url[40] = {};
Credentials s_saved_credentials;
KnownNetworkList* s_known = nullptr;
bool s_known_loaded = false;
uint32_t s_got_ip_addr = 0;
bool s_got_ip_pending = false;
uint8_t s_lost_reason = 0;
bool s_lost_pending = false;
uint8_t s_scan_status = 1;
bool s_scan_event_pending = false;
bool s_boot_known_scan = false;
bool s_failover_pending = false;
bool s_failover_used = false;
char s_failover_failed[kKnownSsidMax + 1] = {};
const char* s_transition_reason = "unspecified";
std::atomic<bool> s_ap_transition{false};
std::atomic<bool> s_block_ap_auto_restore{false};
std::atomic<int> s_swallow_sta_disconnect{0};
bool s_hold_ap_after_connect = false;
esp_timer_handle_t s_portal_hold_timer = nullptr;
constexpr int64_t kPortalApHoldUs = 45LL * 1000 * 1000;
Credentials s_active_credentials;
ScanSnapshot s_scan_snapshot = {};
std::mutex s_state_mutex;
std::mutex s_callback_mutex;
std::deque<Event> s_pending_events;
EventHandler s_event_handler = nullptr;
void* s_event_context = nullptr;
ScanDeferProvider s_scan_defer_provider = nullptr;
void* s_scan_defer_context = nullptr;
constexpr int kScanDeferPollMs = 20;
constexpr int kScanDeferMaxMs = 4000;
// A scan queued by page entry is requested just before the screen-change refresh is, so
// the refresh may not have started yet when we first look. Give it this long to appear
// before deciding there is nothing to wait for.
constexpr int kScanDeferStartMs = 400;
// Let the panel finish settling after the refresh reports done before the radio goes on
// air, rather than starting the instant the last transaction completes.
constexpr int kScanDeferSettleMs = 150;
PortalRouteRegistrar s_portal_registrar = nullptr;
void* s_portal_registrar_context = nullptr;
QueueHandle_t s_transition_queue = nullptr;
TaskHandle_t s_transition_task = nullptr;
TaskHandle_t s_callback_task = nullptr;
esp_timer_handle_t s_connect_timer = nullptr;
esp_timer_handle_t s_scan_timeout_timer = nullptr;
esp_timer_handle_t s_reconnect_delay_timer = nullptr;
// Runs the AP-subnet overlap check after GOT_IP on the esp_timer task (3584 B stack) rather than
// on the 2304 B system event task.
esp_timer_handle_t s_ap_subnet_check_timer = nullptr;
// Bumped by every user action and successful connect; a delayed reconnect only fires if the
// generation it was scheduled under is still current. Guarded by s_state_mutex.
uint32_t s_reconnect_generation = 0;
uint32_t s_reconnect_delay_generation = 0;
// Current soft-AP address (esp_ip4_addr_t.addr, network byte order) and its kApSubnets index.
std::atomic<uint32_t> s_ap_ip_addr{0};
std::atomic<int> s_ap_subnet_index{0};
esp_netif_t* s_sta_netif = nullptr;
esp_netif_t* s_ap_netif = nullptr;
httpd_handle_t s_portal_server = nullptr;
esp_event_handler_instance_t s_wifi_event_handler = nullptr;
esp_event_handler_instance_t s_ip_event_handler = nullptr;

void CheckOrAbort(esp_err_t err, const char* operation)
{
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(kTag, "%s failed: %s", operation, esp_err_to_name(err));
        ESP_ERROR_CHECK(err);
    }
}

const char* WifiModeName(wifi_mode_t mode)
{
    switch (mode) {
        case WIFI_MODE_STA:
            return "STA";
        case WIFI_MODE_AP:
            return "AP";
        case WIFI_MODE_APSTA:
            return "APSTA";
        case WIFI_MODE_NAN:
            return "NAN";
        default:
            return "OFF";
    }
}

bool StationAssociated()
{
    wifi_ap_record_t info = {};
    return esp_wifi_sta_get_ap_info(&info) == ESP_OK;
}

void LogInternalHeap(const char* when)
{
    const unsigned internal_free = static_cast<unsigned>(
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    const unsigned largest = static_cast<unsigned>(
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    ESP_LOGI(kTag, "%s: internal_free=%u largest=%u", when, internal_free, largest);
}

void LogWifiTransition(const char* reason, wifi_mode_t before, bool sta_before)
{
    wifi_mode_t after = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&after) != ESP_OK) {
        after = WIFI_MODE_NULL;
    }
    const bool sta_after = StationAssociated();
    ESP_LOGI(kTag, "Wi-Fi %s -> %s reason=%s sta_associated %d -> %d",
             WifiModeName(before), WifiModeName(after),
             reason != nullptr && reason[0] != '\0' ? reason : "unspecified",
             sta_before ? 1 : 0, sta_after ? 1 : 0);
}

UiState BuildUiStateLocked()
{
    return UiState{
        .wifi_enabled = s_wifi_enabled,
        .connected = s_connected,
        .access_point_mode = s_access_point_mode,
        .reconnecting = s_reconnecting,
        .has_saved_credentials =
            s_saved_credentials.valid() || (s_known != nullptr && s_known->count > 0),
        .ssid = s_current_ssid,
        .ip_address = s_ip_address,
        .ap_ssid = s_ap_ssid,
        .ap_url = (s_connected && s_lan_url[0] != '\0') ? std::string(s_lan_url) : s_ap_url,
        .mdns_host = s_mdns_host[0] != '\0' ? std::string(s_mdns_host) + ".local" : std::string(),
        .rssi = s_rssi,
    };
}

void CallbackTask(void*)
{
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        while (true) {
            Event event = {};
            EventHandler handler = nullptr;
            void* context = nullptr;
            {
                std::lock_guard<std::mutex> lock(s_callback_mutex);
                if (s_pending_events.empty()) {
                    break;
                }
                event = std::move(s_pending_events.front());
                s_pending_events.pop_front();
                handler = s_event_handler;
                context = s_event_context;
            }
            if (handler != nullptr) {
                handler(event, context);
            }
        }
    }
}

void Notify(State state, const std::string& detail = {})
{
    if (s_callback_task == nullptr) {
        return;
    }

    Event event = {};
    event.state = state;
    event.detail = detail;
    {
        std::lock_guard<std::mutex> state_lock(s_state_mutex);
        event.ui_state = BuildUiStateLocked();
    }

    {
        std::lock_guard<std::mutex> lock(s_callback_mutex);
        if (s_pending_events.size() >= kMaxPendingCallbacks) {
            s_pending_events.pop_front();
        }
        s_pending_events.push_back(std::move(event));
    }
    xTaskNotifyGive(s_callback_task);
}

std::string BuildApSsid()
{
    uint8_t mac[6] = {};
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));

    char ssid[64] = {};
    std::snprintf(ssid, sizeof(ssid), "%s-%02X%02X%02X",
                  CONFIG_FOLLOWUP_WIFI_AP_PREFIX,
                  mac[3],
                  mac[4],
                  mac[5]);
    return ssid;
}

std::string IpInfoToUrl(esp_netif_t* netif)
{
    if (netif == nullptr) {
        return kApUrl;
    }

    esp_netif_ip_info_t ip_info = {};
    if (esp_netif_get_ip_info(netif, &ip_info) != ESP_OK) {
        return kApUrl;
    }

    char url[32] = {};
    std::snprintf(url, sizeof(url), "http://%u.%u.%u.%u", IP2STR(&ip_info.ip));
    return url;
}

std::string DisconnectReasonToString(uint8_t reason)
{
    switch (static_cast<wifi_err_reason_t>(reason)) {
        case WIFI_REASON_AUTH_FAIL:
            return "AUTH FAILED";
        case WIFI_REASON_NO_AP_FOUND:
            return "AP NOT FOUND";
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
            return "HANDSHAKE TIMEOUT";
        case WIFI_REASON_ASSOC_FAIL:
            return "ASSOC FAILED";
        case WIFI_REASON_BEACON_TIMEOUT:
            return "BEACON TIMEOUT";
        default:
            break;
    }

    char detail[24] = {};
    std::snprintf(detail, sizeof(detail), "REASON %d", reason);
    return detail;
}

void ConfigureAccessPointConfig(const std::string& ap_ssid, wifi_config_t* config)
{
    if (config == nullptr) {
        return;
    }

    *config = {};
    strlcpy(reinterpret_cast<char*>(config->ap.ssid), ap_ssid.c_str(), sizeof(config->ap.ssid));
    config->ap.ssid_len = ap_ssid.size();
    config->ap.channel = 1;
    config->ap.max_connection = 4;
    config->ap.authmode = WIFI_AUTH_OPEN;
    config->ap.pmf_cfg.required = false;
}

void ConfigureStationConfig(const Credentials& credentials, wifi_config_t* config)
{
    if (config == nullptr) {
        return;
    }

    *config = {};
    strlcpy(reinterpret_cast<char*>(config->sta.ssid), credentials.ssid.c_str(),
            sizeof(config->sta.ssid));
    strlcpy(reinterpret_cast<char*>(config->sta.password), credentials.password.c_str(),
            sizeof(config->sta.password));
    config->sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config->sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    config->sta.failure_retry_cnt = 0;
    config->sta.pmf_cfg.capable = true;
    config->sta.pmf_cfg.required = false;
}

bool LoadString(nvs_handle_t handle, const char* key, std::string* out)
{
    if (out == nullptr) {
        return false;
    }

    size_t size = 0;
    esp_err_t err = nvs_get_str(handle, key, nullptr, &size);
    if (err != ESP_OK || size <= 1) {
        out->clear();
        return false;
    }

    std::string value(size, '\0');
    err = nvs_get_str(handle, key, value.data(), &size);
    if (err != ESP_OK) {
        out->clear();
        return false;
    }
    if (!value.empty() && value.back() == '\0') {
        value.pop_back();
    }
    *out = std::move(value);
    return true;
}

KnownNetworkList* KnownList()
{
    if (s_known == nullptr) {
        void* memory = heap_caps_calloc(1, sizeof(KnownNetworkList),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (memory == nullptr) {
            memory = heap_caps_calloc(1, sizeof(KnownNetworkList),
                                      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        s_known = static_cast<KnownNetworkList*>(memory);
    }
    return s_known;
}

uint8_t* KnownBlobBuffer()
{
    static uint8_t* buffer = nullptr;
    if (buffer == nullptr) {
        buffer = static_cast<uint8_t*>(
            heap_caps_malloc(512, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (buffer == nullptr) {
            buffer = static_cast<uint8_t*>(
                heap_caps_malloc(512, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        }
    }
    return buffer;
}

bool LoadKnownBlob(nvs_handle_t handle, KnownNetworkList* list)
{
    size_t size = 0;
    if (nvs_get_blob(handle, "nets", nullptr, &size) != ESP_OK || size == 0 || size > 512) {
        return false;
    }
    uint8_t* bytes = KnownBlobBuffer();
    if (bytes == nullptr || nvs_get_blob(handle, "nets", bytes, &size) != ESP_OK) {
        return false;
    }
    return KnownNetworkListDecode(bytes, size, list);
}

bool StoreKnownBlob(nvs_handle_t handle, const KnownNetworkList* list)
{
    uint8_t* bytes = KnownBlobBuffer();
    size_t written = 0;
    if (bytes == nullptr || !KnownNetworkListEncode(list, bytes, 512, &written)) {
        return false;
    }
    return nvs_set_blob(handle, "nets", bytes, written) == ESP_OK;
}

bool PersistKnownList()
{
    KnownNetworkList* list = KnownList();
    uint8_t* bytes = static_cast<uint8_t*>(
        heap_caps_malloc(512, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (bytes == nullptr) {
        bytes = static_cast<uint8_t*>(
            heap_caps_malloc(512, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    if (list == nullptr || bytes == nullptr) {
        heap_caps_free(bytes);
        return false;
    }
    size_t written = 0;
    char legacy_ssid[kKnownSsidMax + 1] = {};
    char legacy_password[kKnownPasswordMax + 1] = {};
    bool have_legacy = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        // A list that never loaded must not commit an empty blob. That erase is
        // what made a saved network disappear across a restart or a Wi-Fi toggle.
        if (list->count == 0 && !s_known_loaded) {
            heap_caps_free(bytes);
            ESP_LOGW(kTag, "Known-list save skipped; in-memory list was not loaded");
            return false;
        }
        if (!KnownNetworkListEncode(list, bytes, 512, &written)) {
            heap_caps_free(bytes);
            return false;
        }
        const int preferred = KnownNetworkListPreferred(list);
        const int index = preferred >= 0 ? preferred : (list->count > 0 ? 0 : -1);
        if (index >= 0) {
            std::snprintf(legacy_ssid, sizeof(legacy_ssid), "%s", list->items[index].ssid);
            std::snprintf(legacy_password, sizeof(legacy_password), "%s",
                          list->items[index].password);
            have_legacy = true;
        }
    }
    nvs_handle_t handle = 0;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        heap_caps_free(bytes);
        return false;
    }
    bool ok = nvs_set_blob(handle, "nets", bytes, written) == ESP_OK && nvs_commit(handle) == ESP_OK;
    if (ok) {
        // Legacy keys are updated only after the list blob commits, so a power
        // loss cannot drop the list. They stay as a fallback for older firmware.
        if (have_legacy) {
            nvs_set_str(handle, kSsidKey, legacy_ssid);
            nvs_set_str(handle, kPasswordKey, legacy_password);
        } else {
            nvs_erase_key(handle, kSsidKey);
            nvs_erase_key(handle, kPasswordKey);
        }
        ok = nvs_commit(handle) == ESP_OK;
    }
    nvs_close(handle);
    heap_caps_free(bytes);
    if (ok) {
        s_known_loaded = true;
    }
    return ok;
}

void ReloadSavedCredentials()
{
    KnownNetworkList* list = KnownList();
    nvs_handle_t handle = 0;
    if (list != nullptr && nvs_open(kNvsNamespace, NVS_READWRITE, &handle) == ESP_OK) {
        if (LoadKnownBlob(handle, list)) {
            s_known_loaded = true;
        } else {
            std::string legacy_ssid;
            std::string legacy_password;
            LoadString(handle, kSsidKey, &legacy_ssid);
            LoadString(handle, kPasswordKey, &legacy_password);
            if (KnownNetworkListMigrateLegacy(list, legacy_ssid.c_str(),
                                              legacy_password.c_str())) {
                if (StoreKnownBlob(handle, list) && nvs_commit(handle) == ESP_OK) {
                    s_known_loaded = true;
                    ESP_LOGI(kTag, "Migrated the saved Wi-Fi network into the known list");
                }
            }
        }
        nvs_close(handle);
    }
    ESP_LOGI(kTag, "Known networks loaded: %d", list != nullptr ? list->count : 0);

    Credentials preferred = {};
    bool boot_scan = false;
    if (list != nullptr && list->count > 0) {
        const int index = KnownNetworkListPreferred(list);
        if (index >= 0) {
            preferred.ssid = list->items[index].ssid;
            preferred.password = list->items[index].password;
        } else {
            boot_scan = true;
        }
    } else {
        preferred.ssid = CONFIG_FOLLOWUP_WIFI_STA_SSID;
        preferred.password = CONFIG_FOLLOWUP_WIFI_STA_PASSWORD;
    }

    std::lock_guard<std::mutex> lock(s_state_mutex);
    s_boot_known_scan = boot_scan;
    s_saved_credentials = std::move(preferred);
    if (!s_active_credentials.valid()) {
        s_active_credentials = s_saved_credentials;
    }
}

bool LoadWifiEnabledFromNvs()
{
    nvs_handle_t handle = 0;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return true;
    }
    uint8_t enabled = 1;
    const esp_err_t err = nvs_get_u8(handle, kEnabledKey, &enabled);
    nvs_close(handle);
    return err != ESP_OK || enabled != 0;
}

void SaveWifiEnabledToNvs(bool enabled)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, kEnabledKey, enabled ? 1 : 0);
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Failed to save the Wi-Fi switch: %s", esp_err_to_name(err));
    }
}

bool SaveCredentials(const std::string& ssid, const std::string& password)
{
    KnownNetworkList* list = KnownList();
    if (list == nullptr) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        if (KnownNetworkListAddOrUpdate(list, ssid.c_str(), password.c_str()) ==
            KnownAddResult::kRejected) {
            return false;
        }
    }
    if (!PersistKnownList()) {
        ESP_LOGE(kTag, "Failed to save the known Wi-Fi list");
        return false;
    }
    std::lock_guard<std::mutex> lock(s_state_mutex);
    s_saved_credentials = Credentials{.ssid = ssid, .password = password};
    return true;
}

bool ClearCredentialsFromNvs()
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to open NVS to clear Wi-Fi credentials: %s", esp_err_to_name(err));
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        if (KnownList() != nullptr) {
            KnownNetworkListClear(KnownList());
        }
    }
    if (!PersistKnownList()) {
        nvs_close(handle);
        return false;
    }
    err = nvs_erase_key(handle, kSsidKey);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        esp_err_t password_err = nvs_erase_key(handle, kPasswordKey);
        if (password_err != ESP_OK && password_err != ESP_ERR_NVS_NOT_FOUND) {
            err = password_err;
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to clear Wi-Fi credentials: %s", esp_err_to_name(err));
        return false;
    }

    std::lock_guard<std::mutex> lock(s_state_mutex);
    s_saved_credentials = {};
    return true;
}

Credentials ResolveStationCredentialsLocked()
{
    return s_active_credentials.valid() ? s_active_credentials : s_saved_credentials;
}

void UpdateAccessPointIdentity()
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    s_ap_ssid = BuildApSsid();
    const ApSubnet& subnet = kApSubnets[s_ap_subnet_index.load()];
    char url[32];
    std::snprintf(url, sizeof(url), "http://%u.%u.%u.%u", subnet.a, subnet.b, subnet.c, subnet.d);
    s_ap_url = url;
    if (s_mdns_host[0] == '\0') {
        uint8_t mac[6] = {};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        std::snprintf(s_mdns_host, sizeof(s_mdns_host), "followup-%02x%02x%02x", mac[3], mac[4],
                      mac[5]);
    }
}

std::atomic<uint32_t> s_mdns_ip{0};
std::atomic<bool> s_mdns_wanted{false};
TaskHandle_t s_mdns_task = nullptr;

void StartMdnsResponder();

void EnsureMdns(uint32_t ip_nbo)
{
    if (s_mdns_host[0] == '\0') {
        UpdateAccessPointIdentity();
    }
    s_mdns_ip.store(ip_nbo);
    s_mdns_wanted.store(ip_nbo != 0);
    StartMdnsResponder();
}

void StopCaptiveDns();  // defined below, near the captive-portal handlers
void ScheduleDelayedReconnect(int64_t delay_us);

void StopConfigPortal()
{
    StopCaptiveDns();
    if (s_portal_server == nullptr) {
        return;
    }
    httpd_stop(s_portal_server);
    s_portal_server = nullptr;
}

std::string UrlDecode(const std::string& value)
{
    std::string decoded;
    decoded.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '+') {
            decoded.push_back(' ');
            continue;
        }
        if (value[i] == '%' && i + 2 < value.size()) {
            char hex[3] = {value[i + 1], value[i + 2], '\0'};
            char* end = nullptr;
            long parsed = std::strtol(hex, &end, 16);
            if (end != nullptr && *end == '\0') {
                decoded.push_back(static_cast<char>(parsed));
                i += 2;
                continue;
            }
        }
        decoded.push_back(value[i]);
    }
    return decoded;
}

const char* AuthModeToString(wifi_auth_mode_t auth_mode)
{
    switch (auth_mode) {
        case WIFI_AUTH_OPEN:
            return "OPEN";
        case WIFI_AUTH_WEP:
            return "WEP";
        case WIFI_AUTH_WPA_PSK:
            return "WPA-PSK";
        case WIFI_AUTH_WPA2_PSK:
            return "WPA2-PSK";
        case WIFI_AUTH_WPA_WPA2_PSK:
            return "WPA/WPA2-PSK";
        case WIFI_AUTH_WPA3_PSK:
            return "WPA3-PSK";
        case WIFI_AUTH_WPA2_WPA3_PSK:
            return "WPA2/WPA3-PSK";
        default:
            return "UNKNOWN";
    }
}

std::string ReadRequestBody(httpd_req_t* request)
{
    if (request == nullptr || request->content_len <= 0) {
        return {};
    }

    std::string body(static_cast<size_t>(request->content_len), '\0');
    size_t offset = 0;
    while (offset < body.size()) {
        const int received = httpd_req_recv(request, body.data() + offset, body.size() - offset);
        if (received <= 0) {
            return {};
        }
        offset += static_cast<size_t>(received);
    }
    return body;
}

std::string JsonString(cJSON* root)
{
    if (root == nullptr) {
        return "{}";
    }
    char* raw = cJSON_PrintUnformatted(root);
    if (raw == nullptr) {
        return "{}";
    }
    std::string json(raw);
    cJSON_free(raw);
    return json;
}

void LogPortalRequest(httpd_req_t* request, int status, size_t bytes, esp_err_t err,
                      const char* note = "");

esp_err_t SendJsonResponse(httpd_req_t* request, int status_code, cJSON* root)
{
    if (request == nullptr) {
        if (root != nullptr) {
            cJSON_Delete(root);
        }
        return ESP_FAIL;
    }

    const std::string payload = JsonString(root);
    if (root != nullptr) {
        cJSON_Delete(root);
    }

    switch (status_code) {
        case 200:
            httpd_resp_set_status(request, HTTPD_200);
            break;
        case 400:
            httpd_resp_set_status(request, HTTPD_400);
            break;
        default:
            httpd_resp_set_status(request, HTTPD_500);
            break;
    }
    httpd_resp_set_type(request, "application/json; charset=utf-8");
    const esp_err_t err = httpd_resp_send(request, payload.c_str(), payload.size());
    LogPortalRequest(request, status_code, payload.size(), err);
    return err;
}

cJSON* BuildStatusJson(const UiState& ui_state, const ScanSnapshot* scan_snapshot,
                       bool include_networks, const char* message, bool success)
{
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "success", success);
    cJSON_AddStringToObject(root, "message", message != nullptr ? message : "");
    cJSON_AddBoolToObject(root, "wifi_enabled", ui_state.wifi_enabled);
    cJSON_AddBoolToObject(root, "connected", ui_state.connected);
    cJSON_AddBoolToObject(root, "access_point_mode", ui_state.access_point_mode);
    cJSON_AddBoolToObject(root, "has_saved_credentials", ui_state.has_saved_credentials);
    cJSON_AddStringToObject(root, "ssid", ui_state.ssid.c_str());
    if (KnownList() != nullptr) {
        cJSON* saved = cJSON_AddArrayToObject(root, "saved");
        std::lock_guard<std::mutex> lock(s_state_mutex);
        for (int index = 0; index < KnownList()->count; ++index) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "ssid", KnownList()->items[index].ssid);
            cJSON_AddBoolToObject(item, "connected",
                                  ui_state.connected && ui_state.ssid == KnownList()->items[index].ssid);
            cJSON_AddItemToArray(saved, item);
        }
    }
    cJSON_AddNumberToObject(root, "rssi", ui_state.rssi);
    cJSON_AddStringToObject(root, "ip_address", ui_state.ip_address.c_str());
    cJSON_AddStringToObject(root, "ap_ssid", ui_state.ap_ssid.c_str());
    cJSON_AddStringToObject(root, "ap_url", ui_state.ap_url.c_str());
    cJSON_AddStringToObject(root, "mdns_host", ui_state.mdns_host.c_str());
    if (ui_state.access_point_mode) {
        const int64_t idle_s =
            (esp_timer_get_time() - s_ap_last_activity_us.load()) / (1000 * 1000);
        cJSON_AddNumberToObject(root, "ap_station_count", s_ap_station_count.load());
        cJSON_AddNumberToObject(root, "ap_idle_s", static_cast<double>(idle_s));
        cJSON_AddNumberToObject(root, "ap_auto_off_s", static_cast<double>(kApIdleOffUs / 1000000));
    }
    if (s_status_decorator != nullptr) {
        s_status_decorator(root, s_status_decorator_context);
    }
    if (scan_snapshot != nullptr) {
        cJSON_AddBoolToObject(root, "scan_in_progress",
                              scan_snapshot->state == ScanState::kRunning);
    }

    if (include_networks) {
        cJSON* networks = cJSON_AddArrayToObject(root, "networks");
        if (scan_snapshot != nullptr) {
            for (const ScannedNetwork& network : scan_snapshot->networks) {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "ssid", network.ssid.c_str());
                cJSON_AddNumberToObject(item, "rssi", network.rssi);
                cJSON_AddNumberToObject(item, "encryption_type",
                                        static_cast<int>(network.auth_mode));
                cJSON_AddBoolToObject(item, "is_open", network.IsOpen());
                cJSON_AddStringToObject(item, "security", AuthModeToString(network.auth_mode));
                cJSON_AddItemToArray(networks, item);
            }
        }
    }

    return root;
}

esp_err_t RegisterRoute(httpd_handle_t server, const httpd_uri_t* handler)
{
    if (server == nullptr || handler == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t err = httpd_register_uri_handler(server, handler);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to register Wi-Fi route %s [%d]: %s",
                 handler->uri != nullptr ? handler->uri : "<null>",
                 static_cast<int>(handler->method),
                 esp_err_to_name(err));
    }
    return err;
}

// --- Captive portal --------------------------------------------------------------------------
// A minimal DNS server answers the OS connectivity-check names (captive_dns.h) with the AP IP
// (kApSubnets, normally 192.168.71.1) and NXDOMAIN for everything else. While the setup
// AP is up, an httpd 404 handler 302-redirects any
// unrecognised request (the OS connectivity probes) to the portal.
// Together these make phones/laptops auto-pop the "Sign in to network" browser on join, instead of
// the user having to type the IP.

constexpr uint16_t kCaptiveDnsPort = 53;

// The DNS task is created once, with its stack in PSRAM, and then lives for the rest of the boot:
// it opens its socket while the portal is wanted and closes it (and idles) when it isn't. That
// moves the 4 KB stack it used to take out of internal RAM, and a quick Stop/Start (AP restart)
// can no longer race a self-deleting task. The task only does socket I/O and logging, never flash
// writes, so a PSRAM stack is safe.
TaskHandle_t s_dns_task = nullptr;
std::atomic<bool> s_dns_wanted{false};
constexpr uint32_t kDnsTaskStack = 5120;  // PSRAM, so headroom is free

// Portal diagnostics, logged at INFO so a serial capture shows whether a phone ever reaches us.
std::atomic<uint32_t> s_diag_dns_queries{0};
std::atomic<uint32_t> s_diag_dns_captive{0};
std::atomic<uint32_t> s_diag_http_requests{0};
std::atomic<uint32_t> s_diag_http_open{0};
std::atomic<int> s_diag_http_live{0};
constexpr uint32_t kDiagLogFirstDnsQueries = 15;
constexpr int64_t kDiagHeartbeatUs = 10 * 1000 * 1000;

enum class PortalDiagReason : int { kNone = 0, kPortalStarted, kApClientJoined, kApClientLeft };
std::atomic<int> s_diag_pending{0};  // bitmask of PortalDiagReason, consumed by the DNS task

// Heap snapshots are logged only from the captive DNS task (PSRAM stack, 4 KB), never from the
// small event/transition task stacks that observe the events.
void RequestPortalHeartbeat(PortalDiagReason reason)
{
    s_diag_pending.fetch_or(1 << static_cast<int>(reason), std::memory_order_relaxed);
}

void LogPortalHeartbeat(const char* reason)
{
    wifi_sta_list_t stations = {};
    const int sta_count = esp_wifi_ap_get_sta_list(&stations) == ESP_OK ? stations.num : -1;
    const portal_net::SendCounters sends = portal_net::GetSendCounters();
    char heap[256];
    portal_net::FormatHeap(heap, sizeof(heap));
    ESP_LOGI(kTag,
             "Portal diag (%s): ap_clients=%d dns_queries=%lu captive_answers=%lu http_conns=%lu "
             "live=%d http_requests=%lu send_failed=%lu slow_sends=%lu | %s",
             reason, sta_count, static_cast<unsigned long>(s_diag_dns_queries.load()),
             static_cast<unsigned long>(s_diag_dns_captive.load()),
             static_cast<unsigned long>(s_diag_http_open.load()), s_diag_http_live.load(),
             static_cast<unsigned long>(s_diag_http_requests.load()),
             static_cast<unsigned long>(sends.responses_failed),
             static_cast<unsigned long>(sends.slow_sends), heap);
}

void LogPortalRequest(httpd_req_t* request, int status, size_t bytes, esp_err_t err,
                      const char* note)
{
    const uint32_t n = s_diag_http_requests.fetch_add(1) + 1;
    char host[64] = {};
    if (httpd_req_get_hdr_value_str(request, "Host", host, sizeof(host)) != ESP_OK) {
        std::snprintf(host, sizeof(host), "-");
    }
    ESP_LOGI(kTag, "HTTP #%lu fd=%d %s %s host=%s -> %d bytes=%u send=%s %s",
             static_cast<unsigned long>(n), httpd_req_to_sockfd(request),
             http_method_str(static_cast<http_method>(request->method)), request->uri, host,
             status, static_cast<unsigned>(bytes), esp_err_to_name(err), note);
}

esp_err_t OnPortalSocketOpen(httpd_handle_t server, int sockfd)
{
    s_diag_http_open.fetch_add(1);
    const int live = s_diag_http_live.fetch_add(1) + 1;
    s_last_http_us.store(esp_timer_get_time());
    TouchApActivity();
    sockaddr_in6 peer = {};
    socklen_t peer_len = sizeof(peer);
    char peer_text[48] = "?";
    if (getpeername(sockfd, reinterpret_cast<sockaddr*>(&peer), &peer_len) == 0) {
        if (peer.sin6_family == AF_INET) {
            inet_ntoa_r(reinterpret_cast<sockaddr_in*>(&peer)->sin_addr, peer_text,
                        sizeof(peer_text));
        } else {
            inet6_ntoa_r(peer.sin6_addr, peer_text, sizeof(peer_text));
        }
    }
    // Every response on this session (pages, JSON, redirects, /api/logs) goes out through the
    // bounded, chunked sender, which resets the connection if it can't be delivered.
    const esp_err_t err = portal_net::AttachRobustSend(server, sockfd);
    ESP_LOGI(kTag, "HTTP conn open fd=%d peer=%s live=%d robust_send=%s", sockfd, peer_text, live,
             esp_err_to_name(err));
    return ESP_OK;
}

void OnPortalSocketClose(httpd_handle_t, int sockfd)
{
    const int live = s_diag_http_live.fetch_sub(1) - 1;
    s_last_http_us.store(esp_timer_get_time());
    TouchApActivity();
    ESP_LOGI(kTag, "HTTP conn close fd=%d live=%d", sockfd, live);
    close(sockfd);  // a custom close_fn owns closing the socket
}

int OpenCaptiveDnsSocket()
{
    const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        ESP_LOGW(kTag, "Captive DNS socket create failed: errno=%d", errno);
        return -1;
    }
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kCaptiveDnsPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ESP_LOGW(kTag, "Captive DNS bind failed: errno=%d", errno);
        close(fd);
        return -1;
    }
    timeval tv = {};
    tv.tv_sec = 1;  // wake periodically so a stop request is observed promptly
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ESP_LOGI(kTag, "Captive DNS listening on UDP %u (fd=%d)", kCaptiveDnsPort, fd);
    return fd;
}

void CaptiveDnsTask(void*)
{
    uint8_t rx[512];
    uint8_t tx[512];
    int fd = -1;
    int64_t next_heartbeat_us = 0;
    for (;;) {
        const bool wanted = s_dns_wanted.load(std::memory_order_relaxed);
        if (!wanted && fd >= 0) {
            close(fd);
            fd = -1;
            ESP_LOGI(kTag, "Captive DNS stopped");
        }
        if (!wanted) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);  // StartCaptiveDns() wakes us
            continue;
        }
        if (fd < 0) {
            fd = OpenCaptiveDnsSocket();
            if (fd < 0) {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));  // retry (e.g. port still in use)
                continue;
            }
            next_heartbeat_us = esp_timer_get_time() + kDiagHeartbeatUs;
        }

        const int pending = s_diag_pending.exchange(0, std::memory_order_relaxed);
        if (pending & (1 << static_cast<int>(PortalDiagReason::kPortalStarted))) {
            LogPortalHeartbeat("portal started");
        }
        if (pending & (1 << static_cast<int>(PortalDiagReason::kApClientJoined))) {
            LogPortalHeartbeat("AP client joined");
        }
        if (pending & (1 << static_cast<int>(PortalDiagReason::kApClientLeft))) {
            LogPortalHeartbeat("AP client left");
        }
        if (esp_timer_get_time() >= next_heartbeat_us) {
            LogPortalHeartbeat("periodic");
            next_heartbeat_us = esp_timer_get_time() + kDiagHeartbeatUs;
        }
        sockaddr_in client = {};
        socklen_t client_len = sizeof(client);
        const int len = recvfrom(fd, rx, sizeof(rx), 0, reinterpret_cast<sockaddr*>(&client),
                                 &client_len);
        if (len < 12) {
            continue;  // recv timeout (SO_RCVTIMEO) or a malformed/too-short query
        }

        const uint32_t ap_ip = s_ap_ip_addr.load(std::memory_order_relaxed);  // network order
        const uint8_t portal_ip[4] = {static_cast<uint8_t>(ap_ip), static_cast<uint8_t>(ap_ip >> 8),
                                      static_cast<uint8_t>(ap_ip >> 16),
                                      static_cast<uint8_t>(ap_ip >> 24)};
        const captive_dns::Result reply =
            captive_dns::BuildResponse(rx, len, tx, sizeof(tx), portal_ip);
        if (reply.verdict == captive_dns::Verdict::kDrop) {
            continue;
        }

        const uint32_t query_number = s_diag_dns_queries.fetch_add(1) + 1;
        const bool captive_host = reply.verdict != captive_dns::Verdict::kNxDomain;
        if (captive_host) {
            s_diag_dns_captive.fetch_add(1);
        }
        // Always log the connectivity-check names (captive.apple.com & co.: few, and the ones
        // that matter for the "Sign in" sheet); sample the NXDOMAIN background noise.
        if (captive_host || query_number <= kDiagLogFirstDnsQueries || query_number % 50 == 0) {
            char from[16] = {};
            inet_ntoa_r(client.sin_addr, from, sizeof(from));
            char answer[16];
            std::snprintf(answer, sizeof(answer), "%u.%u.%u.%u", portal_ip[0], portal_ip[1],
                          portal_ip[2], portal_ip[3]);
            ESP_LOGI(kTag, "DNS #%lu from %s qtype=%u %.96s -> %s",
                     static_cast<unsigned long>(query_number), from,
                     static_cast<unsigned>(reply.qtype), reply.name,
                     reply.verdict == captive_dns::Verdict::kAnswerA
                         ? answer
                         : captive_dns::VerdictName(reply.verdict));
        }

        sendto(fd, tx, reply.length, 0, reinterpret_cast<sockaddr*>(&client), client_len);
    }
}

void StartCaptiveDns()
{
    s_dns_wanted.store(true, std::memory_order_relaxed);
    if (s_dns_task != nullptr) {
        xTaskNotifyGive(s_dns_task);
        return;
    }
    if (xTaskCreatePinnedToCoreWithCaps(CaptiveDnsTask, "captive_dns", kDnsTaskStack, nullptr, 5,
                                        &s_dns_task, tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
        ESP_LOGI(kTag, "Captive DNS task started (stack %lu B in PSRAM)",
                 static_cast<unsigned long>(kDnsTaskStack));
        return;
    }
    // No PSRAM (or it is full): fall back to an internal-RAM stack, as before.
    if (xTaskCreate(CaptiveDnsTask, "captive_dns", kDnsTaskStack, nullptr, 5, &s_dns_task) ==
        pdPASS) {
        ESP_LOGW(kTag, "Captive DNS task started with an internal-RAM stack (PSRAM alloc failed)");
        return;
    }
    s_dns_task = nullptr;
    s_dns_wanted.store(false, std::memory_order_relaxed);
    ESP_LOGW(kTag, "Captive DNS task create failed");
}

void StopCaptiveDns()
{
    // The task notices on its next recv timeout (<= 1 s), closes the socket and idles.
    s_dns_wanted.store(false, std::memory_order_relaxed);
}

// Answers A queries for followup-xxxxxx.local. The IDF mDNS component is not in this
// tree, so this is the whole responder: one UDP socket, one hostname, the station address.
bool MdnsNameMatches(const uint8_t* msg, int len, int* name_end)
{
    if (s_mdns_host[0] == '\0' || len < 16) {
        return false;
    }
    const char* host = s_mdns_host;
    const size_t host_len = std::strlen(host);
    int i = 12;
    if (i >= len || msg[i] != host_len) {
        return false;
    }
    ++i;
    if (i + static_cast<int>(host_len) + 7 > len) {
        return false;
    }
    if (std::memcmp(msg + i, host, host_len) != 0) {
        return false;
    }
    i += static_cast<int>(host_len);
    if (msg[i] != 5 || std::memcmp(msg + i + 1, "local", 5) != 0 || msg[i + 6] != 0) {
        return false;
    }
    *name_end = i + 7;
    return true;
}

int BuildMdnsAnswer(const uint8_t* query, int query_len, int name_end, uint32_t ip_nbo,
                    uint8_t* out, int out_cap)
{
    if (name_end + 4 > query_len || name_end + 16 > out_cap) {
        return 0;
    }
    const uint16_t qtype = static_cast<uint16_t>((query[name_end] << 8) | query[name_end + 1]);
    if (qtype != 1 && qtype != 255) {
        return 0;
    }
    const int question = name_end + 4;
    if (question > out_cap - 16) {
        return 0;
    }
    std::memcpy(out, query, static_cast<size_t>(question));
    out[2] = 0x84;
    out[3] = 0x00;
    out[4] = 0;
    out[5] = 1;
    out[6] = 0;
    out[7] = 1;
    out[8] = 0;
    out[9] = 0;
    out[10] = 0;
    out[11] = 0;
    int n = question;
    out[n++] = 0xC0;
    out[n++] = 12;
    out[n++] = 0;
    out[n++] = 1;
    out[n++] = 0x80;
    out[n++] = 0x01;
    out[n++] = 0;
    out[n++] = 0;
    out[n++] = 0;
    out[n++] = 120;
    out[n++] = 0;
    out[n++] = 4;
    std::memcpy(out + n, &ip_nbo, 4);
    n += 4;
    return n;
}

void MdnsTask(void*)
{
    uint8_t rx[512];
    uint8_t tx[512];
    int fd = -1;
    uint32_t joined = 0;
    for (;;) {
        const bool wanted = s_mdns_wanted.load(std::memory_order_relaxed);
        const uint32_t ip = s_mdns_ip.load(std::memory_order_relaxed);
        if (!wanted || ip == 0) {
            if (fd >= 0) {
                close(fd);
                fd = -1;
                joined = 0;
                ESP_LOGI(kTag, "mDNS stopped");
            }
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (fd < 0) {
            fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (fd < 0) {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
                continue;
            }
            int yes = 1;
            (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
            sockaddr_in addr = {};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(5353);
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
            if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
                ESP_LOGW(kTag, "mDNS bind failed errno=%d", errno);
                close(fd);
                fd = -1;
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
                continue;
            }
            timeval tv = {};
            tv.tv_sec = 1;
            (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            ESP_LOGI(kTag, "mDNS listening for %s.local", s_mdns_host);
        }
        if (joined != ip) {
            ip_mreq group = {};
            group.imr_multiaddr.s_addr = htonl(0xE00000FB);  // 224.0.0.251
            group.imr_interface.s_addr = ip;
            if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &group, sizeof(group)) == 0) {
                joined = ip;
            }
        }
        sockaddr_in from = {};
        socklen_t from_len = sizeof(from);
        const int n = recvfrom(fd, rx, sizeof(rx), 0, reinterpret_cast<sockaddr*>(&from), &from_len);
        if (n < 12) {
            continue;
        }
        if ((rx[2] & 0x80) != 0) {
            continue;  // already a response
        }
        int name_end = 0;
        if (!MdnsNameMatches(rx, n, &name_end)) {
            continue;
        }
        const int answer = BuildMdnsAnswer(rx, n, name_end, ip, tx, sizeof(tx));
        if (answer <= 0) {
            continue;
        }
        const uint16_t qclass =
            static_cast<uint16_t>((rx[name_end + 2] << 8) | rx[name_end + 3]);
        sockaddr_in dest = from;
        if ((qclass & 0x8000) == 0) {
            dest.sin_addr.s_addr = htonl(0xE00000FB);
            dest.sin_port = htons(5353);
        }
        (void)sendto(fd, tx, answer, 0, reinterpret_cast<sockaddr*>(&dest), sizeof(dest));
        ESP_LOGI(kTag, "mDNS answer %s.local", s_mdns_host);
    }
}

void StartMdnsResponder()
{
    if (s_mdns_task != nullptr) {
        xTaskNotifyGive(s_mdns_task);
        return;
    }
    if (xTaskCreatePinnedToCoreWithCaps(MdnsTask, "mdns", 4096, nullptr, 4, &s_mdns_task,
                                        tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
        ESP_LOGI(kTag, "mDNS task started (stack 4096 B in PSRAM)");
        return;
    }
    s_mdns_task = nullptr;
    s_mdns_wanted.store(false);
    ESP_LOGW(kTag, "mDNS task create failed");
}

bool IconRequest(const char* uri)
{
    return uri != nullptr &&
           (std::strstr(uri, "favicon") != nullptr || std::strstr(uri, "apple-touch-icon") != nullptr);
}

esp_err_t SendNoContent(httpd_req_t* request, const char* type)
{
    httpd_resp_set_status(request, "204 No Content");
    httpd_resp_set_hdr(request, "Connection", "close");
    httpd_resp_set_type(request, type);
    const esp_err_t err = httpd_resp_send(request, nullptr, 0);
    if (err == ESP_OK) {
        httpd_sess_trigger_close(request->handle, httpd_req_to_sockfd(request));
    }
    return err;
}

esp_err_t HandleCaptivePortalRedirect(httpd_req_t* request, httpd_err_code_t)
{
    // Icon probes must not become another copy of the 29 KB page, and they must not
    // sit on a session. A 204 answers them and frees the socket.
    if (request != nullptr && IconRequest(request->uri)) {
        return SendNoContent(request, "image/png");
    }
    bool access_point = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        access_point = s_access_point_mode;
    }
    // On the LAN the portal is this server. Unknown paths are a plain 404, not a
    // redirect to the setup AP address.
    if (!access_point) {
        httpd_resp_set_status(request, "404 Not Found");
        httpd_resp_set_type(request, "text/plain");
        return httpd_resp_send(request, "not found", HTTPD_RESP_USE_STRLEN);
    }
    httpd_resp_set_status(request, "302 Found");
    const uint32_t ap_ip = s_ap_ip_addr.load(std::memory_order_relaxed);  // network order
    char location[32];  // httpd keeps the pointer until the send below
    std::snprintf(location, sizeof(location), "http://%u.%u.%u.%u/", static_cast<unsigned>(ap_ip & 0xff),
                  static_cast<unsigned>((ap_ip >> 8) & 0xff), static_cast<unsigned>((ap_ip >> 16) & 0xff),
                  static_cast<unsigned>(ap_ip >> 24));
    httpd_resp_set_hdr(request, "Location", location);
    // The connectivity-check hostnames resolve to us, so phones aim their probes (and any other
    // HTTP that reaches us) at this server. Don't let those keep-alive sockets
    // squat on the small session table: close each redirected connection once it is answered.
    httpd_resp_set_hdr(request, "Connection", "close");
    const esp_err_t err = httpd_resp_send(request, "", 0);
    LogPortalRequest(request, 302, 0, err);
    // Only queue the close after a successful send. On failure httpd deletes the session itself
    // straight away, and a queued close could then hit a new connection reusing that slot.
    if (err == ESP_OK) {
        httpd_sess_trigger_close(request->handle, httpd_req_to_sockfd(request));
    }
    return err;
}

struct PortalAsset {
    const uint8_t* identity_start;
    const uint8_t* identity_end;
    const uint8_t* gzip_start;
    const uint8_t* gzip_end;
    const char* content_type;
    const char* cache_control;
    uint32_t etag_crc;  // Lazily computed over the gzip bytes; httpd is single-threaded.
};

// The page carries everything, so revalidate it (a 304 is a few hundred bytes) rather than risk
// a stale UI after a firmware update. index.js / index.css are only fetched by a page cached
// before the inlining; let those sit in the browser cache for a day.
PortalAsset s_portal_page = {kPortalPageStart, kPortalPageEnd, kPortalPageGzStart,
                             kPortalPageGzEnd, "text/html; charset=utf-8", "no-cache", 0};
PortalAsset s_portal_js = {kIndexJsStart, kIndexJsEnd, kIndexJsGzStart, kIndexJsGzEnd,
                           "application/javascript; charset=utf-8", "public, max-age=86400", 0};
PortalAsset s_portal_css = {kIndexCssStart, kIndexCssEnd, kIndexCssGzStart, kIndexCssGzEnd,
                            "text/css; charset=utf-8", "public, max-age=86400", 0};

bool RequestAcceptsGzip(httpd_req_t* request, bool* header_missing)
{
    if (header_missing != nullptr) {
        *header_missing = false;
    }
    char accept[96] = {};
    // A truncated value (ESP_ERR_HTTPD_RESULT_TRUNC) still holds the first 95 bytes.
    const esp_err_t err = httpd_req_get_hdr_value_str(request, "Accept-Encoding", accept,
                                                      sizeof(accept));
    if (err != ESP_OK && err != ESP_ERR_HTTPD_RESULT_TRUNC) {
        if (header_missing != nullptr) {
            *header_missing = true;
        }
        return false;
    }
    for (char* c = accept; *c != '\0'; ++c) {
        *c = static_cast<char>(std::tolower(static_cast<unsigned char>(*c)));
    }
    return std::strstr(accept, "gzip") != nullptr;
}

esp_err_t SendEmbeddedAsset(httpd_req_t* request, PortalAsset* asset)
{
    bool header_missing = false;
    bool gzip = RequestAcceptsGzip(request, &header_missing);
    // The setup page is precompressed. iOS often omits Accept-Encoding on the first
    // captive load and still decodes Content-Encoding: gzip. An explicit header that
    // does not list gzip gets the identity body.
    if (!gzip && header_missing) {
        gzip = true;
    }
    const uint8_t* start = gzip ? asset->gzip_start : asset->identity_start;
    const uint8_t* end = gzip ? asset->gzip_end : asset->identity_end;
    const ssize_t length = end > start ? end - start : 0;

    if (asset->etag_crc == 0) {
        asset->etag_crc = esp_rom_crc32_le(0, asset->gzip_start,
                                           static_cast<uint32_t>(asset->gzip_end - asset->gzip_start));
    }
    char etag[24];
    std::snprintf(etag, sizeof(etag), "\"%08lx-%s\"", static_cast<unsigned long>(asset->etag_crc),
                  gzip ? "gz" : "id");

    httpd_resp_set_type(request, asset->content_type);
    httpd_resp_set_hdr(request, "Cache-Control", asset->cache_control);
    httpd_resp_set_hdr(request, "ETag", etag);
    httpd_resp_set_hdr(request, "Vary", "Accept-Encoding");

    char if_none_match[32] = {};
    if (httpd_req_get_hdr_value_str(request, "If-None-Match", if_none_match,
                                    sizeof(if_none_match)) == ESP_OK &&
        std::strcmp(if_none_match, etag) == 0) {
        httpd_resp_set_status(request, "304 Not Modified");
        const esp_err_t err = httpd_resp_send(request, nullptr, 0);
        LogPortalRequest(request, 304, 0, err, gzip ? "enc=gzip" : "enc=identity");
        return err;
    }

    httpd_resp_set_status(request, HTTPD_200);
    if (gzip) {
        httpd_resp_set_hdr(request, "Content-Encoding", "gzip");
    }
    // One small chunk at a time. The socket override also caps each write at 1 KB and
    // backs off on EAGAIN, so a 29 KB identity body is not pushed as one DMA burst.
    constexpr size_t kChunk = 1024;
    size_t sent = 0;
    esp_err_t err = ESP_OK;
    while (sent < static_cast<size_t>(length)) {
        const size_t n = std::min(kChunk, static_cast<size_t>(length) - sent);
        err = httpd_resp_send_chunk(request, reinterpret_cast<const char*>(start + sent), n);
        if (err != ESP_OK) {
            break;
        }
        sent += n;
        if (sent < static_cast<size_t>(length)) {
            vTaskDelay(1);
        }
    }
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(request, nullptr, 0);
    }
    LogPortalRequest(request, 200, static_cast<size_t>(length), err,
                     gzip ? "enc=gzip" : "enc=identity");
    return err;
}

esp_err_t HandlePortalIcon(httpd_req_t* request)
{
    return SendNoContent(request, "image/png");
}

esp_err_t HandlePortalRoot(httpd_req_t* request)
{
    return SendEmbeddedAsset(request, &s_portal_page);
}

esp_err_t HandlePortalIndexJs(httpd_req_t* request)
{
    return SendEmbeddedAsset(request, &s_portal_js);
}

esp_err_t HandlePortalIndexCss(httpd_req_t* request)
{
    return SendEmbeddedAsset(request, &s_portal_css);
}

esp_err_t HandlePortalStatus(httpd_req_t* request)
{
    const UiState ui_state = GetUiState();
    const ScanSnapshot snapshot = GetScanSnapshot();
    return SendJsonResponse(request, 200,
                            BuildStatusJson(ui_state, &snapshot, true,
                                            ui_state.connected ? "Connected" : "Not connected",
                                            true));
}

esp_err_t HandlePortalScan(httpd_req_t* request)
{
    const UiState ui_state = GetUiState();
    const ScanSnapshot snapshot = GetScanSnapshot();
    if (snapshot.state == ScanState::kRunning) {
        return SendJsonResponse(request, 200,
                                BuildStatusJson(ui_state, &snapshot, true,
                                                "Scanning for networks", true));
    }
    if (snapshot.state == ScanState::kComplete) {
        return SendJsonResponse(request, 200,
                                BuildStatusJson(ui_state, &snapshot, true,
                                                "Network scan complete", true));
    }
    if (!StartNetworkScan()) {
        return SendJsonResponse(request, 500,
                                BuildStatusJson(ui_state, nullptr, true,
                                                "Scan failed", false));
    }
    const UiState running_ui_state = GetUiState();
    const ScanSnapshot running_snapshot = GetScanSnapshot();
    return SendJsonResponse(request, 200,
                            BuildStatusJson(running_ui_state, &running_snapshot, true,
                                            "Scanning for networks", true));
}

esp_err_t HandlePortalConfigure(httpd_req_t* request)
{
    if (request == nullptr ||
        request->content_len <= 0 ||
        request->content_len > static_cast<int>(kMaxPortalPayloadLen)) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "success", false);
        cJSON_AddStringToObject(root, "message", "Invalid Wi-Fi configuration payload");
        return SendJsonResponse(request, 400, root);
    }

    const std::string body = ReadRequestBody(request);
    std::string ssid;
    std::string password;
    if (!body.empty() && body.front() == '{') {
        cJSON* root = cJSON_ParseWithLength(body.c_str(), body.size());
        if (root == nullptr) {
            cJSON* error = cJSON_CreateObject();
            cJSON_AddBoolToObject(error, "success", false);
            cJSON_AddStringToObject(error, "message", "Invalid JSON body");
            return SendJsonResponse(request, 400, error);
        }
        cJSON* ssid_item = cJSON_GetObjectItemCaseSensitive(root, "ssid");
        cJSON* password_item = cJSON_GetObjectItemCaseSensitive(root, "password");
        if (cJSON_IsString(ssid_item) && ssid_item->valuestring != nullptr) {
            ssid = ssid_item->valuestring;
        }
        if (cJSON_IsString(password_item) && password_item->valuestring != nullptr) {
            password = password_item->valuestring;
        }
        cJSON_Delete(root);
    } else {
        char ssid_buffer[65] = {};
        char password_buffer[65] = {};
        if (httpd_query_key_value(body.c_str(), "ssid", ssid_buffer, sizeof(ssid_buffer)) ==
            ESP_OK) {
            ssid = UrlDecode(ssid_buffer);
        }
        httpd_query_key_value(body.c_str(), "password", password_buffer,
                              sizeof(password_buffer));
        password = UrlDecode(password_buffer);
    }

    if (ssid.empty()) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "success", false);
        cJSON_AddStringToObject(root, "message", "SSID required");
        return SendJsonResponse(request, 400, root);
    }

    if (!ConnectToNetwork(ssid, password, true)) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "success", false);
        cJSON_AddStringToObject(root, "message", "Failed to start Wi-Fi connection");
        return SendJsonResponse(request, 500, root);
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "success", true);
    const std::string message = "Connecting to " + ssid;
    cJSON_AddStringToObject(root, "message", message.c_str());
    cJSON_AddStringToObject(root, "ssid", ssid.c_str());
    return SendJsonResponse(request, 200, root);
}

esp_err_t HandlePortalForget(httpd_req_t* request)
{
    const std::string body = ReadRequestBody(request);
    std::string ssid;
    cJSON* root = cJSON_ParseWithLength(body.c_str(), body.size());
    if (root != nullptr) {
        cJSON* ssid_item = cJSON_GetObjectItemCaseSensitive(root, "ssid");
        if (cJSON_IsString(ssid_item) && ssid_item->valuestring != nullptr) {
            ssid = ssid_item->valuestring;
        }
        cJSON_Delete(root);
    }
    if (ssid.empty() || !ForgetKnownNetwork(ssid)) {
        cJSON* error = cJSON_CreateObject();
        cJSON_AddBoolToObject(error, "success", false);
        cJSON_AddStringToObject(error, "message", "Could not forget that network");
        return SendJsonResponse(request, 400, error);
    }
    cJSON* ok = cJSON_CreateObject();
    cJSON_AddBoolToObject(ok, "success", true);
    cJSON_AddStringToObject(ok, "message", "Forgot network");
    cJSON_AddStringToObject(ok, "ssid", ssid.c_str());
    return SendJsonResponse(request, 200, ok);
}

esp_err_t HandlePortalDisconnect(httpd_req_t* request)
{
    const bool was_connected = IsConnected();
    const UiState previous = GetUiState();
    if (!DisconnectFromNetwork(false)) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "success", false);
        cJSON_AddStringToObject(root, "message", "Failed to disconnect Wi-Fi");
        return SendJsonResponse(request, 500, root);
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "success", true);
    const std::string message =
        was_connected ? "Disconnected from " + previous.ssid : "Disconnected";
    cJSON_AddStringToObject(root, "message", message.c_str());
    return SendJsonResponse(request, 200, root);
}

void StartConfigPortal()
{
    if (s_portal_server != nullptr) {
        return;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    // Root + WiFi API (scan/configure/status/disconnect) + portal assets (index.js/index.css) plus
    // the timezone_service and gemini_service portal routes registered via the registrar below.
    config.max_uri_handlers = 32;
    // httpd only LRU-purges once its own session table is full, but it budgets
    // max_open_sockets + 3 against CONFIG_LWIP_MAX_SOCKETS without knowing about the captive DNS
    // socket or outbound HTTPS clients (Gemini). With the IDF default of 7 sessions and 10 lwIP
    // sockets, accept() ran out of sockets (ENFILE) before the table was "full", so LRU purge never
    // fired and the phone's index.js / index.css connections were dropped, leaving an unstyled,
    // script-less page. Keep kPortalSocketReserve sockets back for those other users.
    constexpr int kPortalSocketReserve = 4;  // captive DNS + outbound HTTPS clients + slack
    constexpr int kPortalSocketBudget = CONFIG_LWIP_MAX_SOCKETS - 3 - kPortalSocketReserve;
    // iOS opens the page plus icon probes together. Two sessions is enough for one page
    // load, and each session that is sending holds DMA pbufs. More than that is what
    // starved lwIP on AP+STA.
    constexpr int kPortalMaxSessions = 2;
    static_assert(kPortalMaxSessions <= kPortalSocketBudget,
                  "Raise CONFIG_LWIP_MAX_SOCKETS: the portal needs two sessions");
    config.max_open_sockets = kPortalMaxSessions;
    // Sends don't use SO_SNDTIMEO: OnPortalSocketOpen routes each session through
    // portal_net (1 KB writes, backoff on EAGAIN, 20 s no-progress / 30 s overall).
    // This only bounds anything that bypasses the override.
    config.send_wait_timeout = 10;
    config.lru_purge_enable = true;
    config.open_fn = OnPortalSocketOpen;
    config.close_fn = OnPortalSocketClose;

    esp_err_t err = httpd_start(&s_portal_server, &config);
    ESP_LOGI(kTag, "httpd listening on 0.0.0.0:%u max_open_sockets=%u lwip_max_sockets=%d -> %s",
             config.server_port, config.max_open_sockets, CONFIG_LWIP_MAX_SOCKETS,
             esp_err_to_name(err));
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to start Wi-Fi backend: %s", esp_err_to_name(err));
        s_portal_server = nullptr;
        return;
    }

    httpd_uri_t root = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = HandlePortalRoot,
        .user_ctx = nullptr,
    };
    httpd_uri_t scan = {
        .uri = kPortalApiScanUri,
        .method = HTTP_GET,
        .handler = HandlePortalScan,
        .user_ctx = nullptr,
    };
    httpd_uri_t configure = {
        .uri = kPortalApiConfigureUri,
        .method = HTTP_POST,
        .handler = HandlePortalConfigure,
        .user_ctx = nullptr,
    };
    httpd_uri_t status = {
        .uri = kPortalApiStatusUri,
        .method = HTTP_GET,
        .handler = HandlePortalStatus,
        .user_ctx = nullptr,
    };
    httpd_uri_t forget = {
        .uri = kPortalApiForgetUri,
        .method = HTTP_POST,
        .handler = HandlePortalForget,
        .user_ctx = nullptr,
    };
    httpd_uri_t disconnect = {
        .uri = kPortalApiDisconnectUri,
        .method = HTTP_POST,
        .handler = HandlePortalDisconnect,
        .user_ctx = nullptr,
    };
    httpd_uri_t index_js = {
        .uri = kPortalIndexJsUri,
        .method = HTTP_GET,
        .handler = HandlePortalIndexJs,
        .user_ctx = nullptr,
    };
    httpd_uri_t index_css = {
        .uri = kPortalIndexCssUri,
        .method = HTTP_GET,
        .handler = HandlePortalIndexCss,
        .user_ctx = nullptr,
    };
    httpd_uri_t favicon = {
        .uri = "/favicon.ico",
        .method = HTTP_GET,
        .handler = HandlePortalIcon,
        .user_ctx = nullptr,
    };
    httpd_uri_t touch_icon = {
        .uri = "/apple-touch-icon.png",
        .method = HTTP_GET,
        .handler = HandlePortalIcon,
        .user_ctx = nullptr,
    };
    httpd_uri_t touch_icon_pre = {
        .uri = "/apple-touch-icon-precomposed.png",
        .method = HTTP_GET,
        .handler = HandlePortalIcon,
        .user_ctx = nullptr,
    };

    if (RegisterRoute(s_portal_server, &root) != ESP_OK ||
        RegisterRoute(s_portal_server, &scan) != ESP_OK ||
        RegisterRoute(s_portal_server, &configure) != ESP_OK ||
        RegisterRoute(s_portal_server, &status) != ESP_OK ||
        RegisterRoute(s_portal_server, &disconnect) != ESP_OK ||
        RegisterRoute(s_portal_server, &forget) != ESP_OK ||
        RegisterRoute(s_portal_server, &index_js) != ESP_OK ||
        RegisterRoute(s_portal_server, &index_css) != ESP_OK ||
        RegisterRoute(s_portal_server, &favicon) != ESP_OK ||
        RegisterRoute(s_portal_server, &touch_icon) != ESP_OK ||
        RegisterRoute(s_portal_server, &touch_icon_pre) != ESP_OK) {
        StopConfigPortal();
        return;
    }

    // Captive redirect only applies while the setup AP is up (the handler checks).
    // Captive DNS is started with the AP, not merely because httpd is listening.
    httpd_register_err_handler(s_portal_server, HTTPD_404_NOT_FOUND, HandleCaptivePortalRedirect);
    bool access_point = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        access_point = s_access_point_mode;
    }
    if (access_point) {
        StartCaptiveDns();
    }

    PortalRouteRegistrar registrar = nullptr;
    void* context = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        registrar = s_portal_registrar;
        context = s_portal_registrar_context;
    }
    if (registrar != nullptr) {
        registrar(s_portal_server, context);
    }

    ESP_LOGI(kTag, "Wi-Fi backend active at %s", GetUiState().ap_url.c_str());
    RequestPortalHeartbeat(PortalDiagReason::kPortalStarted);
}

void HandleWifiEvent(int32_t event_id, void* event_data);
void StartStationAttempt(bool allow_ap_fallback);
void TransitionWorker(void*);
bool QueueTransition(TransitionRequest request, const char* reason = nullptr);

void OnWifiEvent(void* arg, esp_event_base_t base, int32_t event_id, void* event_data)
{
    (void)arg;
    (void)base;
    HandleWifiEvent(event_id, event_data);
}

void OnIpEvent(void* arg, esp_event_base_t base, int32_t event_id, void* event_data)
{
    (void)arg;
    (void)base;
    // sys_evt has a 2304-byte stack. Copy the address and leave httpd, NVS, mDNS,
    // and UI work to the Wi-Fi transition task.
    if (event_id != IP_EVENT_STA_GOT_IP || event_data == nullptr) {
        return;
    }
    const auto* event = static_cast<const ip_event_got_ip_t*>(event_data);
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_got_ip_addr = event->ip_info.ip.addr;
        s_got_ip_pending = true;
    }
    (void)QueueTransition(TransitionRequest::kStationGotIp, "got-ip");
}

void InitializeStack();

// Bring up the setup AP without dropping a station that is still trying to join.
// Used after a connect timeout or when no known network is in range.
void RaiseFallbackAp(const char* reason)
{
    if (IsConnected()) {
        return;
    }
    bool enabled = false;
    bool already = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        enabled = s_wifi_enabled;
        already = s_access_point_mode;
    }
    if (!enabled || already) {
        return;
    }

    InitializeStack();
    UpdateAccessPointIdentity();
    std::string ap_ssid;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        ap_ssid = s_ap_ssid;
        s_access_point_mode = true;
    }

    wifi_mode_t mode = WIFI_MODE_NULL;
    const esp_err_t mode_err = esp_wifi_get_mode(&mode);
    wifi_config_t ap_config = {};
    ConfigureAccessPointConfig(ap_ssid, &ap_config);
    esp_err_t err = ESP_OK;
    if (mode_err == ESP_OK && mode == WIFI_MODE_STA) {
        err = esp_wifi_set_mode(WIFI_MODE_APSTA);
        if (err == ESP_OK) {
            err = esp_wifi_set_config(WIFI_IF_AP, &ap_config);
        }
    } else if (mode_err != ESP_OK || mode == WIFI_MODE_NULL) {
        err = esp_wifi_set_mode(WIFI_MODE_AP);
        if (err == ESP_OK) {
            err = esp_wifi_set_config(WIFI_IF_AP, &ap_config);
            if (err == ESP_OK) {
                err = esp_wifi_start();
            }
        }
    }
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Setup AP fallback failed (%s): %s", reason != nullptr ? reason : "",
                 esp_err_to_name(err));
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_access_point_mode = false;
        return;
    }

    StartConfigPortal();
    s_ap_station_count.store(0);
    TouchApActivity();
    ESP_LOGI(kTag, "Portal fallback AP %s at %s (%s)", ap_ssid.c_str(), GetUiState().ap_url.c_str(),
             reason != nullptr ? reason : "");
    Notify(State::kAccessPointMode, ap_ssid);
}

void OnWifiConnectTimeout(void* arg)
{
    (void)arg;
    RaiseFallbackAp("connect-timeout");
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_connect_timer_active = false;
        s_reconnecting = false;
        s_connected = false;
        s_ip_address.clear();
        s_rssi = 0;
    }

    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED &&
        err != ESP_ERR_WIFI_CONN) {
        ESP_LOGW(kTag, "esp_wifi_disconnect after timeout failed: %s", esp_err_to_name(err));
    }

    ESP_LOGW(kTag, "Wi-Fi connect timeout");
    Notify(State::kDisconnected, "CONNECT TIMEOUT");
}

void OnApLeaseEvent(void*, esp_event_base_t, int32_t, void* event_data)
{
    if (event_data == nullptr) {
        return;
    }
    const auto* event = static_cast<const ip_event_ap_staipassigned_t*>(event_data);
    ESP_LOGI(kTag, "AP DHCP lease: " IPSTR " -> " MACSTR, IP2STR(&event->ip), MAC2STR(event->mac));
}

// Sets the soft-AP address and restarts its DHCP server (which also hands out this address as
// the DNS server, CONFIG_LWIP_DHCPS_ADD_DNS). Safe before and after the AP has started.
bool ApplyApSubnet(int index)
{
    if (s_ap_netif == nullptr) {
        return false;
    }
    const ApSubnet& subnet = kApSubnets[index];
    esp_netif_ip_info_t ip_info = {};
    ip_info.ip.addr = ESP_IP4TOADDR(subnet.a, subnet.b, subnet.c, subnet.d);
    ip_info.gw.addr = ip_info.ip.addr;
    ip_info.netmask.addr = ESP_IP4TOADDR(255, 255, 255, 0);
    esp_err_t err = esp_netif_dhcps_stop(s_ap_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGW(kTag, "AP subnet: dhcps_stop failed: %s", esp_err_to_name(err));
    }
    err = esp_netif_set_ip_info(s_ap_netif, &ip_info);
    const esp_err_t start_err = esp_netif_dhcps_start(s_ap_netif);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "AP subnet: set_ip_info " IPSTR " failed: %s", IP2STR(&ip_info.ip),
                 esp_err_to_name(err));
        return false;
    }
    if (start_err != ESP_OK && start_err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
        ESP_LOGW(kTag, "AP subnet: dhcps_start failed: %s", esp_err_to_name(start_err));
    }
    s_ap_ip_addr.store(ip_info.ip.addr);
    s_ap_subnet_index.store(index);
    UpdateAccessPointIdentity();
    ESP_LOGI(kTag, "AP subnet " IPSTR "/24 (portal http://" IPSTR "/)", IP2STR(&ip_info.ip),
             IP2STR(&ip_info.ip));
    return true;
}

bool SubnetsOverlap(uint32_t ip_a, uint32_t mask_a, uint32_t ip_b, uint32_t mask_b)
{
    const uint32_t mask = mask_a & mask_b;  // the wider of the two networks
    return (ip_a & mask) == (ip_b & mask);
}

// If the station's network overlaps the soft-AP's /24, move the AP to the other subnet and
// disconnect AP clients so they rejoin and pick up a lease on the new subnet.
void EnsureApSubnetClearOfStation()
{
    if (s_sta_netif == nullptr || s_ap_netif == nullptr) {
        return;
    }
    esp_netif_ip_info_t sta = {};
    if (esp_netif_get_ip_info(s_sta_netif, &sta) != ESP_OK || sta.ip.addr == 0) {
        return;
    }
    const uint32_t ap_mask = ESP_IP4TOADDR(255, 255, 255, 0);
    const int current = s_ap_subnet_index.load();
    const ApSubnet& cur = kApSubnets[current];
    if (!SubnetsOverlap(ESP_IP4TOADDR(cur.a, cur.b, cur.c, cur.d), ap_mask, sta.ip.addr,
                        sta.netmask.addr)) {
        return;
    }
    const int other = current == 0 ? 1 : 0;
    const ApSubnet& alt = kApSubnets[other];
    if (SubnetsOverlap(ESP_IP4TOADDR(alt.a, alt.b, alt.c, alt.d), ap_mask, sta.ip.addr,
                       sta.netmask.addr)) {
        ESP_LOGW(kTag, "Station network " IPSTR "/" IPSTR " overlaps both AP subnets; keeping %u.%u.%u.%u",
                 IP2STR(&sta.ip), IP2STR(&sta.netmask), cur.a, cur.b, cur.c, cur.d);
        return;
    }
    ESP_LOGW(kTag, "Station network " IPSTR "/" IPSTR " overlaps the AP subnet; moving the AP to %u.%u.%u.%u",
             IP2STR(&sta.ip), IP2STR(&sta.netmask), alt.a, alt.b, alt.c, alt.d);
    if (ApplyApSubnet(other)) {
        wifi_mode_t mode = WIFI_MODE_NULL;
        if (esp_wifi_get_mode(&mode) == ESP_OK && mode == WIFI_MODE_APSTA) {
            esp_wifi_deauth_sta(0);  // all AP clients: rejoin -> new DHCP lease
        }
    }
}

void InitializeStack()
{
    if (s_stack_initialized) {
        return;
    }

    CheckOrAbort(esp_netif_init(), "esp_netif_init");
    CheckOrAbort(esp_event_loop_create_default(), "esp_event_loop_create_default");

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    ApplyApSubnet(s_ap_subnet_index.load());

    wifi_init_config_t wifi_init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        OnWifiEvent, nullptr,
                                                        &s_wifi_event_handler));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        OnIpEvent, nullptr,
                                                        &s_ip_event_handler));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED,
                                                        OnApLeaseEvent, nullptr, nullptr));
    UpdateAccessPointIdentity();
    s_stack_initialized = true;
}

bool QueueTransition(TransitionRequest request, const char* reason)
{
    if (s_transition_queue == nullptr) {
        return false;
    }
    const TransitionItem item = {
        .request = request,
        .reason = reason != nullptr && reason[0] != '\0' ? reason : "unspecified",
    };
    if (xQueueSend(s_transition_queue, &item, 0) != pdPASS) {
        ESP_LOGW(kTag, "Wi-Fi transition queue full");
        return false;
    }
    return true;
}

// Ends a scan the driver will never report on, and returns whether there was one.
//
// esp_wifi_stop() and esp_wifi_connect() both abort a running scan silently -- no
// WIFI_EVENT_SCAN_DONE follows -- so every path that tears the station down has to
// resolve the scan itself. HandleScanDoneEvent used to be the only thing that could
// leave ScanState::kRunning, which is why an aborted scan wedged the service until
// reboot: StartNetworkScan's "already running" guard then dropped every later request.
bool ResolveInFlightScan(esp_err_t reason)
{
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        if (s_scan_snapshot.state != ScanState::kRunning) {
            return false;
        }
        s_scan_snapshot.state = ScanState::kFailed;
        s_scan_snapshot.last_error = reason;
        s_scan_snapshot.networks.clear();
    }

    if (s_scan_timeout_timer != nullptr) {
        CheckOrAbort(esp_timer_stop(s_scan_timeout_timer), "esp_timer_stop");
    }
    ESP_LOGW(kTag, "Network scan aborted: %s", esp_err_to_name(reason));
    Notify(State::kScanFailed, "SCAN_FAILED");
    return true;
}

void OnScanTimeout(void* arg)
{
    (void)arg;
    if (ResolveInFlightScan(ESP_ERR_TIMEOUT)) {
        ESP_LOGW(kTag, "Network scan timed out without a SCAN_DONE event");
    }
}

void StopWifiNow()
{
    ResolveInFlightScan(ESP_ERR_INVALID_STATE);
    CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");
    StopConfigPortal();
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = true;
        s_connect_timer_active = false;
        s_reconnecting = false;
        s_connected = false;
        s_access_point_mode = false;
        s_current_ssid.clear();
        s_ip_address.clear();
        s_lan_url[0] = '\0';
        s_rssi = 0;
        // Saved networks stay in NVS and in s_known. Turning Wi-Fi off is not a forget.
    }
    s_mdns_ip.store(0);
    s_mdns_wanted.store(false);
    ESP_LOGI(kTag, "Wi-Fi stopped; keeping %d known network(s)",
             s_known != nullptr ? s_known->count : 0);

    if (s_stack_initialized) {
        esp_err_t err = esp_wifi_stop();
        if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
            ESP_ERROR_CHECK(err);
        }
    }

    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = false;
    }
    s_wifi_stop_generation.fetch_add(1);
    Notify(State::kIdle);
}

void EnterAccessPointModeNow()
{
    ResolveInFlightScan(ESP_ERR_INVALID_STATE);
    InitializeStack();
    UpdateAccessPointIdentity();
    CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");

    if (!GetUiState().wifi_enabled) {
        StopWifiNow();
        return;
    }

    ReloadSavedCredentials();

    Credentials credentials;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        credentials = ResolveStationCredentialsLocked();
    }
    const bool force_ap = s_transition_reason != nullptr &&
                          (std::strcmp(s_transition_reason, "user-ap-on") == 0 ||
                           std::strcmp(s_transition_reason, "gemini-restore") == 0 ||
                           std::strcmp(s_transition_reason, "connect-timeout") == 0 ||
                           std::strcmp(s_transition_reason, "no-known-network") == 0 ||
                           std::strcmp(s_transition_reason, "reconnect-exhausted") == 0);
    if (credentials.valid() && !force_ap) {
        StartStationAttempt(false);
        return;
    }

    std::string ap_ssid;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = true;
        s_connect_timer_active = false;
        s_reconnecting = false;
        s_connected = false;
        s_access_point_mode = true;
        s_current_ssid.clear();
        s_ip_address.clear();
        s_rssi = 0;
        ap_ssid = s_ap_ssid;
    }

    wifi_config_t config = {};
    ConfigureAccessPointConfig(ap_ssid, &config);

    wifi_mode_t mode_before = WIFI_MODE_NULL;
    (void)esp_wifi_get_mode(&mode_before);
    const bool sta_before = StationAssociated();
    esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_ERROR_CHECK(err);
    }
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &config));
    ESP_ERROR_CHECK(esp_wifi_start());
    LogWifiTransition(s_transition_reason, mode_before, sta_before);

    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = false;
        s_ap_url = IpInfoToUrl(s_ap_netif);
    }

    StartConfigPortal();
    s_ap_station_count.store(0);
    TouchApActivity();
    ESP_LOGI(kTag, "AP up: auto-off after %lld min with no phone and no HTTP",
             static_cast<long long>(kApIdleOffUs / (60LL * 1000 * 1000)));
    Notify(State::kAccessPointMode, GetUiState().ap_ssid);
}

// Automatic reconnect while the soft-AP is up. The station is already idle (this runs after
// STA_DISCONNECTED, including the one the connect timeout raises), so there is no need for the
// full esp_wifi_stop()/start() cycle StartStationAttempt does -- that cycle drops the AP and
// every phone on the portal with it, once per attempt. Returns false to fall back to the full
// cycle when the radio isn't in AP+STA mode or the driver rejects the in-place path.
bool ReconnectStationInPlace(const Credentials& credentials)
{
    wifi_mode_t current_mode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&current_mode) != ESP_OK || current_mode != WIFI_MODE_APSTA) {
        return false;
    }

    CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");
    wifi_config_t station_config = {};
    ConfigureStationConfig(credentials, &station_config);
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &station_config);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "In-place reconnect: set_config failed (%s); restarting Wi-Fi instead",
                 esp_err_to_name(err));
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_connect_timer_active = true;
        s_reconnecting = false;
        s_connected = false;
        s_active_credentials = credentials;
        s_current_ssid = credentials.ssid;
        s_ip_address.clear();
        s_rssi = 0;
    }
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "In-place reconnect: esp_wifi_connect failed (%s); restarting Wi-Fi instead",
                 esp_err_to_name(err));
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_connect_timer_active = false;
        return false;
    }
    ESP_ERROR_CHECK(esp_timer_start_once(s_connect_timer, kConnectTimeoutSec * 1000000ULL));
    ESP_LOGI(kTag, "Wi-Fi reconnect in place (AP+STA): AP and portal stay up, ssid=%s",
             credentials.ssid.c_str());
    Notify(State::kConnecting, credentials.ssid);
    return true;
}

void StartStationAttempt(bool allow_ap_fallback)
{
    if (s_boot_known_scan) {
        s_boot_known_scan = false;
        s_failover_pending = true;
        s_failover_failed[0] = '\0';
        s_reconnecting = true;
        if (GeminiOutboundActive() || !StartNetworkScan()) {
            ScheduleDelayedReconnect(5LL * 1000 * 1000);
        }
        return;
    }
    ResolveInFlightScan(ESP_ERR_INVALID_STATE);
    InitializeStack();
    ReloadSavedCredentials();

    if (!GetUiState().wifi_enabled) {
        StopWifiNow();
        return;
    }

    Credentials credentials;
    bool access_point_mode = false;
    bool reconnect_requested = false;
    std::string ap_ssid;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        credentials = ResolveStationCredentialsLocked();
        access_point_mode = s_access_point_mode;
        reconnect_requested = s_reconnecting;
        ap_ssid = s_ap_ssid;
    }
    if (credentials.valid() && access_point_mode && reconnect_requested &&
        ReconnectStationInPlace(credentials)) {
        return;
    }
    if (!credentials.valid()) {
        if (allow_ap_fallback) {
            ESP_LOGI(kTag, "No station credentials; entering AP setup mode");
            EnterAccessPointModeNow();
            return;
        }

        if (!access_point_mode) {
            StopConfigPortal();
        }
        CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");
        {
            std::lock_guard<std::mutex> lock(s_state_mutex);
            s_suppress_disconnect_event = true;
            s_connect_timer_active = false;
            s_reconnecting = false;
            s_connected = false;
            s_current_ssid.clear();
            s_ip_address.clear();
            s_rssi = 0;
        }

        wifi_mode_t mode_before = WIFI_MODE_NULL;
        (void)esp_wifi_get_mode(&mode_before);
        const bool sta_before = StationAssociated();
        esp_err_t err = esp_wifi_stop();
        if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
            ESP_ERROR_CHECK(err);
        }
        ESP_ERROR_CHECK(esp_wifi_set_mode(access_point_mode ? WIFI_MODE_AP : WIFI_MODE_STA));
        if (access_point_mode) {
            wifi_config_t ap_config = {};
            ConfigureAccessPointConfig(ap_ssid, &ap_config);
            ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
        }
        ESP_ERROR_CHECK(esp_wifi_start());
        LogWifiTransition(s_transition_reason, mode_before, sta_before);

        {
            std::lock_guard<std::mutex> lock(s_state_mutex);
            s_suppress_disconnect_event = false;
            if (access_point_mode) {
                s_ap_url = IpInfoToUrl(s_ap_netif);
            }
        }

        if (access_point_mode) {
            StartConfigPortal();
            Notify(State::kAccessPointMode, ap_ssid);
        } else {
            Notify(State::kDisconnected, "NO_CREDENTIALS");
        }
        return;
    }

    if (!access_point_mode) {
        // Keep httpd. The LAN portal binds 0.0.0.0 and must answer after this
        // station connects. Only the captive DNS belongs to the setup AP.
        StopCaptiveDns();
    }
    CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = true;
        s_connect_timer_active = false;
        s_reconnecting = false;
        s_connected = false;
        s_active_credentials = credentials;
        s_current_ssid = credentials.ssid;
        s_ip_address.clear();
        s_rssi = 0;
    }

    wifi_config_t station_config = {};
    ConfigureStationConfig(credentials, &station_config);
    wifi_config_t ap_config = {};
    if (access_point_mode) {
        ConfigureAccessPointConfig(ap_ssid, &ap_config);
    }

    wifi_mode_t mode_before = WIFI_MODE_NULL;
    (void)esp_wifi_get_mode(&mode_before);
    const bool sta_before = StationAssociated();
    esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_ERROR_CHECK(err);
    }
    ESP_ERROR_CHECK(esp_wifi_set_mode(access_point_mode ? WIFI_MODE_APSTA : WIFI_MODE_STA));
    if (access_point_mode) {
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    }
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &station_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    LogWifiTransition(s_transition_reason, mode_before, sta_before);

    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = false;
        s_connect_timer_active = true;
        if (access_point_mode) {
            s_ap_url = IpInfoToUrl(s_ap_netif);
        }
    }

    if (access_point_mode) {
        StartConfigPortal();
    }
    Notify(State::kConnecting, credentials.ssid);
    ESP_ERROR_CHECK(esp_timer_start_once(s_connect_timer, kConnectTimeoutSec * 1000000ULL));
    ESP_ERROR_CHECK(esp_wifi_connect());
}

void DisconnectStationNow(bool clear_saved_credentials)
{
    ResolveInFlightScan(ESP_ERR_INVALID_STATE);
    CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = true;
        s_connect_timer_active = false;
        s_reconnecting = false;
        // A user-initiated disconnect must not be undone by the reconnect loop. Standing
        // the loop down here is deterministic; s_suppress_disconnect_event alone is not,
        // since STA_DISCONNECTED is delivered asynchronously on the event loop task.
        s_reconnect_suspended = true;
        s_reconnect_attempts = 0;
    }

    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED &&
        err != ESP_ERR_WIFI_CONN) {
        ESP_LOGW(kTag, "esp_wifi_disconnect failed: %s", esp_err_to_name(err));
    }

    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_connected = false;
        s_current_ssid.clear();
        s_ip_address.clear();
        s_rssi = 0;
        s_active_credentials = {};
        s_persist_active_credentials_on_success = false;
        s_suppress_disconnect_event = false;
    }

    if (clear_saved_credentials) {
        ClearCredentialsFromNvs();
    }
    Notify(State::kDisconnected, clear_saved_credentials ? "DISCONNECTED" : "DISCONNECTED_TEMP");
}

// Runs on the transition worker so a scan can never interleave with the stop/start/connect
// of a reconnect cycle. StartNetworkScan has already suspended the reconnect loop and put
// the snapshot in kRunning; this only does the radio work.
void StartNetworkScanNow()
{
    if (GeminiOutboundActive() || s_ap_transition.load()) {
        ESP_LOGI(kTag, "Scan deferred: %s",
                 s_ap_transition.load() ? "AP transition in progress"
                                        : "Gemini handshake in progress");
        ResolveInFlightScan(ESP_ERR_INVALID_STATE);
        if (s_failover_pending) {
            ScheduleDelayedReconnect(5LL * 1000 * 1000);
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        if (s_scan_snapshot.state != ScanState::kRunning) {
            // Resolved while queued (watchdog, or a teardown that ran first) -- nobody is
            // waiting on this scan any more.
            ESP_LOGI(kTag, "Queued network scan is stale; skipping");
            return;
        }
    }

    InitializeStack();

    const UiState state = GetUiState();

    // Break out of an in-flight association, but only when there is not an established
    // one. esp_wifi_scan_start() is rejected with ESP_ERR_WIFI_STATE while the station is
    // *connecting* -- the state an out-of-range device with saved credentials sits in
    // permanently -- but scanning while *connected* is fine. Disconnecting regardless
    // dropped a live link every time the Wi-Fi page was opened, since entry always starts
    // a scan.
    esp_err_t err = ESP_OK;
    if (!state.connected) {
        err = esp_wifi_disconnect();
        if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED &&
            err != ESP_ERR_WIFI_CONN) {
            ESP_LOGW(kTag, "esp_wifi_disconnect before scan failed: %s", esp_err_to_name(err));
        }
    }

    const wifi_mode_t desired_mode = state.access_point_mode ? WIFI_MODE_APSTA : WIFI_MODE_STA;
    wifi_mode_t current_mode = WIFI_MODE_NULL;
    err = esp_wifi_get_mode(&current_mode);
    if (err != ESP_OK) {
        ResolveInFlightScan(err);
        return;
    }

    if (current_mode != desired_mode) {
        err = esp_wifi_stop();
        if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED) {
            ResolveInFlightScan(err);
            return;
        }
        err = esp_wifi_set_mode(desired_mode);
        if (err != ESP_OK) {
            ResolveInFlightScan(err);
            return;
        }
        if (desired_mode == WIFI_MODE_APSTA) {
            wifi_config_t ap_config = {};
            ConfigureAccessPointConfig(state.ap_ssid, &ap_config);
            err = esp_wifi_set_config(WIFI_IF_AP, &ap_config);
            if (err != ESP_OK) {
                ResolveInFlightScan(err);
                return;
            }
        }
    }

    err = esp_wifi_start();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ResolveInFlightScan(err);
        return;
    }

    wifi_scan_config_t scan_config = {};
    scan_config.ssid = nullptr;
    scan_config.bssid = nullptr;
    scan_config.channel = 0;
    scan_config.show_hidden = false;
    scan_config.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    scan_config.scan_time.active.min = 30;
    scan_config.scan_time.active.max = 80;
    scan_config.home_chan_dwell_time = 30;

    // Hold the scan off while the panel is mid-refresh; see ScanDeferProvider. Capped so a
    // stuck or very slow refresh delays the scan rather than losing it.
    {
        ScanDeferProvider defer_provider = nullptr;
        void* defer_context = nullptr;
        {
            std::lock_guard<std::mutex> lock(s_state_mutex);
            defer_provider = s_scan_defer_provider;
            defer_context = s_scan_defer_context;
        }
        if (defer_provider != nullptr) {
            int polls = 0;
            // Phase 1: let a just-requested refresh actually begin.
            const int start_polls = kScanDeferStartMs / kScanDeferPollMs;
            while (polls < start_polls && !defer_provider(defer_context)) {
                vTaskDelay(pdMS_TO_TICKS(kScanDeferPollMs));
                ++polls;
            }
            // Phase 2: let it finish painting before the radio goes on air.
            const int max_polls = kScanDeferMaxMs / kScanDeferPollMs;
            while (polls < max_polls && defer_provider(defer_context)) {
                vTaskDelay(pdMS_TO_TICKS(kScanDeferPollMs));
                ++polls;
            }
            if (polls > 0) {
                vTaskDelay(pdMS_TO_TICKS(kScanDeferSettleMs));
                ESP_LOGI(kTag, "Scan deferred %d ms for the display",
                         polls * kScanDeferPollMs + kScanDeferSettleMs);
            }
        }
    }

    for (int attempt = 0; attempt < kScanStartAttempts; ++attempt) {
        err = esp_wifi_scan_start(&scan_config, false);
        if (err != ESP_ERR_WIFI_STATE) {
            break;
        }
        ESP_LOGI(kTag, "Scan start deferred; station still busy (attempt %d/%d)",
                 attempt + 1, kScanStartAttempts);
        vTaskDelay(pdMS_TO_TICKS(kScanStartRetryDelayMs));
    }

    if (err != ESP_OK) {
        ResolveInFlightScan(err);
        return;
    }

    ESP_LOGI(kTag, "Network scan started");
}

// Switch the soft-AP on or off without esp_wifi_stop when the station is already
// associated. A full stop drops the STA link and its IP, which is what made a
// Gemini pause look like the device flapping between the network and the AP.
// Returns false when there is no live station; the caller uses the stop/start path.
bool ToggleAccessPointInPlace(bool enable)
{
    wifi_mode_t before = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&before) != ESP_OK) {
        return false;
    }
    if (before != WIFI_MODE_STA && before != WIFI_MODE_APSTA) {
        return false;
    }
    if (!StationAssociated()) {
        return false;
    }

    std::string ap_ssid;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = true;
        ap_ssid = s_ap_ssid;
    }
    s_swallow_sta_disconnect.store(1);

    esp_err_t err = ESP_OK;
    if (enable) {
        const bool restore_ap = s_transition_reason != nullptr &&
                                (std::strcmp(s_transition_reason, "gemini-restore") == 0 ||
                                 std::strcmp(s_transition_reason, "light-sleep") == 0);
        if (IsConnected() && !restore_ap) {
            ESP_LOGI(kTag, "In-place AP skipped; portal stays on the LAN");
            s_swallow_sta_disconnect.store(0);
            std::lock_guard<std::mutex> lock(s_state_mutex);
            s_suppress_disconnect_event = false;
            s_access_point_mode = false;
            return true;
        }
        UpdateAccessPointIdentity();
        {
            std::lock_guard<std::mutex> lock(s_state_mutex);
            ap_ssid = s_ap_ssid;
        }
        wifi_config_t ap_config = {};
        ConfigureAccessPointConfig(ap_ssid, &ap_config);
        if (before != WIFI_MODE_APSTA) {
            err = esp_wifi_set_mode(WIFI_MODE_APSTA);
        }
        if (err == ESP_OK) {
            const esp_err_t config_err = esp_wifi_set_config(WIFI_IF_AP, &ap_config);
            if (config_err != ESP_OK) {
                err = config_err;
            }
        }
    } else {
        StopCaptiveDns();
        if (before != WIFI_MODE_STA) {
            err = esp_wifi_set_mode(WIFI_MODE_STA);
        }
    }
    LogWifiTransition(s_transition_reason, before, true);

    const bool sta_after = StationAssociated();
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = false;
        if (!sta_after) {
            s_connected = false;
            s_ip_address.clear();
            s_rssi = 0;
        } else if (enable) {
            s_ap_url = IpInfoToUrl(s_ap_netif);
        }
    }
    if (err != ESP_OK || !sta_after) {
        ESP_LOGW(kTag, "In-place AP toggle failed (%s, sta_up=%d); restarting Wi-Fi",
                 esp_err_to_name(err), sta_after ? 1 : 0);
        s_swallow_sta_disconnect.store(0);
        return false;
    }

    if (enable) {
        StartConfigPortal();
        s_ap_station_count.store(0);
        TouchApActivity();
        Notify(State::kConnected, GetUiState().ip_address);
    } else {
        Notify(State::kConnected, GetUiState().ip_address);
    }
    return true;
}

void ApplyStationLost();
void HandleIpEventFromWorker();
void HandleScanDoneEvent();

void HandleTransitionRequest(TransitionRequest request)
{
    switch (request) {
        case TransitionRequest::kStartScan:
            StartNetworkScanNow();
            break;
        case TransitionRequest::kStart:
#if CONFIG_FOLLOWUP_WIFI_START_IN_AP_MODE
            EnterAccessPointModeNow();
#else
            StartStationAttempt(true);
#endif
            break;
        case TransitionRequest::kStartStation:
            StartStationAttempt(false);
            break;
        case TransitionRequest::kEnterAccessPoint:
            s_ap_transition.store(true);
            if (!ToggleAccessPointInPlace(true)) {
                EnterAccessPointModeNow();
            }
            s_ap_transition.store(false);
            break;
        case TransitionRequest::kDisableAccessPoint:
            s_ap_transition.store(true);
            if (!ToggleAccessPointInPlace(false)) {
                StartStationAttempt(false);
            }
            s_ap_transition.store(false);
            s_ap_quiesce_done.fetch_add(1);
            break;
        case TransitionRequest::kDisconnectStation:
            DisconnectStationNow(s_clear_saved_credentials_on_disconnect);
            break;
        case TransitionRequest::kStopWifi:
            StopWifiNow();
            break;
        case TransitionRequest::kStationGotIp:
            HandleIpEventFromWorker();
            break;
        case TransitionRequest::kStationLost:
            ApplyStationLost();
            break;
        case TransitionRequest::kScanFinished:
            HandleScanDoneEvent();
            break;
    }
}

void TransitionWorker(void*)
{
    TransitionItem item = {};
    while (true) {
        if (xQueueReceive(s_transition_queue, &item, portMAX_DELAY) == pdTRUE) {
            s_transition_reason = item.reason != nullptr ? item.reason : "unspecified";
            HandleTransitionRequest(item.request);
        }
    }
}

void ConsiderKnownFailover(bool scan_ok)
{
    bool pending = false;
    char failed[kKnownSsidMax + 1] = {};
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        pending = s_failover_pending;
        std::snprintf(failed, sizeof(failed), "%s", s_failover_failed);
    }
    if (!pending) {
        return;
    }
    KnownNetworkList* list = KnownList();
    int chosen = -1;
    if (scan_ok && list != nullptr) {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        EXT_RAM_BSS_ATTR static KnownScanHit hits[32];
        FOLLOUP_EXT_RAM_BSS_CHECK(hits);
        int hit_count = 0;
        for (const ScannedNetwork& network : s_scan_snapshot.networks) {
            if (hit_count >= 32) {
                break;
            }
            hits[hit_count++] = {.ssid = network.ssid.c_str(), .rssi = network.rssi};
        }
        chosen = failed[0] == '\0'
                     ? KnownNetworkListSelectForBoot(list, hits, hit_count)
                     : KnownNetworkListSelectFailover(list, hits, hit_count, failed);
    }
    if (chosen < 0 || list == nullptr) {
        {
            std::lock_guard<std::mutex> lock(s_state_mutex);
            s_failover_pending = false;
            s_failover_failed[0] = '\0';
            s_reconnect_suspended = true;
            s_reconnecting = false;
        }
        ESP_LOGW(kTag, "No other known network in range; setup AP is the fallback");
        Notify(State::kDisconnected, "RECONNECT_EXHAUSTED");
        RaiseFallbackAp("no-known-network");
        return;
    }
    Credentials next = {};
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        next.ssid = list->items[chosen].ssid;
        next.password = list->items[chosen].password;
        s_failover_pending = false;
        s_failover_failed[0] = '\0';
        s_failover_used = failed[0] != '\0';
        s_active_credentials = next;
        s_saved_credentials = next;
        s_reconnect_attempts = 0;
        s_reconnect_suspended = false;
        s_reconnecting = true;
        s_current_ssid = next.ssid;
    }
    ESP_LOGI(kTag, "Joining known network %s", next.ssid.c_str());
    if (!QueueTransition(TransitionRequest::kStartStation, "failover")) {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_reconnecting = false;
    }
}

void HandleScanDoneEvent()
{
    uint8_t scan_status = 1;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        if (!s_scan_event_pending) {
            return;
        }
        s_scan_event_pending = false;
        scan_status = s_scan_status;
    }
    if (s_scan_timeout_timer != nullptr) {
        CheckOrAbort(esp_timer_stop(s_scan_timeout_timer), "esp_timer_stop");
    }

    uint16_t ap_count = 0;
    esp_err_t status = esp_wifi_scan_get_ap_num(&ap_count);
    if (status != ESP_OK) {
        {
            std::lock_guard<std::mutex> lock(s_state_mutex);
            s_scan_snapshot.state = ScanState::kFailed;
            s_scan_snapshot.last_error = status;
            s_scan_snapshot.networks.clear();
        }
        Notify(State::kScanFailed, "SCAN_FAILED");
        ConsiderKnownFailover(false);
        return;
    }

    std::vector<wifi_ap_record_t> raw_records(ap_count);
    if (ap_count > 0) {
        uint16_t count_to_copy = ap_count;
        status = esp_wifi_scan_get_ap_records(&count_to_copy, raw_records.data());
        if (status != ESP_OK) {
            {
                std::lock_guard<std::mutex> lock(s_state_mutex);
                s_scan_snapshot.state = ScanState::kFailed;
                s_scan_snapshot.last_error = status;
                s_scan_snapshot.networks.clear();
            }
            Notify(State::kScanFailed, "SCAN_FAILED");
            ConsiderKnownFailover(false);
            return;
        }
        ap_count = count_to_copy;
    }

    std::vector<ScannedNetwork> networks;
    networks.reserve(ap_count);
    for (uint16_t index = 0; index < ap_count; ++index) {
        const wifi_ap_record_t& record = raw_records[index];
        if (record.ssid[0] == '\0') {
            continue;
        }
        networks.push_back({
            .ssid = std::string(reinterpret_cast<const char*>(record.ssid)),
            .rssi = record.rssi,
            .auth_mode = record.authmode,
        });
    }

    const bool success = scan_status == 0;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_scan_snapshot.state = success ? ScanState::kComplete : ScanState::kFailed;
        s_scan_snapshot.last_error = success ? ESP_OK : ESP_FAIL;
        s_scan_snapshot.networks = std::move(networks);
    }
    Notify(success ? State::kScanCompleted : State::kScanFailed,
           success ? "NETWORK_SCAN_COMPLETE" : "SCAN_FAILED");
    ConsiderKnownFailover(success);
}

// 0 = reconnect now. With the AP on and a phone attached: 15 s, then +5 s per attempt, max 30 s.
int64_t ReconnectDelayForApClientsUs(int attempt)
{
    bool ap_mode = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        ap_mode = s_access_point_mode;
    }
    if (!ap_mode) {
        return 0;
    }
    EXT_RAM_BSS_ATTR static wifi_sta_list_t stations;  // event task only; keep it off its stack
    FOLLOUP_EXT_RAM_BSS_CHECK(stations);
    if (esp_wifi_ap_get_sta_list(&stations) != ESP_OK || stations.num <= 0) {
        return 0;
    }
    const int64_t delay = kReconnectDelayWithApClientFirstUs +
                          static_cast<int64_t>(attempt > 1 ? attempt - 1 : 0) *
                              kReconnectDelayWithApClientStepUs;
    return delay < kReconnectDelayWithApClientMaxUs ? delay : kReconnectDelayWithApClientMaxUs;
}

void ScheduleDelayedReconnect(int64_t delay_us)
{
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_reconnect_delay_generation = s_reconnect_generation;
    }
    esp_timer_stop(s_reconnect_delay_timer);  // ESP_ERR_INVALID_STATE if idle: fine
    if (esp_timer_start_once(s_reconnect_delay_timer, static_cast<uint64_t>(delay_us)) != ESP_OK) {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_reconnecting = false;
        ESP_LOGW(kTag, "Delayed reconnect timer failed to start");
    }
}

// Any user action or a successful connect supersedes a pending delayed reconnect.
void CancelDelayedReconnect()
{
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        ++s_reconnect_generation;
        s_reconnecting = false;  // as before throttling: the user's request runs as a fresh attempt
    }
    if (s_reconnect_delay_timer != nullptr) {
        esp_timer_stop(s_reconnect_delay_timer);
    }
}

void OnReconnectDelayElapsed(void*)
{
    bool fire = false;
    bool scan_busy = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        fire = s_reconnecting && s_reconnect_delay_generation == s_reconnect_generation;
        scan_busy = s_scan_snapshot.state == ScanState::kRunning;
    }
    if (!fire) {
        return;
    }
    if (scan_busy) {  // don't abort the portal's network scan; try again shortly
        esp_timer_start_once(s_reconnect_delay_timer, kReconnectDelayScanBusyUs);
        return;
    }
    if (s_failover_pending) {
        if (GeminiOutboundActive() || !StartNetworkScan()) {
            ScheduleDelayedReconnect(5LL * 1000 * 1000);
        }
        return;
    }
    if (!QueueTransition(TransitionRequest::kStartStation, "reconnect")) {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_reconnecting = false;
        ESP_LOGW(kTag, "Wi-Fi reconnect queue request failed");
    }
}

void HandleWifiEvent(int32_t event_id, void* event_data)
{
    if (event_id == WIFI_EVENT_AP_STACONNECTED || event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        RefreshApStationCount();
        TouchApActivity();  // the idle clock restarts when the last phone leaves
        // The captive DNS task logs a heap snapshot for this within ~1 s. Not here: the event
        // task's stack is only CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE (2304 B).
        RequestPortalHeartbeat(event_id == WIFI_EVENT_AP_STACONNECTED ? PortalDiagReason::kApClientJoined
                                                                      : PortalDiagReason::kApClientLeft);
        return;
    }

    if (event_id == WIFI_EVENT_STA_CONNECTED) {
        LogInternalHeap("STA associated");
        return;
    }

    if (event_id == WIFI_EVENT_SCAN_DONE) {
        const auto* event = static_cast<const wifi_event_sta_scan_done_t*>(event_data);
        {
            std::lock_guard<std::mutex> lock(s_state_mutex);
            s_scan_status = event != nullptr ? static_cast<uint8_t>(event->status) : 1;
            s_scan_event_pending = true;
        }
        (void)QueueTransition(TransitionRequest::kScanFinished, "scan-done");
        return;
    }

    if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
        auto* event = static_cast<wifi_event_sta_disconnected_t*>(event_data);
        if (s_swallow_sta_disconnect.exchange(0) > 0 && StationAssociated()) {
            ESP_LOGI(kTag, "STA disconnect during AP toggle ignored; link still associated");
            return;
        }
        {
            std::lock_guard<std::mutex> lock(s_state_mutex);
            s_lost_reason = event != nullptr ? event->reason : 0;
            s_lost_pending = true;
        }
        (void)QueueTransition(TransitionRequest::kStationLost, "sta-disc");
        return;
    }
}

void ApplyStationLost()
{
        bool suppress = false;
        bool should_reconnect = false;
        bool attempts_exhausted = false;
        int attempt = 0;
        uint8_t lost_reason = 0;
        std::string reconnect_ssid;
        {
            std::lock_guard<std::mutex> lock(s_state_mutex);
            if (!s_lost_pending) {
                return;
            }
            s_lost_pending = false;
            lost_reason = s_lost_reason;
        }
        {
            std::lock_guard<std::mutex> lock(s_state_mutex);
            suppress = s_suppress_disconnect_event;
            if (!suppress) {
                s_connected = false;
                s_ip_address.clear();
                s_lan_url[0] = '\0';
                s_rssi = 0;
                s_mdns_ip.store(0);
                s_mdns_wanted.store(false);
                const Credentials credentials = ResolveStationCredentialsLocked();
                const bool eligible = s_wifi_enabled && credentials.valid() &&
                                      !s_reconnecting && !s_reconnect_suspended;
                if (eligible && s_reconnect_attempts >= kMaxReconnectAttempts) {
                    // One look for another known network, then the setup AP.
                    const bool can_failover = !s_failover_used && s_known != nullptr &&
                                              s_known->count > 1;
                    if (can_failover) {
                        std::snprintf(s_failover_failed, sizeof(s_failover_failed), "%s",
                                      credentials.ssid.c_str());
                        s_failover_pending = true;
                        s_reconnecting = true;
                        should_reconnect = true;
                    } else {
                        s_reconnect_suspended = true;
                        s_failover_used = false;
                        attempts_exhausted = true;
                    }
                } else if (eligible) {
                    ++s_reconnect_attempts;
                    should_reconnect = true;
                    s_reconnecting = true;
                }
                attempt = s_reconnect_attempts;
                reconnect_ssid = credentials.ssid;
            }
        }

        if (!suppress) {
            Notify(State::kDisconnected,
                   attempts_exhausted ? "RECONNECT_EXHAUSTED"
                                      : DisconnectReasonToString(lost_reason));
            if (attempts_exhausted) {
                ESP_LOGW(kTag,
                         "Wi-Fi reconnect gave up after %d attempts to ssid=%s; setup AP is the fallback",
                         kMaxReconnectAttempts,
                         reconnect_ssid.empty() ? "<unknown>" : reconnect_ssid.c_str());
                RaiseFallbackAp("reconnect-exhausted");
            } else if (should_reconnect) {
                ESP_LOGI(kTag,
                         "Wi-Fi disconnected; scheduling reconnect %d/%d to ssid=%s",
                         attempt, kMaxReconnectAttempts,
                         reconnect_ssid.empty() ? "<unknown>" : reconnect_ssid.c_str());
                const int64_t delay_us = ReconnectDelayForApClientsUs(attempt);
                if (s_failover_pending) {
                    const int64_t wait_us = delay_us > 0 ? delay_us : 5LL * 1000 * 1000;
                    if (delay_us > 0 || GeminiOutboundActive() || !StartNetworkScan()) {
                        ScheduleDelayedReconnect(wait_us);
                    }
                } else if (delay_us > 0) {
                    ScheduleDelayedReconnect(delay_us);
                    ESP_LOGI(kTag, "AP client connected: reconnect %d/%d delayed %d s", attempt,
                             kMaxReconnectAttempts, static_cast<int>(delay_us / 1000000));
                } else if (!QueueTransition(TransitionRequest::kStartStation, "reconnect")) {
                    std::lock_guard<std::mutex> lock(s_state_mutex);
                    s_reconnecting = false;
                    ESP_LOGW(kTag, "Wi-Fi reconnect queue request failed");
                }
            }
        }
}

void HandleIpEventFromWorker()
{
    uint32_t addr = 0;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        if (!s_got_ip_pending) {
            return;
        }
        s_got_ip_pending = false;
        addr = s_got_ip_addr;
    }
    esp_ip4_addr_t ip = {};
    ip.addr = addr;
    char ip_address[32] = {};
    std::snprintf(ip_address, sizeof(ip_address), IPSTR, IP2STR(&ip));

    int rssi = 0;
    wifi_ap_record_t ap_info = {};
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        rssi = ap_info.rssi;
    }

    CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");
    CancelDelayedReconnect();
    esp_timer_stop(s_ap_subnet_check_timer);  // ESP_ERR_INVALID_STATE if idle: fine
    esp_timer_start_once(s_ap_subnet_check_timer, 100 * 1000);
    Credentials credentials_to_persist = {};
    bool persist_credentials = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_connect_timer_active = false;
        s_reconnecting = false;
        s_reconnect_attempts = 0;
        s_reconnect_suspended = false;
        s_failover_used = false;
        s_connected = true;
        s_ip_address = ip_address;
        s_rssi = rssi;
        if (s_persist_active_credentials_on_success && s_active_credentials.valid()) {
            credentials_to_persist = s_active_credentials;
            persist_credentials = true;
            s_persist_active_credentials_on_success = false;
        }
        if (KnownList() != nullptr && s_active_credentials.valid()) {
            KnownNetworkListMarkConnected(KnownList(), s_active_credentials.ssid.c_str());
        }
    }
    LogInternalHeap("GOT_IP before known-list save");
    if (KnownList() != nullptr) {
        (void)PersistKnownList();
    }
    LogInternalHeap("GOT_IP after known-list save");

    if (persist_credentials) {
        if (!SaveCredentials(credentials_to_persist.ssid, credentials_to_persist.password)) {
            ESP_LOGW(kTag, "Connected but failed to persist Wi-Fi credentials");
        }
    }

    bool hold_ap = false;
    bool ap_up = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        ap_up = s_access_point_mode;
        hold_ap = s_hold_ap_after_connect && s_access_point_mode;
        s_hold_ap_after_connect = false;
        std::snprintf(s_lan_url, sizeof(s_lan_url), "http://%s", ip_address);
    }
    EnsureMdns(addr);
    StartConfigPortal();
    const bool portal_busy = ap_up && (hold_ap || IsAccessPointInUse());
    if (ap_up && !portal_busy) {
        ESP_LOGI(kTag, "STA joined %s; dropping setup AP (portal stays on %s and http://%s.local)",
                 ip_address, s_lan_url, s_mdns_host);
        SetAccessPointEnabled(false, "sta-joined");
    } else {
        ESP_LOGI(kTag, "Portal on LAN %s and http://%s.local%s", s_lan_url, s_mdns_host,
                 portal_busy ? " (setup AP held for the phone)" : "");
    }
    if (hold_ap && s_portal_hold_timer != nullptr) {
        esp_timer_stop(s_portal_hold_timer);
        if (esp_timer_start_once(s_portal_hold_timer, static_cast<uint64_t>(kPortalApHoldUs)) ==
            ESP_OK) {
            ESP_LOGI(kTag, "Portal joined; soft-AP stays up for %d s so the phone can see the result",
                     static_cast<int>(kPortalApHoldUs / (1000 * 1000)));
        }
    }

    Notify(State::kConnected, ip_address);
}

}  // namespace

namespace {

void CheckAccessPointIdle()
{
    if (s_power_off_requested.load()) {
        return;
    }
    bool ap_mode = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        ap_mode = s_access_point_mode;
    }
    if (!ap_mode) {
        return;
    }
    RefreshApStationCount();
    if (s_ap_station_count.load() > 0) {
        TouchApActivity();
        return;
    }
    const int64_t idle_us = esp_timer_get_time() - s_ap_last_activity_us.load();
    if (idle_us < kApIdleOffUs) {
        return;
    }
    ESP_LOGW(kTag, "AP auto-off: no phone joined and no HTTP for %lld s",
             static_cast<long long>(idle_us / (1000 * 1000)));
    SetAccessPointEnabled(false, "ap-idle");
}

}  // namespace

void OnPortalApHoldElapsed(void*);

esp_err_t Init()
{
    if (s_initialized) {
        return ESP_OK;
    }

    esp_timer_create_args_t timer_args = {
        .callback = OnWifiConnectTimeout,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_connect_timer",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_connect_timer));

    esp_timer_create_args_t scan_timer_args = {
        .callback = OnScanTimeout,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_scan_timer",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&scan_timer_args, &s_scan_timeout_timer));

    esp_timer_create_args_t reconnect_timer_args = {
        .callback = OnReconnectDelayElapsed,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_reconnect_delay",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&reconnect_timer_args, &s_reconnect_delay_timer));

    esp_timer_create_args_t subnet_timer_args = {
        .callback = [](void*) { EnsureApSubnetClearOfStation(); },
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_ap_subnet",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&subnet_timer_args, &s_ap_subnet_check_timer));

    esp_timer_create_args_t ap_idle_timer_args = {
        .callback = [](void*) { CheckAccessPointIdle(); },
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_ap_idle",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&ap_idle_timer_args, &s_ap_idle_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_ap_idle_timer, kApIdleCheckPeriodUs));

    esp_timer_create_args_t portal_hold_args = {
        .callback = OnPortalApHoldElapsed,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_portal_hold",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&portal_hold_args, &s_portal_hold_timer));

    s_transition_queue = xQueueCreate(kTransitionQueueDepth, sizeof(TransitionItem));
    if (s_transition_queue == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreatePinnedToCore(TransitionWorker,
                                "wifi_transition",
                                kTransitionTaskStackWords,
                                nullptr,
                                followup_task_config::kPriorityWifiTransition,
                                &s_transition_task,
                                followup_task_config::kSystemCore) != pdPASS) {
        s_transition_task = nullptr;
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreatePinnedToCore(CallbackTask,
                                "wifi_callbacks",
                                kCallbackTaskStackWords,
                                nullptr,
                                followup_task_config::kPriorityWifiCallbacks,
                                &s_callback_task,
                                followup_task_config::kSystemCore) != pdPASS) {
        s_callback_task = nullptr;
        return ESP_ERR_NO_MEM;
    }

    ReloadSavedCredentials();
    {
        const bool enabled = LoadWifiEnabledFromNvs();
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_wifi_enabled = enabled;
    }
    s_initialized = true;
    ESP_LOGI(kTag, "Wi-Fi service initialized");
    return ESP_OK;
}

void Start()
{
    if (!s_initialized && Init() != ESP_OK) {
        return;
    }
    bool enabled = true;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        enabled = s_wifi_enabled;
    }
    if (!enabled) {
        // The user switched Wi-Fi off before the last restart: keep the radio off until they
        // switch it back on (SetWifiEnabled queues the start then).
        ESP_LOGI(kTag, "Wi-Fi switch is off (NVS wifi/enabled); not starting Wi-Fi");
        return;
    }
    QueueTransition(TransitionRequest::kStart, "boot");
}

void SetEventHandler(EventHandler handler, void* context)
{
    std::lock_guard<std::mutex> lock(s_callback_mutex);
    s_event_handler = handler;
    s_event_context = context;
}

void SetScanDeferProvider(ScanDeferProvider provider, void* context)
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    s_scan_defer_provider = provider;
    s_scan_defer_context = context;
}

void SetPortalRouteRegistrar(PortalRouteRegistrar registrar, void* context)
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    s_portal_registrar = registrar;
    s_portal_registrar_context = context;
}

void SetWifiEnabled(bool enabled)
{
    SaveWifiEnabledToNvs(enabled);
    CancelDelayedReconnect();
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_wifi_enabled = enabled;
        s_reconnect_attempts = 0;
        s_reconnect_suspended = false;
    }
    QueueTransition(enabled ? TransitionRequest::kStart : TransitionRequest::kStopWifi,
                    enabled ? "wifi-on" : "wifi-off");
}

void OnPortalApHoldElapsed(void*)
{
    ESP_LOGI(kTag, "Portal result hold elapsed; turning the soft-AP off");
    s_block_ap_auto_restore.store(true);
    SetAccessPointEnabled(false, "portal-hold");
}

void SetAccessPointEnabled(bool enabled, const char* reason)
{
    const char* why = reason != nullptr && reason[0] != '\0'
                          ? reason
                          : (enabled ? "user-ap-on" : "user-ap-off");
    if (enabled && IsConnected() && std::strcmp(why, "gemini-restore") != 0) {
        const UiState state = GetUiState();
        ESP_LOGI(kTag, "AP not started; portal is on the LAN at %s (%s)",
                 state.ap_url.empty() ? state.ip_address.c_str() : state.ap_url.c_str(),
                 state.mdns_host.c_str());
        return;
    }
    if (enabled && std::strcmp(why, "gemini-restore") != 0) {
        s_block_ap_auto_restore.store(false);
        if (s_portal_hold_timer != nullptr) {
            esp_timer_stop(s_portal_hold_timer);
        }
    }
    CancelDelayedReconnect();
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_access_point_mode = enabled;
        if (enabled) {
            s_wifi_enabled = true;
        }
        s_reconnect_attempts = 0;
        s_reconnect_suspended = false;
    }
    QueueTransition(enabled ? TransitionRequest::kEnterAccessPoint
                            : TransitionRequest::kDisableAccessPoint,
                    why);
}

void EnterAccessPointMode()
{
    SetAccessPointEnabled(true);
}

namespace {

bool AccessPointRadioUp()
{
    wifi_mode_t mode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&mode) != ESP_OK) {
        return false;
    }
    return mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA;
}

void WaitForAccessPointDown(uint32_t seen, uint32_t timeout_ms)
{
    const int64_t deadline_us =
        esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000;
    while (esp_timer_get_time() < deadline_us) {
        if (s_ap_quiesce_done.load() != seen && !AccessPointRadioUp()) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    ESP_LOGW(kTag, "Timed out waiting for the soft-AP to stop");
}

void WaitForStationAfterApStop()
{
    if (!HasSavedCredentials()) {
        return;
    }
    constexpr int64_t kWaitUs = 15LL * 1000 * 1000;
    const int64_t deadline_us = esp_timer_get_time() + kWaitUs;
    while (esp_timer_get_time() < deadline_us) {
        if (IsConnected()) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGW(kTag, "Station not back after soft-AP stop; Gemini will try anyway");
}

}  // namespace

void SuspendAccessPointForOutbound()
{
    bool stop = false;
    uint32_t seen = 0;
    {
        std::lock_guard<std::mutex> pause(s_outbound_pause_mutex);
        if (s_outbound_pause_depth == 0) {
            std::lock_guard<std::mutex> state(s_state_mutex);
            if (s_access_point_mode) {
                s_outbound_should_restore = true;
                stop = true;
                seen = s_ap_quiesce_done.load();
            }
        }
        ++s_outbound_pause_depth;
    }
    if (!stop) {
        return;
    }

    ESP_LOGI(kTag, "Gemini outbound: stopping soft-AP and captive portal");
    CancelDelayedReconnect();
    {
        std::lock_guard<std::mutex> state(s_state_mutex);
        s_access_point_mode = false;
        s_reconnect_attempts = 0;
        s_reconnect_suspended = false;
    }
    if (!QueueTransition(TransitionRequest::kDisableAccessPoint, "gemini-pause")) {
        std::lock_guard<std::mutex> pause(s_outbound_pause_mutex);
        std::lock_guard<std::mutex> state(s_state_mutex);
        s_access_point_mode = true;
        s_outbound_should_restore = false;
        ESP_LOGW(kTag, "Could not queue soft-AP stop for Gemini");
        return;
    }
    WaitForAccessPointDown(seen, 8000);
    WaitForStationAfterApStop();
}

void RestoreAccessPointAfterOutbound()
{
    bool restore = false;
    {
        std::lock_guard<std::mutex> pause(s_outbound_pause_mutex);
        if (s_outbound_pause_depth > 0) {
            --s_outbound_pause_depth;
        }
        if (s_outbound_pause_depth == 0 && s_outbound_should_restore) {
            s_outbound_should_restore = false;
            restore = true;
        }
    }
    if (!restore) {
        return;
    }
    if (s_block_ap_auto_restore.load()) {
        ESP_LOGI(kTag, "Skipping soft-AP restore; portal hold already turned it off");
        return;
    }
    ESP_LOGI(kTag, "Gemini outbound: restoring soft-AP and captive portal");
    SetAccessPointEnabled(true, "gemini-restore");
}

bool ConnectToNetwork(const std::string& ssid, const std::string& password, bool save_on_success)
{
    std::string effective_password = password;
    if (effective_password.empty() && KnownList() != nullptr) {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        const int index = KnownNetworkListFind(KnownList(), ssid.c_str());
        if (index >= 0) {
            effective_password = KnownList()->items[index].password;
        }
    }
    if (ssid.empty() || ssid.size() > kKnownSsidMax || effective_password.size() > kKnownPasswordMax) {
        return false;
    }

    CancelDelayedReconnect();
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_wifi_enabled = true;
        s_active_credentials = {.ssid = ssid, .password = effective_password};
        s_persist_active_credentials_on_success = save_on_success;
        s_current_ssid = ssid;
        s_reconnect_attempts = 0;
        s_reconnect_suspended = false;
        s_failover_pending = false;
        s_failover_used = false;
        s_failover_failed[0] = '\0';
        s_hold_ap_after_connect = s_access_point_mode;
    }

    return QueueTransition(TransitionRequest::kStartStation, "connect");
}

bool DisconnectFromNetwork(bool clear_saved_credentials)
{
    CancelDelayedReconnect();
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_clear_saved_credentials_on_disconnect = clear_saved_credentials;
    }
    return QueueTransition(TransitionRequest::kDisconnectStation, "disconnect");
}

bool StartNetworkScan()
{
    if (GeminiOutboundActive()) {
        ESP_LOGI(kTag, "Scan denied: Gemini handshake in progress");
        return false;
    }
    if (s_ap_transition.load()) {
        ESP_LOGI(kTag, "Scan denied: AP transition in progress");
        return false;
    }
    InitializeStack();
    bool preempt_connection = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        if (!s_wifi_enabled) {
            return false;
        }
        if (s_scan_snapshot.state == ScanState::kRunning) {
            // Already scanning; that scan is the answer to this request.
            return true;
        }

        // Preempt the reconnect loop only when we are NOT associated. A scan runs fine
        // against a live connection -- esp_wifi_scan_start is rejected for "connecting",
        // not "connected" -- and the Wi-Fi page starts a scan on every entry, so standing
        // the loop down unconditionally tore down a perfectly good link just for opening
        // the page. When we are mid-connect the loop does have to stand down, because
        // esp_wifi_connect aborts a running scan without ever delivering SCAN_DONE. It
        // stays down until the user connects or toggles Wi-Fi; associating re-arms it.
        preempt_connection = !s_connected;
        if (preempt_connection) {
            s_reconnect_suspended = true;
            s_reconnecting = false;
        }
        s_scan_snapshot.state = ScanState::kRunning;
        s_scan_snapshot.last_error = ESP_OK;
        s_scan_snapshot.networks.clear();
    }

    // Only drop the pending connect deadline when the scan is going to tear the
    // association down; an established link keeps its timer state untouched.
    if (preempt_connection) {
        CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_connect_timer_active = false;
    }

    if (s_scan_timeout_timer != nullptr) {
        CheckOrAbort(esp_timer_stop(s_scan_timeout_timer), "esp_timer_stop");
        const esp_err_t timer_err = esp_timer_start_once(s_scan_timeout_timer, kScanTimeoutUs);
        if (timer_err != ESP_OK) {
            ESP_LOGW(kTag, "Scan watchdog arm failed: %s", esp_err_to_name(timer_err));
        }
    }

    if (!QueueTransition(TransitionRequest::kStartScan, "scan")) {
        ResolveInFlightScan(ESP_ERR_NO_MEM);
        return false;
    }

    Notify(State::kScanning, "NETWORK_SCAN");
    return true;
}

bool ClearSavedCredentials()
{
    return ClearCredentialsFromNvs();
}

void RecoverAfterLightSleep()
{
    if (!s_initialized) {
        return;
    }

    bool wifi_enabled = false;
    bool connected = false;
    bool access_point_mode = false;
    bool reconnecting = false;
    bool has_credentials = false;
    bool reconnect_suspended = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        wifi_enabled = s_wifi_enabled;
        connected = s_connected;
        access_point_mode = s_access_point_mode;
        reconnecting = s_reconnecting;
        reconnect_suspended = s_reconnect_suspended;
        has_credentials = ResolveStationCredentialsLocked().valid();
    }

    if (!wifi_enabled) {
        ESP_LOGI(kTag, "Skipping Wi-Fi recovery after light sleep; Wi-Fi disabled");
        return;
    }

    if (reconnect_suspended && !access_point_mode) {
        // The reconnect loop has already stood down and is waiting for user intent.
        // Recovering here would restart it behind the user's back, and would do so once
        // per wake without ever counting against the attempt budget.
        ESP_LOGI(kTag, "Skipping Wi-Fi recovery after light sleep; reconnect stood down");
        return;
    }

    if (access_point_mode) {
        wifi_mode_t current_mode = WIFI_MODE_NULL;
        const esp_err_t mode_err = esp_wifi_get_mode(&current_mode);
        if (mode_err == ESP_OK &&
            (current_mode == WIFI_MODE_AP || current_mode == WIFI_MODE_APSTA)) {
            ESP_LOGI(kTag, "Wi-Fi AP mode still active after light sleep");
            return;
        }

        ESP_LOGI(kTag, "Recovering Wi-Fi AP mode after light sleep");
        (void)QueueTransition(TransitionRequest::kEnterAccessPoint, "light-sleep");
        return;
    }

    bool link_healthy = connected;
    if (connected) {
        wifi_ap_record_t ap_info = {};
        const esp_err_t ap_err = esp_wifi_sta_get_ap_info(&ap_info);
        link_healthy = ap_err == ESP_OK;
        if (!link_healthy) {
            ESP_LOGW(kTag,
                     "Wi-Fi link check after light sleep failed: %s",
                     esp_err_to_name(ap_err));
        }
    }

    if ((connected && link_healthy) || reconnecting || !has_credentials) {
        ESP_LOGI(kTag,
                 "Wi-Fi recovery after light sleep not needed: connected=%d link_healthy=%d reconnecting=%d has_credentials=%d",
                 connected ? 1 : 0,
                 link_healthy ? 1 : 0,
                 reconnecting ? 1 : 0,
                 has_credentials ? 1 : 0);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_connected = false;
        s_reconnecting = true;
        s_ip_address.clear();
        s_rssi = 0;
    }

    ESP_LOGI(kTag, "Recovering Wi-Fi station after light sleep");
    if (!QueueTransition(TransitionRequest::kStartStation, "light-sleep")) {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_reconnecting = false;
        ESP_LOGW(kTag, "Wi-Fi recovery queue request failed after light sleep");
    }
}

UiState GetUiState()
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    return BuildUiStateLocked();
}

ScanSnapshot GetScanSnapshot()
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    return s_scan_snapshot;
}

bool IsConnected()
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    return s_connected;
}

bool IsAccessPointMode()
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    return s_access_point_mode;
}

bool IsBusy()
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    return s_connect_timer_active || s_reconnecting || s_scan_snapshot.state == ScanState::kRunning;
}

bool HasSavedCredentials()
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    return s_saved_credentials.valid();
}

const char* StateName(State state)
{
    switch (state) {
        case State::kIdle:
            return "idle";
        case State::kScanning:
            return "scanning";
        case State::kScanCompleted:
            return "scan_completed";
        case State::kScanFailed:
            return "scan_failed";
        case State::kConnecting:
            return "connecting";
        case State::kConnected:
            return "connected";
        case State::kDisconnected:
            return "disconnected";
        case State::kAccessPointMode:
            return "access_point";
        default:
            return "unknown";
    }
}

bool IsAccessPointInUse()
{
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        if (!s_access_point_mode) {
            return false;
        }
    }
    if (s_ap_station_count.load() > 0) {
        return true;
    }
    const int64_t last_http = s_last_http_us.load();
    return last_http != 0 && esp_timer_get_time() - last_http < kApRecentHttpUs;
}

void SetStatusJsonDecorator(StatusJsonDecorator decorator, void* context)
{
    s_status_decorator_context = context;
    s_status_decorator = decorator;
}

bool ShutdownForPowerOff(uint32_t timeout_ms)
{
    s_power_off_requested.store(true);
    if (s_ap_idle_timer != nullptr) {
        esp_timer_stop(s_ap_idle_timer);
    }
    CancelDelayedReconnect();
    {
        // In memory only: nothing here is persisted, so the next boot comes up as before.
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_wifi_enabled = false;
        s_access_point_mode = false;
        s_reconnect_suspended = true;
    }
    if (!s_initialized || !s_stack_initialized) {
        return true;
    }
    const uint32_t generation = s_wifi_stop_generation.load();
    const bool queued = QueueTransition(TransitionRequest::kStopWifi, "power-off");
    const int64_t deadline_us = esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000;
    while (queued && s_wifi_stop_generation.load() == generation &&
           esp_timer_get_time() < deadline_us) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (queued && s_wifi_stop_generation.load() != generation) {
        ESP_LOGI(kTag, "Wi-Fi/AP stopped for power-off");
        return true;
    }
    // The transition worker is stuck (or the queue was full): stop the radio directly.
    const esp_err_t err = esp_wifi_stop();
    ESP_LOGW(kTag, "Wi-Fi stop for power-off timed out; esp_wifi_stop -> %s",
             esp_err_to_name(err));
    return false;
}

bool ForgetKnownNetwork(const std::string& ssid)
{
    KnownNetworkList* list = KnownList();
    if (list == nullptr || ssid.empty()) {
        return false;
    }
    bool removed = false;
    bool disconnect = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        removed = KnownNetworkListForget(list, ssid.c_str());
        disconnect = removed && s_current_ssid == ssid;
        if (removed && s_saved_credentials.ssid == ssid) {
            s_saved_credentials = {};
        }
        if (removed && s_active_credentials.ssid == ssid) {
            s_active_credentials = {};
        }
    }
    if (!removed) {
        return false;
    }
    if (!PersistKnownList()) {
        ESP_LOGW(kTag, "Forgot %s in memory but NVS update failed", ssid.c_str());
    }
    if (disconnect) {
        (void)DisconnectFromNetwork(false);
    }
    return true;
}

int CopyKnownSsids(char ssids[][33], int max_count)
{
    if (ssids == nullptr || max_count <= 0 || KnownList() == nullptr) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(s_state_mutex);
    const int count = KnownList()->count < max_count ? KnownList()->count : max_count;
    for (int index = 0; index < count; ++index) {
        std::snprintf(ssids[index], 33, "%s", KnownList()->items[index].ssid);
    }
    return count;
}

}  // namespace wifi_service
