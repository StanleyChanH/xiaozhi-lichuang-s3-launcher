#include <esp_log.h>
#include <esp_timer.h>

#include <cstdint>
#include <cstdio>

#include "board.h"
#include "launcher_app.h"
#include "launcher_ui.h"

#if CONFIG_LAUNCHER_ENABLE

namespace {

enum BacklightButton {
    kButtonPattern = kLauncherButtonUser,
};

// Colour bars, grey ramp and flat white/black to judge the backlight setting.
const char* const kPatternNames[] = {"彩条", "灰阶", "纯白", "纯黑"};
constexpr int kPatternCount = static_cast<int>(sizeof(kPatternNames) / sizeof(kPatternNames[0]));
constexpr uint32_t kColorBars[] = {0xFFFFFF, 0xFFFF00, 0x00FFFF, 0x00FF00,
                                   0xFF00FF, 0xFF0000, 0x0000FF, 0x000000};
constexpr int kColorBarCount = static_cast<int>(sizeof(kColorBars) / sizeof(kColorBars[0]));
constexpr int64_t kApplyIntervalUs = 150 * 1000;

// PWM backlight control plus display test patterns.
class BacklightApp : public LauncherApp {
public:
    const char* name() const override { return "背光显示"; }
    const char* description() const override { return "调节背光亮度，显示彩条、灰阶测试图"; }

    bool IsAvailable() override { return Board::GetInstance().GetBacklight() != nullptr; }

protected:
    void OnStart() override {
        using namespace launcher_ui;
        backlight_ = Board::GetInstance().GetBacklight();

        pattern_area_ =
            CreatePanel(content_, 6, 6, content_width_ - 12, content_height_ - 72, 0x000000, 4);
        lv_obj_add_flag(pattern_area_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(pattern_area_, OnPatternTouched, LV_EVENT_CLICKED, this);
        BuildPattern();

        const int y = content_height_ - 60;
        lv_obj_t* caption = CreateLabel(content_, "亮度", &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(caption, 10, y + 8);

        slider_ = lv_slider_create(content_);
        lv_obj_set_pos(slider_, 58, y + 5);
        lv_obj_set_size(slider_, 170, 12);
        lv_obj_set_style_bg_color(slider_, lv_color_hex(kColorSurfaceActive), LV_PART_MAIN);
        lv_obj_set_style_bg_color(slider_, lv_color_hex(kColorAccent), LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(slider_, lv_color_hex(kColorText), LV_PART_KNOB);
        lv_slider_set_range(slider_, 5, 100);
        lv_slider_set_value(slider_, backlight_->brightness(), LV_ANIM_OFF);
        lv_obj_add_event_cb(slider_, OnSliderChanged, LV_EVENT_VALUE_CHANGED, this);

        value_label_ = CreateLabel(content_, "", &launcher_font_14, kColorText);
        lv_obj_set_pos(value_label_, 236, y + 8);
        UpdateValueLabel();

        CreateButton(content_, "测试图", kButtonPattern, 10, y + 26, 96, 28, kColorSurfaceActive);
        pattern_label_ =
            CreateLabel(content_, kPatternNames[pattern_], &launcher_font_14, kColorAccent);
        lv_obj_set_pos(pattern_label_, 116, y + 33);
    }

    void OnEvent(const LauncherEvent& event) override {
        const bool next_pattern =
            event.type == LauncherEventType::ButtonClick ||
            (event.type == LauncherEventType::TouchButton && event.value == kButtonPattern) ||
            (event.type == LauncherEventType::Key && event.value == ' ');
        if (!next_pattern) {
            return;
        }
        pattern_ = (pattern_ + 1) % kPatternCount;
        launcher_ui::LvglLock lock;
        BuildPattern();
        lv_label_set_text(pattern_label_, kPatternNames[pattern_]);
    }

    void OnTick() override {
        if (!apply_pending_) {
            return;
        }
        const int64_t now = esp_timer_get_time();
        if (now - last_apply_us_ < kApplyIntervalUs) {
            return;
        }
        last_apply_us_ = now;
        apply_pending_ = false;
        backlight_->SetBrightness(static_cast<uint8_t>(pending_brightness_));
        launcher_ui::LvglLock lock;
        UpdateValueLabel();
    }

    void OnStop() override {
        // Brightness changes here are temporary; put back the saved value.
        backlight_->RestoreBrightness();
    }

private:
    static void OnSliderChanged(lv_event_t* event) {
        auto* app = static_cast<BacklightApp*>(lv_event_get_user_data(event));
        app->pending_brightness_ =
            lv_slider_get_value(static_cast<lv_obj_t*>(lv_event_get_target(event)));
        app->apply_pending_ = true;
    }

    static void OnPatternTouched(lv_event_t* event) {
        if (lv_event_get_code(event) != LV_EVENT_CLICKED) {
            return;
        }
        LauncherPostEvent(LauncherEventType::TouchButton, kButtonPattern);
    }

    // LVGL mutex held.
    void BuildPattern() {
        using namespace launcher_ui;
        lv_obj_clean(pattern_area_);
        const int width = content_width_ - 12;
        const int height = content_height_ - 72;
        if (pattern_ == 0) {
            for (int i = 0; i < kColorBarCount; i++) {
                CreatePanel(pattern_area_, i * width / kColorBarCount, 0,
                            width / kColorBarCount + 1, height, kColorBars[i], 0);
            }
        } else if (pattern_ == 1) {
            for (int i = 0; i < 16; i++) {
                const uint32_t level = i * 255 / 15;
                CreatePanel(pattern_area_, i * width / 16, 0, width / 16 + 1, height,
                            (level << 16) | (level << 8) | level, 0);
            }
        } else {
            lv_obj_set_style_bg_color(pattern_area_,
                                      lv_color_hex(pattern_ == 2 ? 0xFFFFFF : 0x000000), 0);
        }
    }

    // LVGL mutex held.
    void UpdateValueLabel() {
        char text[16];
        snprintf(text, sizeof(text), "%u %%", backlight_->brightness());
        lv_label_set_text(value_label_, text);
    }

    Backlight* backlight_ = nullptr;
    lv_obj_t* pattern_area_ = nullptr;
    lv_obj_t* pattern_label_ = nullptr;
    lv_obj_t* slider_ = nullptr;
    lv_obj_t* value_label_ = nullptr;
    int pattern_ = 0;
    int pending_brightness_ = 0;
    int64_t last_apply_us_ = 0;
    bool apply_pending_ = false;
};

const LauncherAppRegistration kRegisterBacklight(kOrderBacklight,
                                                 [] { return std::make_unique<BacklightApp>(); });

}  // namespace

#endif  // CONFIG_LAUNCHER_ENABLE
