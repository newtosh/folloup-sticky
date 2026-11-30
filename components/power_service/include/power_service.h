#ifndef POWER_SERVICE_H_
#define POWER_SERVICE_H_

#include <cstdint>
#include <ctime>

#include "esp_err.h"

namespace power_service {

enum class ChargeState {
    kUnknown,
    kCharging,
    kNotCharging,
};

struct BatteryStatus {
    bool available = false;
    uint16_t voltage_mv = 0;
    int16_t current_ma = 0;
    int16_t average_current_ma = 0;
    uint16_t remaining_capacity_mah = 0;
    uint16_t full_charge_capacity_mah = 0;
    uint16_t state_of_charge_percent = 0;
    uint16_t state_of_health_percent = 0;
    uint16_t cycle_count = 0;
    float temperature_c = 0.0f;
    uint16_t status_bits = 0;
    bool full_charge_detected = false;
    bool low_battery_10_percent = false;
    bool operation_status_available = false;
    uint16_t operation_status_bits = 0;
    uint8_t operation_security_state = 0;
    bool operation_config_update = false;
    bool operation_btp_interrupt = false;
    bool btp_thresholds_available = false;
    uint16_t btp_discharge_set = 0;
    uint16_t btp_charge_set = 0;
    bool interrupt_level_available = false;
    int interrupt_level = 0;
};

struct RtcStatus {
    bool available = false;
    uint8_t control_status_2 = 0;
    bool alarm_flag = false;
    bool timer_flag = false;
    bool alarm_interrupt_enabled = false;
    bool timer_interrupt_enabled = false;
};

struct Status {
    bool initialized = false;
    bool charger_enabled = false;
    ChargeState charge_state = ChargeState::kUnknown;
    bool power_input_valid = false;
    int power_input_sense_mv = 0;
    int power_input_raw_average = 0;
    int power_input_raw_min = 0;
    int power_input_raw_max = 0;
    int power_input_sample_count = 0;
    bool usb_detected = false;
    RtcStatus rtc = {};
    BatteryStatus battery = {};
};

esp_err_t Init();
esp_err_t EnablePowerHold();
esp_err_t ReadStatus(Status* out_status);
void LogDebugStatus();
esp_err_t SetChargerEnabled(bool enabled);
esp_err_t ReadRtcTime(std::tm* out_time);
esp_err_t WriteRtcTime(const std::tm& time);
// What the PMIC says powered the board on this boot (REG20) and what powered it off last
// time (REG21), read once at power-hold time. raw is -1 when the read failed.
struct PmicPowerReason {
    bool valid = false;
    int on_raw = -1;
    int off_raw = -1;
    char on_text[96] = "unknown";
    char off_text[128] = "unknown";
};
PmicPowerReason GetPmicPowerReason();

// Live VBUS check over I2C (not the 2 s telemetry cache). False when the PMIC is unreadable.
bool IsUsbPowerPresentNow();

// Stops the background battery/RTC poller so nothing else talks to the sensor bus while
// the board is being shut down.
void StopTelemetryForShutdown();

// Verified soft power-off: clears RTC interrupt flags, masks and clears every PMIC IRQ,
// writes the power-off bit (REG10 bit0) and retries up to `attempts` times if the board is
// still alive 500 ms later. Only returns if the board is still running: ESP_ERR_INVALID_STATE
// when VBUS turned up (USB keeps the PMIC on), ESP_FAIL when every attempt was ignored.
esp_err_t PowerOffVerified(int attempts = 3);

}  // namespace power_service

#endif  // POWER_SERVICE_H_
