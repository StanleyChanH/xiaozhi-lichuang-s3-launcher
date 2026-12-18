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
// Landscape 320x240. Under the header: a tall card for Xiaozhi on the left, two columns of
// application tiles as tall as it on the right, and the footer underneath.
constexpr int kHeaderHeight = 28;
constexpr int kContentTop = kHeaderHeight + 3;
constexpr int kFooterHeight = 24;
constexpr int kMargin = 6;
constexpr int kCardWidth = 92;
constexpr int kTileColumns = 2;
constexpr int kTileWidth = 103;
constexpr int kTileHeight = 33;
constexpr int kTileGap = 4;
constexpr int kRows = 5;
// The first rows of tiles sit next to the icon and name of the Xiaozhi card; the rows after
// them, next to its readout.
constexpr int kCardRows = 2;
constexpr int kCardHeight = kRows * kTileHeight + (kRows - 1) * kTileGap;
constexpr int kGridLeft = kMargin + kCardWidth + kTileGap;

// A number typed on the console is complete once no further digit arrives in this time.
constexpr int kTypedNumberWaitMs = 700;
// How often the menu asks for a fresh battery sample.
constexpr int64_t kStatusPeriodUs = 5 * 1000 * 1000;

// The Xiaozhi card: light falling from its top, and the scan line that sweeps it.
constexpr launcher_ui::Gradient kSheen{true, launcher_ui::kColorAccent, launcher_ui::kColorViolet,
                                       0x4D, 0x2E};
constexpr launcher_ui::Gradient kScan{true, launcher_ui::kColorAccent, launcher_ui::kColorAccent,
                                      0x00, 0x73};

std::atomic<bool> g_active{false};
QueueHandle_t g_queue = nullptr;

struct MenuItem {
    const char* name;
    const char* description;
    const char* icon;
    uint32_t color;
};

// Battery indicator in the header: an outline whose fill shows the level, then the
// percentage, with a bolt while charging. Hidden while the board has no fuel gauge.
class BatteryIndicator {
public:
    // All methods are called with the LVGL mutex held.
    explicit BatteryIndicator(lv_obj_t* parent) {
        using namespace launcher_ui;
        root_ = CreatePanel(parent, 0, 0, kWidth, kHeight, kColorBackground, 0);
        lv_obj_set_style_bg_opa(root_, LV_OPA_TRANSP, 0);
        // The body shows as the frame; the fill sits one pixel inside it.
        body_ = CreatePanel(root_, 0, (kHeight - kBodyHeight) / 2, kBodyWidth, kBodyHeight,
                            kColorSurfaceActive, 2);
        fill_ = CreatePanel(body_, 1, 1, 0, kBodyHeight - 2, kColorText, 1);
        CreatePanel(root_, kBodyWidth, kHeight / 2 - 2, 2, 4, kColorAccent, 0);
        text_ = CreateLabel(root_, "", &launcher_font_14, kColorText);
        lv_obj_set_pos(text_, kBodyWidth + 5, kHeight / 2 - kTextHeight / 2);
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
        // A nearly empty battery keeps a visible sliver.
        lv_obj_set_width(fill_, level == 0 ? 0 : std::max((kBodyWidth - 2) * level / 100, 2));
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
        char text[16];
        if (status.charging) {
            snprintf(text, sizeof(text), LAUNCHER_ICON_BOLT "%d%%", level);
        } else {
            snprintf(text, sizeof(text), "%d%%", level);
        }
        lv_label_set_text(text_, text);
    }

private:
    static constexpr int kBodyWidth = 20;
    static constexpr int kBodyHeight = 10;
    static constexpr int kTextHeight = 20;  // line height of launcher_font_14
    static constexpr int kHeight = 14;
    static constexpr int kWidth = kBodyWidth + 5 + 52;

    lv_obj_t* root_ = nullptr;
    lv_obj_t* body_ = nullptr;
    lv_obj_t* fill_ = nullptr;
    lv_obj_t* text_ = nullptr;
};

struct Slot {
    int row;
    int column;
};

// Tile coordinates of a menu entry. The Xiaozhi card is column 0.
Slot SlotOf(int index) {
    if (index == kXiaozhiIndex) {
        return {0, 0};
    }
    return {(index - 1) / kTileColumns, 1 + (index - 1) % kTileColumns};
}

// Direction of a navigation key as a step in the grid. Vim-style hjkl work everywhere; the
// arrow keys arrive as ESC [ A/B/C/D.
Slot NavigationStep(int key) {
    switch (key) {
        case 'k':
        case 'A':  // arrow up
            return {-1, 0};
        case 'j':
        case 'B':  // arrow down
            return {1, 0};
        case 'h':
        case 'D':  // arrow left
            return {0, -1};
        case 'l':
        case 'C':  // arrow right
            return {0, 1};
        default:
            return {0, 0};
    }
}

void TileEventHandler(lv_event_t* event) {
    if (lv_event_get_code(event) != LV_EVENT_CLICKED) {
        return;
    }
    const auto index = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(event)));
    LauncherPostEvent(LauncherEventType::TouchButton, kLauncherButtonUser + index);
}

// The Xiaozhi card, the tiles of the applications and a footer describing the highlighted
// entry. Touching one of them runs it; the BOOT button moves the highlight (click) and
// confirms (long press).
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
        StartScan();
    }
    void Hide() {
        if (root_ != nullptr) {
            lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
            StopScan();
        }
    }

    void Destroy() {
        if (root_ != nullptr) {
            StopScan();
            lv_obj_delete(root_);
            root_ = nullptr;
            hero_ = nullptr;
            scan_ = nullptr;
            footer_ = nullptr;
            tiles_.clear();
            frame_.clear();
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
                UpdateStatus();
                continue;
            }
            const int number = typed;
            typed = -1;
            switch (event.type) {
                case LauncherEventType::ButtonClick:
                    // The button walks through every entry in order.
                    StepHighlight((highlight_ + 1) % count());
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
    static constexpr int kStatusRows = 3;

    int count() const { return static_cast<int>(items_.size()); }

    // Entry reached from `index` by one step in the grid, wrapping around its edges; -1 when
    // nothing is there. Below the Xiaozhi card there is nothing to select: sideways moves
    // headed there go to the other tile of the row, up and down moves to the column beside the
    // card.
    int Neighbour(int index, Slot step) const {
        const Slot slot = SlotOf(index);
        int row = slot.row;
        int column = slot.column;
        if (step.row != 0) {
            // Down from the Xiaozhi card means below it.
            row = index == kXiaozhiIndex && step.row > 0
                      ? kCardRows
                      : (row + step.row + kRows) % kRows;
        } else if (step.column != 0) {
            column = (column + step.column + kTileColumns + 1) % (kTileColumns + 1);
        } else {
            return index;
        }
        if (column == 0 && row >= kCardRows) {
            column = step.row != 0 ? 1 : kTileColumns + 1 - slot.column;
        }
        for (int candidate = 0; candidate < count(); candidate++) {
            const Slot place = SlotOf(candidate);
            if (place.column == column &&
                (place.row == row || (candidate == kXiaozhiIndex && row < kCardRows))) {
                return candidate;
            }
        }
        return -1;
    }

    // LVGL mutex held. The gauge needs a moment after boot before it answers, hence the
    // periodic refresh rather than a single check.
    void UpdateStatus() {
        using namespace launcher_ui;
        LauncherBatteryStatus status;
        const bool has_gauge = LauncherBattery::GetInstance().Read(status);
        char text[24];
        if (has_gauge) {
            const int level = std::clamp(status.percent, 0, 100);
            battery_->Set(status);
            battery_->Show();
            if (status.charging) {
                snprintf(text, sizeof(text), "%d%% " LAUNCHER_ICON_BOLT, level);
            } else {
                snprintf(text, sizeof(text), "%d%%", level);
            }
            SetStatus(0, text, status.charging ? kColorSuccess : kColorText);
            snprintf(text, sizeof(text), "%d.%02d V", status.millivolts / 1000,
                     status.millivolts % 1000 / 10);
            SetStatus(1, text, kColorText);
        } else {
            battery_->Hide();
            SetStatus(0, "—", kColorTextDim);
            SetStatus(1, "—", kColorTextDim);
        }
        snprintf(text, sizeof(text), "%u KB",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
        SetStatus(2, text, kColorText);
    }

    void SetStatus(int row, const char* text, uint32_t color) {
        lv_label_set_text(values_[row], text);
        lv_obj_set_style_text_color(values_[row], lv_color_hex(color), 0);
    }

    // Builds the menu once; it is hidden and shown again around each application.
    void Build() {
        using namespace launcher_ui;
        const int width = lv_display_get_horizontal_resolution(lv_display_get_default());
        const int height = lv_display_get_vertical_resolution(lv_display_get_default());

        root_ = CreatePanel(lv_screen_active(), 0, 0, width, height, kColorBackground, 0);
        CreateBackground(root_);

        // Header: title, battery, version, and the neon rule.
        lv_obj_t* header = CreatePanel(root_, 0, 0, width, kHeaderHeight, kColorBackground, 0);
        lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
        CreatePanel(header, 8, (kHeaderHeight - 14) / 2, 3, 14, kColorAccent, 1);
        lv_obj_t* title = CreateLabel(header, "实战派启动器", &launcher_font_20, kColorText);
        lv_obj_align(title, LV_ALIGN_LEFT_MID, 16, -1);
        char version[40];
        snprintf(version, sizeof(version), "v%s", esp_app_get_description()->version);
        lv_obj_t* version_label = CreateLabel(header, version, &launcher_font_14, kColorTextDim);
        lv_obj_align(version_label, LV_ALIGN_RIGHT_MID, -8, 0);
        battery_ = std::make_unique<BatteryIndicator>(header);
        lv_obj_align_to(battery_->root(), version_label, LV_ALIGN_OUT_LEFT_MID, -12, 0);
        CreateGradientLine(root_, 0, kHeaderHeight - 1, width, 1, kHeaderRule);

        BuildHero();
        // The readout lives on the Xiaozhi card, so it can only be filled in after it.
        UpdateStatus();
        for (int index = kXiaozhiIndex + 1; index < count(); index++) {
            BuildTile(index);
        }

        // Footer: what the highlighted entry does.
        lv_obj_t* footer =
            CreatePanel(root_, 0, height - kFooterHeight, width, kFooterHeight, kColorSurface, 0);
        lv_obj_set_style_bg_opa(footer, kCardOpacity, 0);
        CreatePanel(footer, 8, (kFooterHeight - 12) / 2, 3, 12, kColorAccent, 1);
        footer_ = CreateLabel(footer, "", &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(footer_, 17, 2);
        lv_obj_set_size(footer_, width - 25, kFooterHeight - 2);
        lv_label_set_long_mode(footer_, LV_LABEL_LONG_CLIP);
    }

    // Xiaozhi: the largest card, with corner marks around its icon and name and the state of
    // the board read out below them.
    void BuildHero() {
        using namespace launcher_ui;
        const MenuItem& item = items_[kXiaozhiIndex];
        hero_ = CreateCard(root_, kMargin, kContentTop, kCardWidth, kCardHeight, 12);
        lv_obj_set_style_bg_grad(hero_, GetGradient(kSheen), 0);
        lv_obj_set_style_bg_opa(hero_, LV_OPA_COVER, 0);  // the gradient's stops carry the opacity

        const int inset = 4, length = 12, thick = 2;
        const int right = kCardWidth - inset - thick;
        const int bottom = kCardHeight - inset - thick;
        auto mark = [&](int x, int y, int w, int h) {
            frame_.push_back(CreatePanel(hero_, x, y, w, h, item.color, 0));
        };
        mark(inset, inset, length, thick);
        mark(inset, inset, thick, length);
        mark(right + thick - length, inset, length, thick);
        mark(right, inset, thick, length);
        mark(inset, bottom + thick - length, thick, length);
        mark(inset, bottom, length, thick);
        mark(right, bottom + thick - length, thick, length);
        mark(right + thick - length, bottom, length, thick);

        lv_obj_t* icon = CreateLabel(hero_, item.icon, &launcher_font_48, item.color);
        lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 4);
        lv_obj_t* title = CreateLabel(hero_, item.name, &launcher_font_20, kColorText);
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 50);
        lv_obj_t* subtitle = CreateLabel(hero_, "语音助手", &launcher_font_14, kColorTextDim);
        lv_obj_align(subtitle, LV_ALIGN_TOP_MID, 0, 78);
        CreateGradientLine(hero_, 8, 101, kCardWidth - 16, 1, kSectionRule);

        const char* labels[kStatusRows] = {"电量", "电压", "内存"};
        for (int row = 0; row < kStatusRows; row++) {
            const int y = 107 + row * 19;
            lv_obj_t* label = CreateLabel(hero_, labels[row], &launcher_font_14, kColorTextDim);
            lv_obj_set_pos(label, 9, y);
            values_[row] = CreateLabel(hero_, "", &launcher_font_14, kColorText);
            lv_obj_set_pos(values_[row], 36, y);
            lv_obj_set_width(values_[row], kCardWidth - 6 - 36);
            lv_label_set_long_mode(values_[row], LV_LABEL_LONG_CLIP);
            lv_obj_set_style_text_align(values_[row], LV_TEXT_ALIGN_RIGHT, 0);
        }
        scan_ = CreateGradientLine(hero_, 8, 6, kCardWidth - 16, 16, kScan);
    }

    // One application: its icon in its own neon colour, then its name.
    void BuildTile(int index) {
        using namespace launcher_ui;
        const MenuItem& item = items_[index];
        const Slot slot = SlotOf(index);
        lv_obj_t* tile = CreateButton(root_, "", kLauncherButtonUser + index,
                                      kGridLeft + (slot.column - 1) * (kTileWidth + kTileGap),
                                      kContentTop + slot.row * (kTileHeight + kTileGap), kTileWidth,
                                      kTileHeight, kColorSurface);
        lv_obj_set_style_bg_opa(tile, 0x99, 0);
        SetOutline(tile, item.color, 0x40, 1);
        // CJK glyphs sit a little below the line's centre, icon glyphs a little above it.
        lv_obj_t* icon = CreateLabel(tile, item.icon, &launcher_font_20, item.color);
        lv_obj_align(icon, LV_ALIGN_LEFT_MID, 7, 1);
        lv_obj_t* name = CreateLabel(tile, item.name, &launcher_font_14, kColorText);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 34, -1);
        tiles_.push_back(tile);
    }

    // LVGL mutex held.
    void SetHighlight(int index) {
        using namespace launcher_ui;
        highlight_ = index;
        const MenuItem& item = items_[index];
        for (size_t i = 0; i < tiles_.size(); i++) {
            const bool on = static_cast<int>(i) + 1 == index;
            SetOutline(tiles_[i], on ? items_[i + 1].color : kColorAccent,
                       on ? LV_OPA_COVER : 0x40, on ? 2 : 1);
            lv_obj_set_style_bg_opa(tiles_[i], on ? 0xE6 : 0x99, 0);
        }
        // The Xiaozhi card is the tile of the first entry.
        const bool on = index == kXiaozhiIndex;
        SetOutline(hero_, item.color, on ? LV_OPA_COVER : kOutlineOpacity, on ? 2 : 1);
        for (lv_obj_t* part : frame_) {
            lv_obj_set_style_bg_opa(part, on ? LV_OPA_COVER : 0x59, 0);
        }
        lv_label_set_text(footer_, item.description);
    }

    void MoveHighlight(Slot step) {
        const int index = Neighbour(highlight_, step);
        if (index >= 0 && index != highlight_) {
            StepHighlight(index);
        }
    }

    void StepHighlight(int index) {
        launcher_ui::LvglLock lock;
        SetHighlight(index);
    }

    // A faint line sweeps the Xiaozhi card every few seconds: a strip of a hundred or so
    // pixels per frame, so the display stays responsive.
    static void ScanStep(void* object, int32_t value) {
        lv_obj_set_y(static_cast<lv_obj_t*>(object), value);
    }

    void StartScan() {
        if (scan_ == nullptr) {
            return;
        }
        lv_anim_t animation;
        lv_anim_init(&animation);
        lv_anim_set_var(&animation, scan_);
        lv_anim_set_exec_cb(&animation, ScanStep);
        lv_anim_set_values(&animation, 2, kCardHeight - 20);
        lv_anim_set_duration(&animation, 3400);
        lv_anim_set_repeat_count(&animation, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_repeat_delay(&animation, 600);
        lv_anim_start(&animation);
    }

    void StopScan() {
        if (scan_ != nullptr) {
            lv_anim_delete(scan_, ScanStep);
        }
    }

    std::vector<MenuItem> items_;
    std::vector<lv_obj_t*> tiles_;
    std::vector<lv_obj_t*> frame_;  // corner marks of the Xiaozhi card
    std::unique_ptr<BatteryIndicator> battery_;
    lv_obj_t* root_ = nullptr;
    lv_obj_t* hero_ = nullptr;
    lv_obj_t* scan_ = nullptr;
    lv_obj_t* footer_ = nullptr;
    lv_obj_t* values_[kStatusRows] = {};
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
    items.push_back({"小智 AI", "联网 AI 语音助手，启动后按 RESET 回到这里",
                     LAUNCHER_ICON_HEADSET, launcher_ui::kColorAccent});
    std::vector<std::unique_ptr<LauncherApp>> apps;
    for (const auto& factory : LauncherAppRegistry()) {
        std::unique_ptr<LauncherApp> app = factory();
        if (app->IsAvailable()) {
            items.push_back({app->name(), app->description(), app->icon(), app->accent()});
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
