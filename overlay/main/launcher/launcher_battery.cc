#include "launcher_battery.h"

#if CONFIG_LAUNCHER_ENABLE

#include <driver/i2c_master.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>

#include "board.h"
#include "launcher.h"

#define TAG "LauncherBattery"

namespace {

// SY6302 fuel gauge of the board revisions that have a battery ("Battery Gauge" in the
// schematic, 10 mOhm sense resistor). 16-bit registers in little-endian order; this is
// what reading from register 0x00 on returns, verified against the board:
//   0x00  battery voltage, mV
//   0x04  current through the sense resistor, mA, positive while charging
//   0x08  full charge capacity, 0.1 mAh
//   0x0E  state of charge, %; bit 1 toggles with the gauge's conversions
//   0x36  remaining capacity, 0.1 mAh
constexpr uint8_t kGaugeAddress = 0x55;
constexpr uint8_t kFirstRegister = 0x00;
constexpr uint8_t kLastRegister = 0x11;  // everything the status needs, in one read
constexpr int kSamplePeriodMs = 1000;
// Currents this small are noise around zero: the battery is neither charged nor loaded.
constexpr int kCurrentNoiseMa = 25;
// Reads that must fail in a row before the gauge counts as gone.
constexpr int kFailureLimit = 5;

std::atomic<bool> g_present{false};
std::atomic<int> g_percent{0};
std::atomic<int> g_millivolts{0};
std::atomic<int> g_current{0};
std::atomic<int> g_state{0};  // 0 at rest, 1 charging, 2 discharging
std::atomic<bool> g_started{false};

int Word(const uint8_t* data, uint8_t reg) {
    return static_cast<int16_t>(data[reg] | (data[reg + 1] << 8));
}

void SampleTask(void* arg) {
    (void)arg;
    i2c_master_bus_handle_t bus = Board::GetInstance().GetI2cBusHandle();
    i2c_master_dev_handle_t gauge = nullptr;
    i2c_device_config_t config = {};
    config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    config.device_address = kGaugeAddress;
    config.scl_speed_hz = 100000;
    if (bus == nullptr || i2c_master_bus_add_device(bus, &config, &gauge) != ESP_OK) {
        ESP_LOGW(TAG, "The board has no I2C bus for the fuel gauge");
        g_started = false;
        vTaskDelete(nullptr);
        return;
    }

    uint8_t data[kLastRegister - kFirstRegister + 1];
    int failures = kFailureLimit;
    for (;;) {
        uint8_t reg = kFirstRegister;
        const esp_err_t err = i2c_master_transmit_receive(gauge, &reg, 1, data, sizeof(data), 50);
        const int millivolts = err == ESP_OK ? Word(data, 0x00) : 0;
        const int percent = err == ESP_OK ? (data[0x0E] & ~0x02) : 101;
        // A board without the gauge does not acknowledge at all; the ranges only guard
        // against a report read while the gauge is still starting up.
        if (err == ESP_OK && millivolts >= 2000 && millivolts <= 5000 && percent <= 100) {
            const int current = Word(data, 0x04);
            g_millivolts = millivolts;
            g_percent = percent;
            g_current = current;
            g_state = current > kCurrentNoiseMa ? 1 : current < -kCurrentNoiseMa ? 2 : 0;
            if (!g_present.exchange(true)) {
                ESP_LOGI(TAG, "SY6302 fuel gauge found: %d mV, %d %%", millivolts, percent);
                // Let the menu show the indicator now instead of at its next periodic
                // refresh. The sample is published first: the menu task has priority.
                LauncherPostEvent(LauncherEventType::StatusTick, 0);
            }
            failures = 0;
        } else if (failures < kFailureLimit) {
            if (++failures == kFailureLimit && g_present) {
                ESP_LOGW(TAG, "The fuel gauge stopped answering (%s)", esp_err_to_name(err));
                g_present = false;
                LauncherPostEvent(LauncherEventType::StatusTick, 0);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(kSamplePeriodMs));
    }
}

}  // namespace

void LauncherBattery::Start() {
    if (g_started.exchange(true)) {
        return;
    }
    if (xTaskCreate(SampleTask, "launcher_batt", 3072, nullptr, 3, nullptr) != pdPASS) {
        g_started = false;
        ESP_LOGW(TAG, "Failed to start the battery sampling task");
    }
}

bool LauncherBattery::Read(LauncherBatteryStatus& status) {
    if (!g_present) {
        return false;
    }
    status.percent = g_percent;
    status.millivolts = g_millivolts;
    status.current_ma = g_current;
    status.charging = g_state == 1;
    status.discharging = g_state == 2;
    return true;
}

#endif  // CONFIG_LAUNCHER_ENABLE
