#ifndef WIFI_SERVICE_H_
#define WIFI_SERVICE_H_

#include <string>
#include <vector>

#include "esp_err.h"
#include "esp_http_server.h"
#include "esp_wifi_types.h"

struct cJSON;

namespace wifi_service {

enum class State {
    kIdle,
    kScanning,
    kScanCompleted,
    kScanFailed,
    kConnecting,
    kConnected,
    kDisconnected,
    kAccessPointMode,
};

enum class ScanState : uint8_t {
    kIdle = 0,
    kRunning,
    kComplete,
    kFailed,
};

struct ScannedNetwork {
    std::string ssid;
    int rssi = 0;
    wifi_auth_mode_t auth_mode = WIFI_AUTH_OPEN;

    bool IsOpen() const { return auth_mode == WIFI_AUTH_OPEN; }
};

struct ScanSnapshot {
    ScanState state = ScanState::kIdle;
    std::vector<ScannedNetwork> networks = {};
    esp_err_t last_error = ESP_OK;
};

struct UiState {
    bool wifi_enabled = true;
    bool connected = false;
    bool access_point_mode = false;
    bool reconnecting = false;
    bool has_saved_credentials = false;
    std::string ssid;
    std::string ip_address;
    std::string ap_ssid;
    std::string ap_url;
    // "followup-a4dfb0.local" once Wi-Fi has started. Empty before that.
    std::string mdns_host;
    int rssi = 0;
};

struct Event {
    State state = State::kIdle;
    std::string detail;
    UiState ui_state = {};
};

using EventHandler = void (*)(const Event& event, void* context);
using PortalRouteRegistrar = void (*)(httpd_handle_t server, void* context);

esp_err_t Init();
void Start();
void SetEventHandler(EventHandler handler, void* context);
void SetPortalRouteRegistrar(PortalRouteRegistrar registrar, void* context);

// Returns true while it is a bad moment to put the radio on air. A scan is the noisiest
// RF the device does -- channel hopping at TX power -- and an e-paper refresh drives the
// panel's charge pump hard, so overlapping them browns out the update. wifi_service has no
// business knowing about the display, so the owner supplies this.
using ScanDeferProvider = bool (*)(void* context);
void SetScanDeferProvider(ScanDeferProvider provider, void* context);
// The user's Wi-Fi switch; also saved to NVS (wifi/enabled) so it survives restarts.
void SetWifiEnabled(bool enabled);
// `reason` is a short literal for the serial log. Null means a user toggle.
void SetAccessPointEnabled(bool enabled, const char* reason = nullptr);
void EnterAccessPointMode();

// Drop the soft-AP and its captive portal (HTTP server and DNS) if they are up,
// so a Gemini TLS handshake can get a contiguous internal block. When the
// station is already associated this only switches the mode; it does not call
// esp_wifi_stop, so the STA link and its IP stay up. Nested calls keep the AP
// down until the matching Restore. Nothing is written to NVS: a restart still
// comes up with the AP off.
void SuspendAccessPointForOutbound();
// Pair with Suspend. Brings the AP and portal back only if they were running
// when the outermost Suspend ran.
void RestoreAccessPointAfterOutbound();
bool ConnectToNetwork(const std::string& ssid, const std::string& password,
                      bool save_on_success = true);
bool DisconnectFromNetwork(bool clear_saved_credentials = true);
bool StartNetworkScan();
bool ClearSavedCredentials();
// Removes one saved network. If it is the one currently associated, disconnects.
bool ForgetKnownNetwork(const std::string& ssid);
int CopyKnownSsids(char ssids[][33], int max_count);
void RecoverAfterLightSleep();

UiState GetUiState();
ScanSnapshot GetScanSnapshot();
bool IsConnected();
bool IsAccessPointMode();
bool IsBusy();
bool HasSavedCredentials();

// True while the soft-AP is up AND in use: a phone is joined, or the portal's httpd saw a
// request in the last 2 minutes. An idle AP doesn't hold the auto-sleep blocker, and it
// turns itself off after 10 minutes with no phone and no HTTP.
bool IsAccessPointInUse();

// Adds extra fields to the /api/status JSON (e.g. the PMIC power-on/off reason).
using StatusJsonDecorator = void (*)(cJSON* root, void* context);
void SetStatusJsonDecorator(StatusJsonDecorator decorator, void* context);

// Power-off only: stops the AP, the station and the radio (in memory, nothing persisted),
// waiting up to timeout_ms for the transition worker. Returns false if it had to fall back
// to a direct esp_wifi_stop().
bool ShutdownForPowerOff(uint32_t timeout_ms = 3000);

const char* StateName(State state);

}  // namespace wifi_service

#endif  // WIFI_SERVICE_H_
