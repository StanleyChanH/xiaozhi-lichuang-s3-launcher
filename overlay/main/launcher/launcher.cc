#include "launcher.h"

#if CONFIG_LAUNCHER_ENABLE

#include <esp_app_desc.h>
#include <esp_crc.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "board.h"
#include "display.h"
#include "jpg/image_to_jpeg.h"
#include "launcher_app.h"
#include "launcher_battery.h"
#include "launcher_console.h"
#include "launcher_ui.h"

#define TAG "Launcher"

namespace {

// Index of the "start Xiaozhi" entry, which is always first.
constexpr int kXiaozhiIndex = 0;
constexpr int kColumns = 3;
constexpr int kTileWidth = 96;
constexpr int kTileHeight = 40;
constexpr int kTileGap = 6;
constexpr int kFooterHeight = 22;
// A number typed on the console is complete once no further digit arrives in this time.
constexpr int kTypedNumberWaitMs = 700;
// How often the menu asks for a fresh battery sample.
constexpr int64_t kStatusPeriodUs = 5 * 1000 * 1000;

std::atomic<bool> g_active{false};
QueueHandle_t g_queue = nullptr;

struct MenuItem {
    const char* name;
    const char* description;
};

// Battery indicator in the title bar: an outline whose fill shows the level, then the
// percentage. Hidden while the board has no fuel gauge.
class BatteryIndicator {
public:
    // All methods are called with the LVGL mutex held.
    explicit BatteryIndicator(lv_obj_t* parent) {
        using namespace launcher_ui;
        root_ = CreatePanel(parent, 0, 0, kWidth, kHeight, kColorSurface, 0);
        body_ = CreatePanel(root_, 0, (kHeight - kBodyHeight) / 2, kBodyWidth, kBodyHeight,
                            kColorSurface, 2);
        lv_obj_set_style_border_color(body_, lv_color_hex(kColorTextDim), 0);
        lv_obj_set_style_border_width(body_, 1, 0);
        lv_obj_set_style_border_opa(body_, LV_OPA_COVER, 0);
        fill_ = CreatePanel(body_, 0, 0, 0, kBodyHeight - 4, kColorText, 1);
        CreatePanel(root_, kBodyWidth, kHeight / 2 - 2, 2, 4, kColorTextDim, 0);
        text_ = CreateLabel(root_, "", &launcher_font_14, kColorText);
        lv_obj_set_pos(text_, kBodyWidth + 6, 0);
        Hide();
    }

    void Show() {
        lv_obj_remove_flag(root_, LV_OBJ_FLAG_HIDDEN);
    }

    void Hide() {
        lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
    }

    lv_obj_t* root() const { return root_; }

    void Set(const LauncherBatteryStatus& status) {
        using namespace launcher_ui;
        const int level = std::clamp(status.percent, 0, 100);
        // Inside the 1 px border; a nearly empty battery keeps a visible sliver.
        const int inner = kBodyWidth - 4;
        lv_obj_set_width(fill_, level == 0 ? 0 : std::max(inner * level / 100, 2));
        uint32_t color = kColorText;
        if (status.charging) {
            color = kColorSuccess;
        } else if (level <= 10) {
            color = kColorDanger;
        } else if (level <= 20) {
            color = kColorWarning;
        }
        lv_obj_set_style_bg_color(fill_, lv_color_hex(color), 0);
        lv_obj_set_style_text_color(text_, lv_color_hex(color), 0);
        char text[8];
        snprintf(text, sizeof(text), "%d%%", level);
        lv_label_set_text(text_, text);
    }

private:
    static constexpr int kBodyWidth = 20;
    static constexpr int kBodyHeight = 10;
    static constexpr int kWidth = kBodyWidth + 6 + 38;
    static constexpr int kHeight = 14;

    lv_obj_t* root_ = nullptr;
    lv_obj_t* body_ = nullptr;
    lv_obj_t* fill_ = nullptr;
    lv_obj_t* text_ = nullptr;
};

// Returns the highlight step for a navigation key, or 0 when the key is not one.
// Vim-style hjkl work everywhere; the arrow keys arrive as ESC [ A/B/C/D.
int NavigationStep(int key) {
    switch (key) {
        case 'k':
        case 'A':  // arrow up
            return -kColumns;
        case 'j':
        case 'B':  // arrow down
            return kColumns;
        case 'h':
        case 'D':  // arrow left
            return -1;
        case 'l':
        case 'C':  // arrow right
            return 1;
        default:
            return 0;
    }
}

void TileEventHandler(lv_event_t* event) {
    if (lv_event_get_code(event) != LV_EVENT_CLICKED) {
        return;
    }
    const auto index = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(event)));
    LauncherPostEvent(LauncherEventType::TouchButton, kLauncherButtonUser + index);
}

// Grid of tiles with a footer describing the highlighted entry. Touching a tile runs it;
// the BOOT button moves the highlight (click) and confirms (long press).
class Menu {
public:
    explicit Menu(std::vector<MenuItem> items) : items_(std::move(items)) {}

    const std::vector<MenuItem>& items() const { return items_; }

    // Show(), Hide() and Destroy() are called with the LVGL mutex held.
    void Show() {
        if (root_ == nullptr) {
            Build();
        }
        lv_obj_remove_flag(root_, LV_OBJ_FLAG_HIDDEN);
        SetHighlight(highlight_);
    }
    void Hide() {
        if (root_ != nullptr) {
            lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    void Destroy() {
        if (root_ != nullptr) {
            lv_obj_delete(root_);
            root_ = nullptr;
            footer_ = nullptr;
            tiles_.clear();
        }
    }

    // Runs until an entry is activated and returns its index.
    int Run() {
        int escape_state = 0;  // 0: none, 1: ESC seen, 2: ESC [ seen
        int typed = -1;        // number typed on the console, -1 when none
        for (;;) {
            LauncherEvent event{};
            const TickType_t timeout =
                typed > 0 ? pdMS_TO_TICKS(kTypedNumberWaitMs) : portMAX_DELAY;
            if (xQueueReceive(g_queue, &event, timeout) != pdTRUE) {
                const int index = typed - 1;
                typed = -1;
                if (index >= 0 && index < count()) {
                    return index;
                }
                continue;
            }
            if (event.type == LauncherEventType::DebugSnapshot) {
                LauncherDebugSnapshot();
                continue;
            }
            if (event.type == LauncherEventType::StatusTick) {
                launcher_ui::LvglLock lock;
                UpdateBattery();
                continue;
            }
            const int number = typed;
            typed = -1;
            switch (event.type) {
                case LauncherEventType::ButtonClick:
                    MoveHighlight(1);
                    break;
                case LauncherEventType::ButtonLongPress:
                    return highlight_;
                case LauncherEventType::TouchButton:
                    if (event.value >= kLauncherButtonUser) {
                        return event.value - kLauncherButtonUser;
                    }
                    break;
                case LauncherEventType::Key: {
                    const int key = event.value;
                    if (escape_state == 1) {
                        escape_state = key == '[' ? 2 : 0;
                        break;
                    }
                    if (escape_state == 2) {
                        escape_state = 0;
                        MoveHighlight(NavigationStep(key));
                        break;
                    }
                    if (key == 27) {
                        escape_state = 1;
                    } else if (key == '\r' || key == '\n') {
                        return highlight_;
                    } else if ((key >= '1' && key <= '9') || (key == '0' && number > 0)) {
                        const int value = number > 0 ? number * 10 + (key - '0') : key - '0';
                        if (value > count()) {
                            break;
                        }
                        if (value * 10 <= count()) {
                            typed = value;  // a second digit may follow
                        } else {
                            return value - 1;
                        }
                    } else {
                        MoveHighlight(NavigationStep(key));
                    }
                    break;
                }
                default:
                    break;
            }
        }
    }

private:
    int count() const { return static_cast<int>(items_.size()); }

    // LVGL mutex held. The gauge needs a moment after boot before it answers, hence the
    // periodic refresh rather than a single check.
    void UpdateBattery() {
        LauncherBatteryStatus status;
        if (LauncherBattery::GetInstance().Read(status)) {
            battery_->Set(status);
            battery_->Show();
        } else {
            battery_->Hide();
        }
    }

    // Builds the menu once; it is hidden and shown again around each application.
    void Build() {
        using namespace launcher_ui;
        const int width = lv_display_get_horizontal_resolution(lv_display_get_default());
        const int height = lv_display_get_vertical_resolution(lv_display_get_default());

        root_ = CreatePanel(lv_screen_active(), 0, 0, width, height, kColorBackground, 0);
        lv_obj_t* header = CreatePanel(root_, 0, 0, width, kTitleBarHeight, kColorSurface, 0);
        lv_obj_t* title = CreateLabel(header, "实战派启动器", &launcher_font_14, kColorText);
        lv_obj_align(title, LV_ALIGN_LEFT_MID, 8, 0);
        char version[40];
        snprintf(version, sizeof(version), "v%s", esp_app_get_description()->version);
        lv_obj_t* version_label = CreateLabel(header, version, &launcher_font_14, kColorTextDim);
        lv_obj_align(version_label, LV_ALIGN_RIGHT_MID, -8, 0);

        battery_ = std::make_unique<BatteryIndicator>(header);
        lv_obj_align_to(battery_->root(), version_label, LV_ALIGN_OUT_LEFT_MID, -12, 0);
        UpdateBattery();

        lv_obj_t* grid = lv_obj_create(root_);
        lv_obj_set_style_bg_opa(grid, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(grid, 0, 0);
        lv_obj_set_style_radius(grid, 0, 0);
        lv_obj_set_style_pad_all(grid, kTileGap, 0);
        lv_obj_set_style_pad_gap(grid, kTileGap, 0);
        lv_obj_set_pos(grid, 0, kTitleBarHeight);
        lv_obj_set_size(grid, width, height - kTitleBarHeight - kFooterHeight);
        lv_obj_set_scroll_dir(grid, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(grid, LV_SCROLLBAR_MODE_AUTO);
        lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
        lv_obj_set_flex_align(grid, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

        for (int index = 0; index < count(); index++) {
            const bool is_xiaozhi = index == kXiaozhiIndex;
            lv_obj_t* tile = lv_button_create(grid);
            lv_obj_set_size(tile, kTileWidth, kTileHeight);
            lv_obj_set_style_bg_color(tile, lv_color_hex(is_xiaozhi ? 0x0E7490 : kColorSurface), 0);
            lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(tile, 10, 0);
            // The highlight is the only frame the tiles ever show.
            lv_obj_set_style_outline_width(tile, 0, 0);
            lv_obj_set_style_shadow_width(tile, 0, 0);
            lv_obj_set_style_border_color(tile, lv_color_hex(kColorAccent), 0);
            lv_obj_set_style_border_opa(tile, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(tile, 3, 0);
            lv_obj_t* label = CreateLabel(tile, items_[index].name, &launcher_font_20, kColorText);
            lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_center(label);
            lv_obj_add_event_cb(tile, TileEventHandler, LV_EVENT_CLICKED,
                                reinterpret_cast<void*>(static_cast<intptr_t>(index)));
            tiles_.push_back(tile);
        }

        footer_ = CreateLabel(root_, "", &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(footer_, 6, height - kFooterHeight + 3);
        lv_obj_set_size(footer_, width - 12, kFooterHeight - 3);
        lv_label_set_long_mode(footer_, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_align(footer_, LV_TEXT_ALIGN_CENTER, 0);
    }

    // LVGL mutex held.
    void SetHighlight(int index) {
        highlight_ = index;
        for (size_t i = 0; i < tiles_.size(); i++) {
            const bool highlighted = static_cast<int>(i) == index;
            lv_obj_set_style_border_opa(tiles_[i], highlighted ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        }
        if (index >= 0 && index < static_cast<int>(tiles_.size())) {
            lv_obj_scroll_to_view(tiles_[index], LV_ANIM_OFF);
        }
        lv_label_set_text(footer_, items_[index].description);
    }

    void MoveHighlight(int step) {
        if (step == 0) {
            return;
        }
        int index = (highlight_ + step) % count();
        if (index < 0) {
            index += count();
        }
        launcher_ui::LvglLock lock;
        SetHighlight(index);
    }

    std::vector<MenuItem> items_;
    std::vector<lv_obj_t*> tiles_;
    std::unique_ptr<BatteryIndicator> battery_;
    lv_obj_t* root_ = nullptr;
    lv_obj_t* footer_ = nullptr;
    int highlight_ = kXiaozhiIndex;
};

void PrintMenu(const Menu& menu) {
    printf("\n==== Launcher ====\n");
    for (size_t i = 0; i < menu.items().size(); i++) {
        printf("  %2u. %s\n", static_cast<unsigned>(i + 1), menu.items()[i].name);
    }
    printf("  Touch a tile, or BOOT click = next / long press = confirm.\n");
    printf("  Console: number = run (two digits for 10 and up), Enter = run highlighted,\n");
    printf("            h/j/k/l = move, b/B = BOOT click / long press, s = screenshot.\n\n");
}

}  // namespace

void LauncherPostEvent(LauncherEventType type, int value) {
    if (!g_active || g_queue == nullptr) {
        return;
    }
    LauncherEvent event{type, value};
    xQueueSend(g_queue, &event, 0);
}

bool LauncherIsActive() { return g_active; }

void LauncherDebugSnapshot() {
#if CONFIG_LV_USE_SNAPSHOT
    std::string jpeg;
    {
        launcher_ui::LvglLock lock;
        // Rendered here rather than with Display::SnapshotToJpeg(), which swaps the pixel
        // bytes before encoding and so produces false colours.
        lv_draw_buf_t* frame = lv_snapshot_take(lv_screen_active(), LV_COLOR_FORMAT_RGB565);
        if (frame == nullptr) {
            printf("\nSNAPSHOT-FAIL\n\n");
            return;
        }
        // The software JPEG encoder takes little-endian RGB565, which is what LVGL rendered.
        const bool ok = image_to_jpeg_cb(
            frame->data, frame->data_size, static_cast<uint16_t>(frame->header.w),
            static_cast<uint16_t>(frame->header.h), V4L2_PIX_FMT_RGB565, 80,
            [](void* arg, size_t index, const void* data, size_t len) -> size_t {
                if (data != nullptr && len > 0) {
                    static_cast<std::string*>(arg)->append(static_cast<const char*>(data), len);
                }
                return len;
            },
            &jpeg);
        lv_draw_buf_destroy(frame);
        if (!ok) {
            printf("\nSNAPSHOT-FAIL\n\n");
            return;
        }
    }
    static const char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    printf("\nSNAPSHOT-BEGIN %u\n", (unsigned)jpeg.size());
    char line[77];
    int column = 0;
    for (size_t i = 0; i < jpeg.size(); i += 3) {
        const uint32_t a = static_cast<uint8_t>(jpeg[i]);
        const uint32_t b = i + 1 < jpeg.size() ? static_cast<uint8_t>(jpeg[i + 1]) : 0;
        const uint32_t c = i + 2 < jpeg.size() ? static_cast<uint8_t>(jpeg[i + 2]) : 0;
        const uint32_t triple = (a << 16) | (b << 8) | c;
        line[column++] = kAlphabet[(triple >> 18) & 0x3F];
        line[column++] = kAlphabet[(triple >> 12) & 0x3F];
        line[column++] = i + 1 < jpeg.size() ? kAlphabet[(triple >> 6) & 0x3F] : '=';
        line[column++] = i + 2 < jpeg.size() ? kAlphabet[triple & 0x3F] : '=';
        if (column == sizeof(line) - 1) {
            line[column] = '\0';
            puts(line);
            column = 0;
        }
    }
    if (column > 0) {
        line[column] = '\0';
        puts(line);
    }
    // A CRC lets the receiver detect bytes lost on a USB-UART bridge.
    printf("SNAPSHOT-END %u\n\n",
           (unsigned)esp_crc32_le(UINT32_MAX, reinterpret_cast<const uint8_t*>(jpeg.data()),
                                  static_cast<uint32_t>(jpeg.size())));
#else
    printf("\nSNAPSHOT-FAIL\n\n");
#endif
}

bool Launcher::HandleButtonClick() {
    if (!g_active) {
        return false;
    }
    LauncherPostEvent(LauncherEventType::ButtonClick, 0);
    return true;
}

bool Launcher::HandleButtonLongPress() {
    if (!g_active) {
        return false;
    }
    LauncherPostEvent(LauncherEventType::ButtonLongPress, 0);
    return true;
}

void Launcher::Run() {
    auto display = Board::GetInstance().GetDisplay();
    if (display == nullptr || !display->SupportsGuiOperations()) {
        ESP_LOGW(TAG, "The board has no LVGL display, starting Xiaozhi directly");
        return;
    }

    // Run on a dedicated task so that the launcher never eats into the stack that
    // Application::Run() needs later on the main task.
    done_ = xSemaphoreCreateBinary();
    if (done_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create the launcher semaphore, starting Xiaozhi directly");
        return;
    }
    if (xTaskCreatePinnedToCore(
            [](void* arg) {
                auto* launcher = static_cast<Launcher*>(arg);
                launcher->RunTask();
                xSemaphoreGive(launcher->done_);
                vTaskDelete(nullptr);
            },
            "launcher", 12288, this, 5, nullptr, 0) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start the launcher task, starting Xiaozhi directly");
        vSemaphoreDelete(done_);
        done_ = nullptr;
        return;
    }
    xSemaphoreTake(done_, portMAX_DELAY);
    vSemaphoreDelete(done_);
    done_ = nullptr;
}

void Launcher::RunTask() {
    ESP_LOGI(TAG, "Launcher starting (free internal heap %u)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    g_queue = xQueueCreate(32, sizeof(LauncherEvent));
    if (g_queue == nullptr) {
        ESP_LOGE(TAG, "Failed to create the event queue, starting Xiaozhi directly");
        return;
    }

    // Index 0 starts Xiaozhi; the applications follow in registration order.
    std::vector<MenuItem> items;
    items.push_back({"小智 AI", "联网 AI 语音助手，启动后按 RESET 回到这里"});
    std::vector<std::unique_ptr<LauncherApp>> apps;
    for (const auto& factory : LauncherAppRegistry()) {
        std::unique_ptr<LauncherApp> app = factory();
        if (app->IsAvailable()) {
            items.push_back({app->name(), app->description()});
            apps.push_back(std::move(app));
        }
    }

    Menu menu(std::move(items));
    {
        launcher_ui::LvglLock lock;
        menu.Show();
    }
    ConsoleInput::Start(g_queue);
    g_active = true;
    PrintMenu(menu);

    // The battery is sampled by its own task; the menu only needs a regular nudge to
    // pick up the latest value.
    LauncherBattery::GetInstance().Start();
    esp_timer_create_args_t tick_config = {};
    tick_config.callback = [](void* arg) {
        (void)arg;
        LauncherPostEvent(LauncherEventType::StatusTick, 0);
    };
    tick_config.name = "launcher_status";
    esp_timer_handle_t status_timer = nullptr;
    if (esp_timer_create(&tick_config, &status_timer) == ESP_OK) {
        esp_timer_start_periodic(status_timer, kStatusPeriodUs);
    }

    for (;;) {
        const int selection = menu.Run();
        if (selection == kXiaozhiIndex) {
            break;
        }
        {
            launcher_ui::LvglLock lock;
            menu.Hide();
        }
        apps[selection - 1]->Run(g_queue);
        {
            launcher_ui::LvglLock lock;
            menu.Show();
        }
    }

    // The launcher is over: drop every launcher object before Application::SetupUI()
    // builds the Xiaozhi UI on the same screen.
    g_active = false;
    if (status_timer != nullptr) {
        esp_timer_stop(status_timer);
        esp_timer_delete(status_timer);
    }
    {
        launcher_ui::LvglLock lock;
        menu.Destroy();
    }
    printf("\nStarting Xiaozhi...\n\n");
    ESP_LOGI(TAG, "Starting Xiaozhi (free internal heap %u, minimum ever %u)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
}

#endif  // CONFIG_LAUNCHER_ENABLE
