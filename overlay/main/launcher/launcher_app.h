#pragma once

#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <lvgl.h>

#include "launcher.h"
#include "launcher_ui.h"

#if CONFIG_LAUNCHER_ENABLE

// Base class for the hardware demo applications listed by the launcher.
class LauncherApp {
public:
    virtual ~LauncherApp() = default;

    virtual const char* name() const = 0;
    virtual const char* description() const = 0;
    // Applications whose hardware is missing are not listed.
    virtual bool IsAvailable() { return true; }
    // FontAwesome glyph (LAUNCHER_ICON_*) and neon colour of the menu tile.
    virtual const char* icon() const { return ""; }
    virtual uint32_t accent() const { return launcher_ui::kColorAccent; }

    // Builds the screen, dispatches input until RequestExit() is called, then tears it down.
    void Run(QueueHandle_t queue);

protected:
    // Content area below the title bar. Valid from OnStart() until OnStop().
    lv_obj_t* content_ = nullptr;
    int content_width_ = 0;
    int content_height_ = 0;

    // All On* hooks but OnEvent()/OnTick() run with the LVGL mutex held.
    virtual void OnStart() {}
    virtual void OnEvent(const LauncherEvent& event) { (void)event; }
    virtual void OnTick() {}
    virtual void OnStop() {}
    // How long Run() waits for an event before calling OnTick() again.
    virtual uint32_t tick_interval_ms() const { return 20; }

    void RequestExit() { exit_requested_ = true; }

private:
    void BuildScreen();

    lv_obj_t* root_ = nullptr;
    bool exit_requested_ = false;
};

// Menu positions of the demo applications, behind the Xiaozhi entry.
enum LauncherAppOrder : int {
    kOrderSystemInfo = 1,
    kOrderToolbox = 2,
    kOrderBacklight = 3,
    kOrderCamera = 4,
    kOrderRecorder = 5,
    kOrderSpectrum = 6,
    kOrderTone = 7,
    kOrderImu = 8,
    kOrderSdCard = 9,
    kOrderWifiScan = 10,
};

// Adds an application to the launcher menu. Instantiate one per application as a
// file-scope static object; `order` fixes its position in the menu.
class LauncherAppRegistration {
public:
    using Factory = std::function<std::unique_ptr<LauncherApp>()>;
    LauncherAppRegistration(int order, Factory factory);
};

// Application factories in menu order.
const std::vector<LauncherAppRegistration::Factory>& LauncherAppRegistry();

#endif  // CONFIG_LAUNCHER_ENABLE
