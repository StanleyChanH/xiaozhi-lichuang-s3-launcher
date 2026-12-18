#include <esp_heap_caps.h>
#include <esp_log.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "launcher_app.h"
#include "launcher_ui.h"

#if CONFIG_LAUNCHER_ENABLE

namespace {

enum PaintButton {
    kButtonClear = kLauncherButtonUser,
    kButtonColor,
};

constexpr uint32_t kBrushColors[] = {0xEAF6FF, 0xFF5D73, 0x3DF5A0, 0x2DE0FF,
                                     0xFFC53D, 0xFF6EC7, 0xFF9F43};
constexpr int kBrushColorCount = static_cast<int>(sizeof(kBrushColors) / sizeof(kBrushColors[0]));
constexpr int kBrushRadius = 2;
constexpr int kBarHeight = 34;

// Freehand drawing on the capacitive touchscreen: exercises touch position and drag.
class PaintApp : public LauncherApp {
public:
    const char* name() const override { return "触摸画板"; }
    const char* icon() const override { return LAUNCHER_ICON_BRUSH; }
    uint32_t accent() const override { return launcher_ui::kNeonPink; }
    const char* description() const override {
        return "手指在屏幕上画线，检验电容触摸的定位和划动";
    }

protected:
    void OnStart() override {
        using namespace launcher_ui;
        canvas_height_ = content_height_ - kBarHeight - 4;
        buffer_ = static_cast<uint8_t*>(heap_caps_malloc(
            content_width_ * canvas_height_ * sizeof(uint16_t), MALLOC_CAP_SPIRAM));
        if (buffer_ == nullptr) {
            ESP_LOGE(TAG_, "Failed to allocate the canvas buffer");
            lv_obj_t* error =
                CreateLabel(content_, "内存不足，无法创建画布", &launcher_font_14, kColorDanger);
            lv_obj_center(error);
            return;
        }
        canvas_ = lv_canvas_create(content_);
        lv_canvas_set_buffer(canvas_, buffer_, content_width_, canvas_height_,
                             LV_COLOR_FORMAT_RGB565);
        lv_obj_set_pos(canvas_, 0, 0);
        lv_canvas_fill_bg(canvas_, lv_color_hex(kColorBackground), LV_OPA_COVER);
        lv_obj_add_event_cb(canvas_, OnCanvasEvent, LV_EVENT_PRESSED, this);
        lv_obj_add_event_cb(canvas_, OnCanvasEvent, LV_EVENT_PRESSING, this);
        lv_obj_add_event_cb(canvas_, OnCanvasEvent, LV_EVENT_RELEASED, this);

        lv_obj_t* bar = CreatePanel(content_, 0, canvas_height_ + 4, content_width_, kBarHeight,
                                    kColorBackground, 0);
        CreateButton(bar, "清屏", kButtonClear, 6, 4, 96, kBarHeight - 8, kColorAccent);
        color_button_ =
            CreateButton(bar, "", kButtonColor, 110, 4, 120, kBarHeight - 8, kColorSurfaceActive);
        // The text sits right of a swatch showing the brush colour.
        lv_obj_t* color_label = lv_obj_get_child(color_button_, 0);
        lv_obj_align(color_label, LV_ALIGN_RIGHT_MID, -8, 0);
        swatch_ =
            CreatePanel(color_button_, 10, 5, 22, kBarHeight - 18, kBrushColors[color_index_], 3);
        UpdateColorButton();
        lv_obj_t* hint = CreateLabel(bar, "手指绘画", &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(hint, 240, 0);
        lv_obj_set_size(hint, 76, kBarHeight);
        lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    }

    void OnEvent(const LauncherEvent& event) override {
        const bool clear =
            event.type == LauncherEventType::ButtonClick ||
            (event.type == LauncherEventType::TouchButton && event.value == kButtonClear);
        const bool next_color =
            (event.type == LauncherEventType::TouchButton && event.value == kButtonColor) ||
            (event.type == LauncherEventType::Key && event.value == 'x');
        const bool clear_key = event.type == LauncherEventType::Key && event.value == 'c';
        if (!clear && !clear_key && !next_color) {
            return;
        }
        launcher_ui::LvglLock lock;
        if (clear || clear_key) {
            if (canvas_ != nullptr) {
                lv_canvas_fill_bg(canvas_, lv_color_hex(launcher_ui::kColorBackground),
                                  LV_OPA_COVER);
            }
        } else {
            color_index_ = (color_index_ + 1) % kBrushColorCount;
            UpdateColorButton();
        }
    }

    void OnStop() override {
        // The canvas object dies with the screen; only the pixel buffer needs freeing.
        heap_caps_free(buffer_);
        buffer_ = nullptr;
        canvas_ = nullptr;
    }

private:
    static void OnCanvasEvent(lv_event_t* event) {
        auto* app = static_cast<PaintApp*>(lv_event_get_user_data(event));
        app->HandleCanvasEvent(lv_event_get_code(event));
    }

    // Runs inside the LVGL task, which already holds the LVGL mutex.
    void HandleCanvasEvent(lv_event_code_t code) {
        lv_indev_t* indev = lv_indev_active();
        if (indev == nullptr || canvas_ == nullptr) {
            return;
        }
        lv_point_t point{};
        lv_indev_get_point(indev, &point);
        lv_area_t area{};
        lv_obj_get_coords(canvas_, &area);
        const int x = point.x - area.x1;
        const int y = point.y - area.y1;
        if (code == LV_EVENT_PRESSED) {
            last_x_ = x;
            last_y_ = y;
            has_last_ = true;
        }
        if (has_last_) {
            DrawLine(last_x_, last_y_, x, y, area.x1, area.y1);
        }
        last_x_ = x;
        last_y_ = y;
    }

    void Plot(int x, int y, lv_color_t color) {
        for (int dy = -kBrushRadius; dy <= kBrushRadius; dy++) {
            for (int dx = -kBrushRadius; dx <= kBrushRadius; dx++) {
                if (dx * dx + dy * dy > kBrushRadius * kBrushRadius) {
                    continue;
                }
                const int px = x + dx;
                const int py = y + dy;
                if (px >= 0 && px < content_width_ && py >= 0 && py < canvas_height_) {
                    lv_canvas_set_px(canvas_, px, py, color, LV_OPA_COVER);
                }
            }
        }
    }

    void DrawLine(int x0, int y0, int x1, int y1, int offset_x, int offset_y) {
        const int steps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
        const lv_color_t color = lv_color_hex(kBrushColors[color_index_]);
        if (steps == 0) {
            Plot(x0, y0, color);
        }
        for (int i = 1; i <= steps; i++) {
            Plot(x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps, color);
        }
        // Only the touched rectangle is redrawn, which keeps long strokes smooth.
        lv_area_t dirty;
        dirty.x1 = std::min(x0, x1) - kBrushRadius - 1 + offset_x;
        dirty.y1 = std::min(y0, y1) - kBrushRadius - 1 + offset_y;
        dirty.x2 = std::max(x0, x1) + kBrushRadius + 1 + offset_x;
        dirty.y2 = std::max(y0, y1) + kBrushRadius + 1 + offset_y;
        lv_obj_invalidate_area(canvas_, &dirty);
    }

    void UpdateColorButton() {
        char text[32];
        snprintf(text, sizeof(text), "颜色 %d/%d", color_index_ + 1, kBrushColorCount);
        launcher_ui::SetButtonText(color_button_, text);
        lv_obj_set_style_bg_color(swatch_, lv_color_hex(kBrushColors[color_index_]), 0);
    }

    static constexpr const char* TAG_ = "PaintApp";

    lv_obj_t* canvas_ = nullptr;
    lv_obj_t* color_button_ = nullptr;
    lv_obj_t* swatch_ = nullptr;
    uint8_t* buffer_ = nullptr;
    int canvas_height_ = 0;
    int color_index_ = 0;
    int last_x_ = 0;
    int last_y_ = 0;
    bool has_last_ = false;
};

const LauncherAppRegistration kRegisterPaint(kOrderPaint,
                                             [] { return std::make_unique<PaintApp>(); });

}  // namespace

#endif  // CONFIG_LAUNCHER_ENABLE
