#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <cstdint>

// Events delivered to the launcher menu and to the demo applications.
enum class LauncherEventType : uint8_t {
    ButtonClick,      // BOOT button short click
    ButtonLongPress,  // BOOT button long press
    Key,              // character received on the serial console (value = character)
    TouchButton,      // on-screen button pressed (value = launcher button id)
    DebugSnapshot,    // console 's': dump a JPEG of the screen over the console
    StatusTick,       // posted every few seconds while the launcher runs (refresh the battery)
};

struct LauncherEvent {
    LauncherEventType type;
    int value;
};

// Ids of the on-screen buttons that post TouchButton events.
// Applications use ids >= kLauncherButtonUser for their own buttons.
enum LauncherButtonId : int {
    kLauncherButtonBack = 0,
    kLauncherButtonUser = 100,
};

#if CONFIG_LAUNCHER_ENABLE

#include <atomic>

// Posts an event to the launcher. Events are dropped while the launcher is inactive.
void LauncherPostEvent(LauncherEventType type, int value);

// True while the launcher menu or one of its applications owns the device.
bool LauncherIsActive();

// Debug helper: captures the current screen and prints it as base64 JPEG between
// SNAPSHOT-BEGIN/END markers. Must be called from the launcher task, not from LVGL.
void LauncherDebugSnapshot();

// Application launcher shown at boot. Xiaozhi is only started once the user selects it.
class Launcher {
public:
    static Launcher& GetInstance() {
        static Launcher instance;
        return instance;
    }

    // Shows the menu and runs whatever the user picks. Returns once Xiaozhi is selected,
    // or immediately (starting nothing) when the board has no LVGL display.
    void Run();

    // Hooks for the board's BOOT button callbacks. They return true while the launcher
    // owns the device, in which case the board must not forward the press to Application.
    static bool HandleButtonClick();
    static bool HandleButtonLongPress();

private:
    Launcher() = default;
    void RunTask();

    SemaphoreHandle_t done_ = nullptr;
};

#endif  // CONFIG_LAUNCHER_ENABLE
