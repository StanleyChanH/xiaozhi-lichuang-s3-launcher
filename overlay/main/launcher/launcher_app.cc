#include "launcher_app.h"

#if CONFIG_LAUNCHER_ENABLE

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <algorithm>
#include <utility>
#include <vector>

#include "launcher_ui.h"

#define TAG "LauncherApp"

namespace {

struct RegistryEntry {
    int order;
    LauncherAppRegistration::Factory factory;
};

// Filled by the LauncherAppRegistration constructors before app_main() runs.
std::vector<RegistryEntry>& Registry() {
    static std::vector<RegistryEntry> registry;
    return registry;
}

}  // namespace

LauncherAppRegistration::LauncherAppRegistration(int order, Factory factory) {
    Registry().push_back({order, std::move(factory)});
}

const std::vector<LauncherAppRegistration::Factory>& LauncherAppRegistry() {
    // C++ does not define the order in which translation units are initialised, so the
    // registry is sorted by the order each application asked for.
    static const std::vector<LauncherAppRegistration::Factory> factories = [] {
        auto& entries = Registry();
        std::stable_sort(
            entries.begin(), entries.end(),
            [](const RegistryEntry& a, const RegistryEntry& b) { return a.order < b.order; });
        std::vector<LauncherAppRegistration::Factory> result;
        for (const auto& entry : entries) {
            result.push_back(entry.factory);
        }
        return result;
    }();
    return factories;
}

void LauncherApp::BuildScreen() {
    using namespace launcher_ui;
    const int width = lv_display_get_horizontal_resolution(lv_display_get_default());
    const int height = lv_display_get_vertical_resolution(lv_display_get_default());

    root_ = CreatePanel(lv_screen_active(), 0, 0, width, height, kColorBackground, 0);
    CreateBackground(root_);

    // Header over the background: back button, title between two marks, and a neon rule.
    lv_obj_t* title_bar = CreatePanel(root_, 0, 0, width, kTitleBarHeight, kColorBackground, 0);
    lv_obj_set_style_bg_opa(title_bar, LV_OPA_TRANSP, 0);
    CreateButton(title_bar, LAUNCHER_ICON_BACK " 返回", kLauncherButtonBack, 4, 3, 58,
                 kTitleBarHeight - 6, kColorSurface);
    lv_obj_t* title = CreateLabel(title_bar, name(), &launcher_font_14, kColorText);
    lv_obj_align(title, LV_ALIGN_CENTER, 8, 0);
    for (int side = 0; side < 2; side++) {
        lv_obj_t* mark = CreatePanel(title_bar, 0, 0, 2, 10, kColorAccent, 0);
        lv_obj_align_to(mark, title, side == 0 ? LV_ALIGN_OUT_LEFT_MID : LV_ALIGN_OUT_RIGHT_MID,
                        side == 0 ? -8 : 8, 0);
    }
    CreateGradientLine(root_, 0, kTitleBarHeight - 1, width, 1, kHeaderRule);

    content_ = CreatePanel(root_, 0, kTitleBarHeight, width, height - kTitleBarHeight,
                           kColorBackground, 0);
    lv_obj_set_style_bg_opa(content_, LV_OPA_TRANSP, 0);
    content_width_ = width;
    content_height_ = height - kTitleBarHeight;
}

void LauncherApp::Run(QueueHandle_t queue) {
    exit_requested_ = false;
    xQueueReset(queue);
    {
        launcher_ui::LvglLock lock;
        BuildScreen();
        OnStart();
    }
    ESP_LOGI(TAG, "enter '%s' (free internal heap %u, minimum ever %u)", name(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));

    while (!exit_requested_) {
        LauncherEvent event{};
        if (xQueueReceive(queue, &event, pdMS_TO_TICKS(tick_interval_ms())) != pdTRUE) {
            OnTick();
            continue;
        }
        if (event.type == LauncherEventType::DebugSnapshot) {
            // Debug screen capture requested from the console.
            LauncherDebugSnapshot();
            continue;
        }
        switch (event.type) {
            case LauncherEventType::ButtonLongPress:
                // Universal exit: hold the BOOT button.
                exit_requested_ = true;
                break;
            case LauncherEventType::TouchButton:
                if (event.value == kLauncherButtonBack) {
                    exit_requested_ = true;
                } else {
                    OnEvent(event);
                }
                break;
            case LauncherEventType::Key:
                if (event.value == 'q' || event.value == 'Q' || event.value == 27 ||
                    event.value == 8) {
                    // 'q', Esc and Backspace leave the application.
                    exit_requested_ = true;
                } else {
                    OnEvent(event);
                }
                break;
            default:
                OnEvent(event);
                break;
        }
    }

    {
        launcher_ui::LvglLock lock;
        OnStop();
        lv_obj_delete(root_);
        root_ = nullptr;
        content_ = nullptr;
    }
    // Give the finger time to leave the screen so the returning menu does not get pressed.
    vTaskDelay(pdMS_TO_TICKS(250));
    xQueueReset(queue);
    ESP_LOGI(TAG, "leave '%s' (free internal heap %u, minimum ever %u)", name(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
}

#endif  // CONFIG_LAUNCHER_ENABLE
