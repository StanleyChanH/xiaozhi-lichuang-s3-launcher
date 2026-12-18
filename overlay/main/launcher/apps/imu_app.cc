#include <esp_timer.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <memory>
#include <vector>

#include "board.h"
#include "launcher_app.h"
#include "launcher_ui.h"
#include "qmi8658.h"

#if CONFIG_LAUNCHER_ENABLE

namespace {

constexpr int64_t kUpdateIntervalUs = 100 * 1000;
constexpr int64_t kShakeHoldUs = 600 * 1000;
constexpr float kDegreesPerRadian = 57.29578f;
// Tilt (in degrees) that moves the ball to the edge of the level.
constexpr float kLevelRangeDegrees = 30.0f;
constexpr float kShakeThresholdG = 2.5f;
constexpr int kLevelSize = 124;
constexpr int kBallSize = 24;
constexpr int kPollDelayMs = 10;
// The sensor answers within a few milliseconds, so this many failures take over a second.
constexpr int kMaxReadFailures = 100;

struct Readout {
    lv_obj_t* label = nullptr;
    char text[48] = {};
};

// Shows the QMI8658 accelerometer, gyroscope and tilt, with a level ball that rolls
// towards the low side and a shake indicator.
class ImuApp : public LauncherApp {
public:
    const char* name() const override { return "IMU 姿态"; }
    const char* icon() const override { return LAUNCHER_ICON_COMPASS; }
    uint32_t accent() const override { return launcher_ui::kNeonBlue; }
    const char* description() const override { return "QMI8658 加速度、角速度、倾角和水平滚球"; }

    bool IsAvailable() override { return Board::GetInstance().GetI2cBusHandle() != nullptr; }

protected:
    void OnStart() override {
        using namespace launcher_ui;
        imu_ = std::make_unique<Qmi8658>(Board::GetInstance().GetI2cBusHandle());
        status_label_ = CreateLabel(content_, "", &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(status_label_, 12, content_height_ - 20);
        lv_obj_set_width(status_label_, content_width_ - 24);
        lv_label_set_long_mode(status_label_, LV_LABEL_LONG_DOT);
        if (!imu_->Start()) {
            imu_.reset();
            lv_label_set_text(status_label_, "未检测到 QMI8658 姿态传感器");
            lv_obj_set_style_text_color(status_label_, lv_color_hex(kColorDanger), 0);
            return;
        }
        lv_label_set_text(status_label_, "校准中，请保持开发板静止...");

        // Two groups of three readouts on the left, the level on the right, one line of
        // tilt and temperature values above the status line.
        int y = AddHeader("加速度 (g)", 0);
        accel_x_ = AddReadout("X", y);
        accel_y_ = AddReadout("Y", y + 22);
        accel_z_ = AddReadout("Z", y + 44);
        y = AddHeader("角速度 (度/秒)", y + 66);
        gyro_x_ = AddReadout("X", y);
        gyro_y_ = AddReadout("Y", y + 22);
        gyro_z_ = AddReadout("Z", y + 44);

        pitch_ = AddValue(12, content_height_ - 44);
        roll_ = AddValue(112, content_height_ - 44);
        temperature_ = AddValue(212, content_height_ - 44);

        const int level_x = content_width_ - kLevelSize - 12;
        const int level_y = 6;
        lv_obj_t* level = CreatePanel(content_, level_x, level_y, kLevelSize, kLevelSize,
                                      kColorSurface, kLevelSize / 2);
        lv_obj_set_style_bg_opa(level, kCardOpacity, 0);
        SetOutline(level, kColorAccent, 0xB3, 2);
        // Cross hairs in a half-lit accent.
        for (lv_obj_t* line : {CreatePanel(level, 20, kLevelSize / 2 - 1, kLevelSize - 40, 2,
                                           kColorAccent, 0),
                               CreatePanel(level, kLevelSize / 2 - 1, 20, 2, kLevelSize - 40,
                                           kColorAccent, 0)}) {
            lv_obj_set_style_bg_opa(line, 0x59, 0);
        }
        ball_ = CreatePanel(level, (kLevelSize - kBallSize) / 2, (kLevelSize - kBallSize) / 2,
                            kBallSize, kBallSize, kColorAccent, kBallSize / 2);
        lv_obj_t* caption = CreateLabel(content_, "水平滚球", &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(caption, level_x, level_y + kLevelSize + 6);
        lv_obj_set_width(caption, kLevelSize);
        lv_obj_set_style_text_align(caption, LV_TEXT_ALIGN_CENTER, 0);
    }

    void OnEvent(const LauncherEvent& event) override {
        if (event.type != LauncherEventType::ButtonClick || imu_ == nullptr) {
            return;
        }
        calibrated_ = false;
        read_failures_ = 0;
        SetStatus("校准中，请保持开发板静止...", launcher_ui::kColorTextDim);
    }

    void OnTick() override {
        vTaskDelay(pdMS_TO_TICKS(kPollDelayMs));
        if (imu_ == nullptr) {
            return;
        }
        if (!calibrated_) {
            // Takes about a quarter of a second; done here so that OnStart() stays quick.
            calibrated_ = imu_->Calibrate();
            SetStatus(calibrated_ ? kIdleText : "校准失败",
                      calibrated_ ? launcher_ui::kColorTextDim : launcher_ui::kColorWarning);
            return;
        }

        float accel[3];
        float gyro[3];
        float temperature = 0.0f;
        if (!imu_->Read(accel, gyro, &temperature)) {
            if (++read_failures_ == kMaxReadFailures) {
                SetStatus("读取传感器失败", launcher_ui::kColorDanger);
            }
            return;
        }
        read_failures_ = 0;
        const float magnitude =
            sqrtf(accel[0] * accel[0] + accel[1] * accel[1] + accel[2] * accel[2]);
        // Sensor axes, measured on this board: X points out of the screen (it reads +1 g
        // when the board lies flat, screen up), Z towards the top of the screen (+1 g when
        // the board stands upright) and Y to the right of the screen. At rest the
        // accelerometer points up, so the ball rolls towards the low side: to the right
        // when the right edge is down (roll > 0) and down when the top edge is up
        // (pitch > 0).
        const float roll =
            -atan2f(accel[1], sqrtf(accel[0] * accel[0] + accel[2] * accel[2])) *
            kDegreesPerRadian;
        const float pitch =
            atan2f(accel[2], sqrtf(accel[0] * accel[0] + accel[1] * accel[1])) * kDegreesPerRadian;
        const int64_t now = esp_timer_get_time();
        if (magnitude > kShakeThresholdG) {
            shake_until_us_ = now + kShakeHoldUs;
        }
        if (now - update_us_ < kUpdateIntervalUs) {
            return;
        }
        update_us_ = now;

        snprintf(accel_x_->text, sizeof(accel_x_->text), "%+.2f", accel[0]);
        snprintf(accel_y_->text, sizeof(accel_y_->text), "%+.2f", accel[1]);
        snprintf(accel_z_->text, sizeof(accel_z_->text), "%+.2f", accel[2]);
        snprintf(gyro_x_->text, sizeof(gyro_x_->text), "%+.1f", gyro[0]);
        snprintf(gyro_y_->text, sizeof(gyro_y_->text), "%+.1f", gyro[1]);
        snprintf(gyro_z_->text, sizeof(gyro_z_->text), "%+.1f", gyro[2]);
        snprintf(pitch_->text, sizeof(pitch_->text), "俯仰 %+.1f 度", pitch);
        snprintf(roll_->text, sizeof(roll_->text), "横滚 %+.1f 度", roll);
        snprintf(temperature_->text, sizeof(temperature_->text), "温度 %.1f C", temperature);
        const bool shaking = now < shake_until_us_;

        launcher_ui::LvglLock lock;
        for (Readout* readout : {accel_x_, accel_y_, accel_z_, gyro_x_, gyro_y_, gyro_z_, pitch_,
                                 roll_, temperature_}) {
            lv_label_set_text(readout->label, readout->text);
        }
        // Gravity pulls the ball towards the low side of the board: roll moves it along
        // the screen's width, pitch along its height.
        const int travel = (kLevelSize - kBallSize) / 2;
        const int ball_x = travel + std::clamp(static_cast<int>(roll / kLevelRangeDegrees * travel),
                                               -travel, travel);
        const int ball_y =
            travel +
            std::clamp(static_cast<int>(pitch / kLevelRangeDegrees * travel), -travel, travel);
        lv_obj_set_pos(ball_, ball_x, ball_y);
        lv_obj_set_style_bg_color(
            ball_, lv_color_hex(shaking ? launcher_ui::kColorDanger : launcher_ui::kColorAccent),
            0);
        if (shaking) {
            shake_text_ = kShakeText;
            lv_label_set_text(status_label_, kShakeText);
        } else if (shake_text_ == kShakeText) {
            shake_text_ = "";
            lv_label_set_text(status_label_, kIdleText);
        }
    }

    void OnStop() override {
        if (imu_ != nullptr) {
            imu_->Stop();
            imu_.reset();
        }
    }

private:
    // The helpers below run with the LVGL mutex held.
    // Group title; returns the y of the first row below it.
    int AddHeader(const char* text, int y) {
        using namespace launcher_ui;
        lv_obj_t* label = CreateLabel(content_, text, &launcher_font_14, kColorAccent);
        lv_obj_set_pos(label, 12, y + 2);
        return y + 22;
    }

    // Axis name and value in one row.
    Readout* AddReadout(const char* caption, int y) {
        using namespace launcher_ui;
        lv_obj_t* name = CreateLabel(content_, caption, &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(name, 12, y + 2);
        lv_obj_set_width(name, 48);
        auto readout = std::make_unique<Readout>();
        readout->label = CreateLabel(content_, "-", &launcher_font_20, kColorText);
        lv_obj_set_pos(readout->label, 62, y - 3);
        Readout* result = readout.get();
        readouts_.push_back(std::move(readout));
        return result;
    }

    // One line of font 14 text that starts as empty.
    Readout* AddValue(int x, int y) {
        using namespace launcher_ui;
        auto readout = std::make_unique<Readout>();
        readout->label = CreateLabel(content_, "", &launcher_font_14, kColorText);
        lv_obj_set_pos(readout->label, x, y);
        Readout* result = readout.get();
        readouts_.push_back(std::move(readout));
        return result;
    }

    void SetStatus(const char* text, uint32_t color) {
        launcher_ui::LvglLock lock;
        shake_text_ = text == kShakeText ? text : "";
        lv_label_set_text(status_label_, text);
        lv_obj_set_style_text_color(status_label_, lv_color_hex(color), 0);
    }

    static constexpr const char* kIdleText = "倾斜或摇晃开发板试试，BOOT 短按重新校准";
    static constexpr const char* kShakeText = "检测到摇晃!";

    std::unique_ptr<Qmi8658> imu_;
    std::vector<std::unique_ptr<Readout>> readouts_;
    Readout* accel_x_ = nullptr;
    Readout* accel_y_ = nullptr;
    Readout* accel_z_ = nullptr;
    Readout* gyro_x_ = nullptr;
    Readout* gyro_y_ = nullptr;
    Readout* gyro_z_ = nullptr;
    Readout* pitch_ = nullptr;
    Readout* roll_ = nullptr;
    Readout* temperature_ = nullptr;
    lv_obj_t* ball_ = nullptr;
    lv_obj_t* status_label_ = nullptr;
    // Empty unless the status label currently shows the shake message.
    const char* shake_text_ = "";
    int64_t update_us_ = 0;
    int64_t shake_until_us_ = 0;
    int read_failures_ = 0;
    bool calibrated_ = false;
};

const LauncherAppRegistration kRegisterImu(kOrderImu, [] { return std::make_unique<ImuApp>(); });

}  // namespace

#endif  // CONFIG_LAUNCHER_ENABLE
