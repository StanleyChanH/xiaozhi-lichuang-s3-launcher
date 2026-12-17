#pragma once

#include <cstdint>

#if CONFIG_LAUNCHER_ENABLE

// Battery of the board, for the launcher menu and for Xiaozhi's status bar
// (LichuangDevBoard::GetBatteryLevel).
struct LauncherBatteryStatus {
    int percent = 0;      // 0..100, from the gauge
    int millivolts = 0;   // battery voltage
    int current_ma = 0;   // through the sense resistor, positive while charging
    bool charging = false;
    bool discharging = false;
};

// Samples the SY6302 fuel gauge in the background. Only some revisions of the board
// carry it; the indicator stays hidden when it does not answer.
class LauncherBattery {
public:
    static LauncherBattery& GetInstance() {
        static LauncherBattery instance;
        return instance;
    }

    // Starts the sampling task; call once before the first Read().
    void Start();

    // Copies the latest sample. Returns false while the board has no gauge or the gauge
    // has not answered yet.
    bool Read(LauncherBatteryStatus& status);
};

#endif  // CONFIG_LAUNCHER_ENABLE
