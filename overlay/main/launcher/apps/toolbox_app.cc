#include <esp_log.h>
#include <esp_timer.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "audio_codec.h"
#include "board.h"
#include "launcher_app.h"
#include "launcher_ui.h"

#if CONFIG_LAUNCHER_ENABLE

namespace {

constexpr int kTabY = 3;
constexpr int kTabHeight = 24;
constexpr int kTabWidth = 100;
constexpr int kTabGap = 3;
constexpr int kPanelTop = 32;

enum Tool {
    kToolCalculator = 0,
    kToolStopwatch,
    kToolTimer,
    kToolCount,
};

struct CalcKey {
    const char* label;
    char code;
    int column;
    int row;
    int columns;
    int rows;
    uint32_t color;
};

// The keypad of the calculator: 4 columns of 75 x 25 px keys. '=' fills two rows on the
// right and '0' is twice as wide. Codes: digits and ".", the operators, 'C' clear, '<'
// backspace and '=' evaluate.
constexpr CalcKey kCalcKeys[] = {
    {"C", 'C', 0, 0, 1, 1, launcher_ui::kColorDanger},
    {"←", '<', 1, 0, 1, 1, launcher_ui::kColorSurfaceActive},
    {"÷", '/', 2, 0, 1, 1, launcher_ui::kColorSurfaceActive},
    {"×", '*', 3, 0, 1, 1, launcher_ui::kColorSurfaceActive},
    {"7", '7', 0, 1, 1, 1, launcher_ui::kColorSurface},
    {"8", '8', 1, 1, 1, 1, launcher_ui::kColorSurface},
    {"9", '9', 2, 1, 1, 1, launcher_ui::kColorSurface},
    {"−", '-', 3, 1, 1, 1, launcher_ui::kColorSurfaceActive},
    {"4", '4', 0, 2, 1, 1, launcher_ui::kColorSurface},
    {"5", '5', 1, 2, 1, 1, launcher_ui::kColorSurface},
    {"6", '6', 2, 2, 1, 1, launcher_ui::kColorSurface},
    {"+", '+', 3, 2, 1, 1, launcher_ui::kColorSurfaceActive},
    {"1", '1', 0, 3, 1, 1, launcher_ui::kColorSurface},
    {"2", '2', 1, 3, 1, 1, launcher_ui::kColorSurface},
    {"3", '3', 2, 3, 1, 1, launcher_ui::kColorSurface},
    {"=", '=', 3, 3, 1, 2, launcher_ui::kColorAccent},
    {"0", '0', 0, 4, 2, 1, launcher_ui::kColorSurface},
    {".", '.', 2, 4, 1, 1, launcher_ui::kColorSurface},
};
constexpr int kCalcKeyCount = static_cast<int>(sizeof(kCalcKeys) / sizeof(kCalcKeys[0]));
constexpr int kCalcKeyLeft = 7;
constexpr int kCalcKeyTop = 48;
constexpr int kCalcKeyWidth = 75;
constexpr int kCalcKeyHeight = 25;
constexpr int kCalcKeyGap = 2;
constexpr size_t kCalcMaxLength = 15;

constexpr int kVisibleLaps = 3;

const char* const kTimerPresetLabels[] = {"1 分", "3 分", "5 分", "10 分"};
constexpr int kTimerPresetSeconds[] = {60, 180, 300, 600};
constexpr int kTimerPresetCount = static_cast<int>(sizeof(kTimerPresetSeconds) /
                                                    sizeof(kTimerPresetSeconds[0]));
constexpr int kTimerProgressWidth = 300;
constexpr int kTimerDefaultPreset = 2;  // 5 minutes

// The countdown alarm: three 2 kHz beeps through the speaker.
constexpr int kRingFrequencyHz = 2000;
constexpr int kRingOnMs = 200;
constexpr int kRingOffMs = 150;
constexpr int kRingCycleMs = kRingOnMs + kRingOffMs;
constexpr int kRingBeeps = 3;
constexpr int kRingTotalMs = kRingBeeps * kRingCycleMs;
constexpr int kRingRampMs = 8;
constexpr float kRingVolume = 0.35f;

constexpr launcher_ui::Gradient kTimerProgress{false, launcher_ui::kColorAccent,
                                               launcher_ui::kColorViolet, 0xFF, 0xFF};

enum ToolboxButton {
    kButtonTabCalculator = kLauncherButtonUser,
    kButtonTabStopwatch,
    kButtonTabTimer,
    kButtonCalcKeyBase,
    kButtonStopwatchStart = kButtonCalcKeyBase + kCalcKeyCount,
    kButtonStopwatchLap,
    kButtonStopwatchReset,
    kButtonTimerStart,
    kButtonTimerReset,
    kButtonTimerPresetBase,
};
// Layout: the three tabs, then one button per calculator key, then the stopwatch and the
// timer controls, then the timer presets.
static_assert(kButtonTabStopwatch == kButtonTabCalculator + 1 &&
                  kButtonTabTimer == kButtonTabCalculator + 2 &&
                  kButtonCalcKeyBase == kButtonTabTimer + 1 &&
                  kButtonStopwatchStart == kButtonCalcKeyBase + kCalcKeyCount &&
                  kButtonTimerPresetBase == kButtonTimerReset + 1,
              "ToolboxButton layout does not match the id ranges used for dispatch");

// Evaluates "+ - * /" with the usual precedence over non-negative numbers, unary signs
// allowed where a number is expected.
class ExpressionParser {
public:
    explicit ExpressionParser(const std::string& text) : text_(text) {}

    bool Parse(double& value) {
        value = ParseSum();
        return ok_ && pos_ == text_.size();
    }

private:
    double ParseSum() {
        double value = ParseProduct();
        while (ok_ && pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) {
            const char op = text_[pos_++];
            const double rhs = ParseProduct();
            value = op == '+' ? value + rhs : value - rhs;
        }
        return value;
    }

    double ParseProduct() {
        double value = ParseFactor();
        while (ok_ && pos_ < text_.size() && (text_[pos_] == '*' || text_[pos_] == '/')) {
            const char op = text_[pos_++];
            const double rhs = ParseFactor();
            if (op == '/') {
                if (rhs == 0.0) {
                    ok_ = false;
                    return 0.0;
                }
                value /= rhs;
            } else {
                value *= rhs;
            }
        }
        return value;
    }

    double ParseFactor() {
        bool negative = false;
        while (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) {
            if (text_[pos_] == '-') {
                negative = !negative;
            }
            pos_++;
        }
        const size_t start = pos_;
        bool digits = false;
        bool dot = false;
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c >= '0' && c <= '9') {
                digits = true;
                pos_++;
            } else if (c == '.' && !dot) {
                dot = true;
                pos_++;
            } else {
                break;
            }
        }
        if (!digits) {
            ok_ = false;
            return 0.0;
        }
        const double value = strtod(text_.substr(start, pos_ - start).c_str(), nullptr);
        return negative ? -value : value;
    }

    const std::string& text_;
    size_t pos_ = 0;
    bool ok_ = true;
};

std::string FormatResult(double value) {
    if (!std::isfinite(value)) {
        return "错误";
    }
    char text[24];
    if (fabs(value) < 1e12 && value == floor(value)) {
        snprintf(text, sizeof(text), "%.0f", value);
    } else {
        snprintf(text, sizeof(text), "%.7g", value);
    }
    return text;
}

// mm:ss.cc, minutes capped at 99.
std::string FormatStopwatch(uint32_t ms) {
    char text[16];
    const unsigned minutes = std::min<unsigned>(ms / 60000, 99);
    const unsigned seconds = ms / 1000 % 60;
    const unsigned centis = ms / 10 % 100;
    snprintf(text, sizeof(text), "%02u:%02u.%02u", minutes, seconds, centis);
    return text;
}

// mm:ss rounded up, so a fresh 5 minute countdown reads 05:00 rather than 04:59.
std::string FormatCountdown(int ms) {
    char text[16];
    const int seconds = std::max(0, (ms + 999) / 1000);
    snprintf(text, sizeof(text), "%02d:%02d", std::min(seconds / 60, 99), seconds % 60);
    return text;
}

// Three everyday utilities sharing the touchscreen: a calculator, a stopwatch and a
// countdown timer that beeps through the speaker. Each has its own tab; the stopwatch
// and the countdown keep running while another tab is shown.
class ToolboxApp : public LauncherApp {
public:
    const char* name() const override { return "工具箱"; }
    const char* icon() const override { return LAUNCHER_ICON_TOOLBOX; }
    uint32_t accent() const override { return launcher_ui::kNeonPink; }
    const char* description() const override { return "计算器、秒表、倒计时，三个日常小工具"; }

protected:
    void OnStart() override {
        using namespace launcher_ui;
        codec_ = Board::GetInstance().GetAudioCodec();
        BuildTabs();
        for (int tool = 0; tool < kToolCount; tool++) {
            panels_[tool] = CreatePanel(content_, 0, kPanelTop, content_width_,
                                        content_height_ - kPanelTop, kColorBackground, 0);
            lv_obj_set_style_bg_opa(panels_[tool], LV_OPA_TRANSP, 0);
        }
        BuildCalculator(panels_[kToolCalculator]);
        BuildStopwatch(panels_[kToolStopwatch]);
        BuildTimer(panels_[kToolTimer]);
        ShowTool(kToolCalculator);
        UpdateDynamicUi(esp_timer_get_time());
    }

    void OnEvent(const LauncherEvent& event) override {
        if (event.type == LauncherEventType::ButtonClick) {
            // Short press of BOOT cycles through the tools.
            launcher_ui::LvglLock lock;
            ShowTool((tool_ + 1) % kToolCount);
        } else if (event.type == LauncherEventType::TouchButton) {
            HandleTouch(event.value);
        } else if (event.type == LauncherEventType::Key) {
            HandleKey(event.value);
        }
    }

    void OnTick() override {
        const int64_t now = esp_timer_get_time();
        if (sw_running_) {
            sw_elapsed_ms_ = sw_base_ms_ + static_cast<uint32_t>((now - sw_start_us_) / 1000);
        }
        if (timer_running_) {
            const int elapsed = static_cast<int>((now - timer_start_us_) / 1000);
            timer_remaining_ms_ = timer_base_ms_ - elapsed;
            if (timer_remaining_ms_ <= 0) {
                timer_remaining_ms_ = 0;
                timer_running_ = false;
                timer_finished_ = true;
                StartRing();
            }
        }
        if (ringing_) {
            PumpRing();
        }
        launcher_ui::LvglLock lock;
        UpdateDynamicUi(now);
    }

    void OnStop() override { StopRing(); }

private:
    // ---- construction -----------------------------------------------------------------
    void BuildTabs() {
        using namespace launcher_ui;
        const char* const labels[kToolCount] = {LAUNCHER_ICON_CALCULATOR " 计算器",
                                                LAUNCHER_ICON_STOPWATCH " 秒表",
                                                LAUNCHER_ICON_HOURGLASS " 倒计时"};
        for (int tool = 0; tool < kToolCount; tool++) {
            tab_buttons_[tool] =
                CreateButton(content_, labels[tool], static_cast<int>(kButtonTabCalculator) + tool,
                             kCalcKeyLeft + tool * (kTabWidth + kTabGap), kTabY, kTabWidth,
                             kTabHeight, kColorSurface);
        }
    }

    void BuildCalculator(lv_obj_t* panel) {
        using namespace launcher_ui;
        lv_obj_t* display = CreateCard(panel, 6, 4, 308, 40, 10);
        calc_display_ = CreateLabel(display, "0", &launcher_font_20, kColorText);
        lv_label_set_long_mode(calc_display_, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(calc_display_, 288);
        lv_obj_set_style_text_align(calc_display_, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_align(calc_display_, LV_ALIGN_RIGHT_MID, -10, 0);

        for (int i = 0; i < kCalcKeyCount; i++) {
            const CalcKey& key = kCalcKeys[i];
            const int x = kCalcKeyLeft + key.column * (kCalcKeyWidth + kCalcKeyGap);
            const int y = kCalcKeyTop + key.row * (kCalcKeyHeight + kCalcKeyGap);
            const int width = key.columns * kCalcKeyWidth + (key.columns - 1) * kCalcKeyGap;
            const int height = key.rows * kCalcKeyHeight + (key.rows - 1) * kCalcKeyGap;
            CreateButton(panel, key.label, kButtonCalcKeyBase + i, x, y, width, height, key.color);
        }
    }

    void BuildStopwatch(lv_obj_t* panel) {
        using namespace launcher_ui;
        lv_obj_t* display = CreateCard(panel, 6, 4, 308, 60, 10);
        sw_time_label_ = CreateLabel(display, "00:00.00", &launcher_font_32, kColorText);
        lv_obj_center(sw_time_label_);

        sw_start_button_ =
            CreateButton(panel, "开始", kButtonStopwatchStart, 6, 70, 99, 30, kColorAccent);
        CreateButton(panel, "计次", kButtonStopwatchLap, 110, 70, 99, 30, kColorSurfaceActive);
        CreateButton(panel, "清零", kButtonStopwatchReset, 214, 70, 100, 30, kColorSurfaceActive);

        lv_obj_t* laps = CreateCard(panel, 6, 106, 308, 72, 10);
        for (int i = 0; i < kVisibleLaps; i++) {
            sw_lap_labels_[i] = CreateLabel(laps, "", &launcher_font_14, kColorTextDim);
            lv_obj_set_pos(sw_lap_labels_[i], 10, 4 + i * 21);
        }
        RefreshLaps();
    }

    void BuildTimer(lv_obj_t* panel) {
        using namespace launcher_ui;
        lv_obj_t* display = CreateCard(panel, 6, 4, 308, 62, 10);
        timer_time_label_ = CreateLabel(display, "05:00", &launcher_font_32, kColorText);
        lv_obj_align(timer_time_label_, LV_ALIGN_CENTER, 0, -2);
        timer_state_label_ = CreateLabel(display, "待机", &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(timer_state_label_, 10, 8);
        lv_obj_t* track = CreatePanel(display, 4, 54, kTimerProgressWidth, 4, kColorSurfaceActive, 2);
        timer_fill_ =
            CreateGradientLine(track, 0, 0, kTimerProgressWidth, 4, kTimerProgress);

        for (int i = 0; i < kTimerPresetCount; i++) {
            timer_preset_buttons_[i] =
                CreateButton(panel, kTimerPresetLabels[i], kButtonTimerPresetBase + i,
                             kCalcKeyLeft + i * 77, 70, 75, 26,
                             i == timer_preset_index_ ? kColorAccent : kColorSurfaceActive);
        }
        timer_start_button_ =
            CreateButton(panel, "开始", kButtonTimerStart, 6, 100, 152, 30, kColorAccent);
        CreateButton(panel, "重置", kButtonTimerReset, 162, 100, 152, 30, kColorSurfaceActive);

        lv_obj_t* hint =
            CreateLabel(panel, "空格 开始/暂停，r 重置；到点喇叭鸣响", &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(hint, 8, 140);
        lv_obj_set_width(hint, 304);
        lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    }

    // ---- event dispatch ---------------------------------------------------------------
    void HandleTouch(int id) {
        launcher_ui::LvglLock lock;
        const int tab_base = static_cast<int>(kButtonTabCalculator);
        if (id >= tab_base && id < tab_base + kToolCount) {
            ShowTool(id - tab_base);
        } else if (id >= kButtonCalcKeyBase && id < kButtonCalcKeyBase + kCalcKeyCount) {
            HandleCalcCode(kCalcKeys[id - kButtonCalcKeyBase].code);
        } else if (id == kButtonStopwatchStart) {
            ToggleStopwatch();
        } else if (id == kButtonStopwatchLap) {
            RecordLap();
        } else if (id == kButtonStopwatchReset) {
            ResetStopwatch();
        } else if (id == kButtonTimerStart) {
            ToggleTimer();
        } else if (id == kButtonTimerReset) {
            ResetTimer();
        } else if (id >= kButtonTimerPresetBase && id < kButtonTimerPresetBase + kTimerPresetCount) {
            SelectPreset(id - kButtonTimerPresetBase);
        }
    }

    void HandleKey(int key) {
        const char character = static_cast<char>(key);
        if (character == 't' || character == 'T') {
            launcher_ui::LvglLock lock;
            ShowTool((tool_ + 1) % kToolCount);
            return;
        }
        launcher_ui::LvglLock lock;
        switch (tool_) {
            case kToolCalculator:
                if ((character >= '0' && character <= '9') || character == '.' ||
                    character == '+' || character == '-' || character == '*' || character == '/' ||
                    character == '=' || character == '\r' || character == '\n' ||
                    character == 'c' || character == 'C' || character == '<' ||
                    character == 'd' || character == 'D') {
                    const char code = character == 'c' ? 'C'
                                      : character == '\r' || character == '\n' ? '='
                                      : (character == 'd' || character == 'D') ? '<'
                                                                              : character;
                    HandleCalcCode(code);
                }
                break;
            case kToolStopwatch:
                if (character == ' ') {
                    ToggleStopwatch();
                } else if (character == 'l' || character == 'L') {
                    RecordLap();
                } else if (character == 'r' || character == 'R') {
                    ResetStopwatch();
                }
                break;
            case kToolTimer:
                if (character == ' ') {
                    ToggleTimer();
                } else if (character == 'r' || character == 'R') {
                    ResetTimer();
                } else if (character >= '1' &&
                           character < static_cast<char>('1' + kTimerPresetCount)) {
                    SelectPreset(character - '1');
                }
                break;
            default:
                break;
        }
    }

    // ---- tool switching -----------------------------------------------------------------
    void ShowTool(int tool) {
        using namespace launcher_ui;
        tool_ = tool;
        for (int i = 0; i < kToolCount; i++) {
            if (i == tool) {
                lv_obj_remove_flag(panels_[i], LV_OBJ_FLAG_HIDDEN);
                SetButtonColor(tab_buttons_[i], kColorAccent);
            } else {
                lv_obj_add_flag(panels_[i], LV_OBJ_FLAG_HIDDEN);
                SetButtonColor(tab_buttons_[i], kColorSurface);
            }
        }
    }

    // ---- calculator ---------------------------------------------------------------------
    void HandleCalcCode(char code) {
        const bool was_result = calc_result_shown_;
        calc_result_shown_ = false;
        if (code == 'C') {
            calc_expr_.clear();
        } else if (code == '<') {
            if (was_result) {
                calc_expr_.clear();
            } else if (!calc_expr_.empty()) {
                calc_expr_.pop_back();
            }
        } else if (code == '=') {
            if (!calc_expr_.empty()) {
                double value = 0.0;
                ExpressionParser parser(calc_expr_);
                const bool ok = parser.Parse(value);
                calc_expr_ = ok ? FormatResult(value) : "错误";
            }
            calc_result_shown_ = true;
        } else if ((code >= '0' && code <= '9') || code == '.') {
            if (was_result) {
                calc_expr_.clear();
            }
            if (code == '.') {
                const size_t operator_pos = calc_expr_.find_last_of("+-*/");
                const std::string current =
                    operator_pos == std::string::npos ? calc_expr_ : calc_expr_.substr(operator_pos + 1);
                if (current.find('.') == std::string::npos && calc_expr_.size() < kCalcMaxLength) {
                    if (current.empty()) {
                        calc_expr_.push_back('0');
                    }
                    calc_expr_.push_back('.');
                }
            } else if (calc_expr_.size() < kCalcMaxLength) {
                if (calc_expr_ == "0") {
                    calc_expr_.clear();
                }
                calc_expr_.push_back(code);
            }
        } else {  // an operator
            if (calc_expr_.empty() || (was_result && calc_expr_ == "错误")) {
                calc_expr_.clear();
                if (code == '-') {
                    calc_expr_.push_back('-');  // unary minus
                }
            } else {
                const char last = calc_expr_.back();
                if (last == '+' || last == '-' || last == '*' || last == '/') {
                    if (!(calc_expr_.size() == 1 && last == '-')) {
                        calc_expr_.back() = code;
                    }
                } else if (calc_expr_.size() < kCalcMaxLength) {
                    calc_expr_.push_back(code);
                }
            }
        }
        UpdateCalculatorDisplay();
    }

    void UpdateCalculatorDisplay() {
        if (calc_expr_.empty()) {
            lv_label_set_text(calc_display_, "0");
            return;
        }
        // The keys say × and ÷; the expression itself keeps the ASCII operators.
        std::string shown;
        for (char c : calc_expr_) {
            if (c == '*') {
                shown += "×";
            } else if (c == '/') {
                shown += "÷";
            } else if (c == '-') {
                shown += "−";
            } else {
                shown.push_back(c);
            }
        }
        lv_label_set_text(calc_display_, shown.c_str());
    }

    // ---- stopwatch ----------------------------------------------------------------------
    void ToggleStopwatch() {
        const int64_t now = esp_timer_get_time();
        if (sw_running_) {
            sw_elapsed_ms_ = sw_base_ms_ + static_cast<uint32_t>((now - sw_start_us_) / 1000);
            sw_running_ = false;
        } else {
            sw_start_us_ = now;
            sw_base_ms_ = sw_elapsed_ms_;
            sw_running_ = true;
        }
        UpdateDynamicUi(now);
    }

    void RecordLap() {
        uint32_t ms = sw_elapsed_ms_;
        if (sw_running_) {
            ms = sw_base_ms_ + static_cast<uint32_t>((esp_timer_get_time() - sw_start_us_) / 1000);
        }
        if (ms == 0) {
            return;
        }
        for (int i = kVisibleLaps - 1; i > 0; i--) {
            sw_lap_ms_[i] = sw_lap_ms_[i - 1];
        }
        sw_lap_ms_[0] = ms;
        sw_lap_count_++;
        RefreshLaps();
    }

    void ResetStopwatch() {
        sw_running_ = false;
        sw_elapsed_ms_ = 0;
        sw_base_ms_ = 0;
        sw_lap_count_ = 0;
        for (uint32_t& lap : sw_lap_ms_) {
            lap = 0;
        }
        RefreshLaps();
        UpdateDynamicUi(esp_timer_get_time());
    }

    void RefreshLaps() {
        using namespace launcher_ui;
        if (sw_lap_count_ == 0) {
            lv_label_set_text(sw_lap_labels_[0], "暂无计次");
            lv_obj_set_style_text_color(sw_lap_labels_[0], lv_color_hex(kColorTextDim), 0);
            for (int i = 1; i < kVisibleLaps; i++) {
                lv_label_set_text(sw_lap_labels_[i], "");
            }
            return;
        }
        for (int i = 0; i < kVisibleLaps; i++) {
            if (i >= sw_lap_count_) {
                lv_label_set_text(sw_lap_labels_[i], "");
                continue;
            }
            char text[40];
            snprintf(text, sizeof(text), "第 %d 次   %s", sw_lap_count_ - i,
                     FormatStopwatch(sw_lap_ms_[i]).c_str());
            lv_label_set_text(sw_lap_labels_[i], text);
            lv_obj_set_style_text_color(sw_lap_labels_[i],
                                        lv_color_hex(i == 0 ? kColorText : kColorTextDim), 0);
        }
    }

    // ---- countdown timer ------------------------------------------------------------------
    void ToggleTimer() {
        if (timer_running_) {
            const int64_t now = esp_timer_get_time();
            timer_remaining_ms_ =
                std::max(0, timer_base_ms_ - static_cast<int>((now - timer_start_us_) / 1000));
            timer_running_ = false;
        } else {
            if (timer_finished_) {
                StopRing();
                timer_finished_ = false;
                timer_total_ms_ = kTimerPresetSeconds[timer_preset_index_] * 1000;
                timer_remaining_ms_ = timer_total_ms_;
            }
            timer_base_ms_ = timer_remaining_ms_;
            timer_start_us_ = esp_timer_get_time();
            timer_running_ = timer_remaining_ms_ > 0;
        }
        UpdateDynamicUi(esp_timer_get_time());
    }

    void ResetTimer() {
        StopRing();
        timer_running_ = false;
        timer_finished_ = false;
        timer_total_ms_ = kTimerPresetSeconds[timer_preset_index_] * 1000;
        timer_remaining_ms_ = timer_total_ms_;
        UpdateDynamicUi(esp_timer_get_time());
    }

    void SelectPreset(int index) {
        StopRing();
        timer_preset_index_ = std::clamp(index, 0, kTimerPresetCount - 1);
        for (int i = 0; i < kTimerPresetCount; i++) {
            launcher_ui::SetButtonColor(timer_preset_buttons_[i],
                                        i == timer_preset_index_ ? launcher_ui::kColorAccent
                                                                 : launcher_ui::kColorSurfaceActive);
        }
        timer_running_ = false;
        timer_finished_ = false;
        timer_total_ms_ = kTimerPresetSeconds[timer_preset_index_] * 1000;
        timer_remaining_ms_ = timer_total_ms_;
        UpdateDynamicUi(esp_timer_get_time());
    }

    // ---- alarm -----------------------------------------------------------------------------
    void StartRing() {
        if (codec_ == nullptr) {
            return;
        }
        if (!codec_started_) {
            codec_->Start();
            codec_started_ = true;
        }
        ring_position_ = 0;
        ring_total_samples_ = codec_->output_sample_rate() * kRingTotalMs / 1000;
        ring_phase_ = 0.0f;
        ringing_ = ring_total_samples_ > 0;
        if (ringing_) {
            codec_->EnableOutput(true);
        }
    }

    void StopRing() {
        if (ringing_) {
            ringing_ = false;
            if (codec_ != nullptr) {
                codec_->EnableOutput(false);
            }
        }
    }

    // Writes 30 ms of the beep pattern per tick, a little more than the tick period, so
    // the output stays ahead of the speaker instead of running dry between ticks.
    void PumpRing() {
        if (codec_ == nullptr) {
            ringing_ = false;
            return;
        }
        const int rate = codec_->output_sample_rate();
        const int samples = std::max(1, rate * 30 / 1000);
        std::vector<int16_t> chunk(samples, 0);
        for (int i = 0; i < samples && ring_position_ < ring_total_samples_; i++, ring_position_++) {
            const int ms = ring_position_ * 1000 / rate;
            const int cycle = ms % kRingCycleMs;
            float amplitude = 0.0f;
            if (cycle < kRingOnMs) {
                // Short ramps at both ends of a beep avoid clicks.
                const int edge = std::min(cycle, kRingOnMs - cycle);
                amplitude = std::min(1.0f, edge / static_cast<float>(kRingRampMs));
            }
            chunk[i] = static_cast<int16_t>(sinf(ring_phase_) * amplitude * kRingVolume * 32767.0f);
            ring_phase_ += 2.0f * static_cast<float>(M_PI) * kRingFrequencyHz / rate;
            if (ring_phase_ > 2.0f * static_cast<float>(M_PI)) {
                ring_phase_ -= 2.0f * static_cast<float>(M_PI);
            }
        }
        codec_->OutputData(chunk);
        if (ring_position_ >= ring_total_samples_) {
            codec_->EnableOutput(false);
            ringing_ = false;
        }
    }

    // ---- periodic refresh ----------------------------------------------------------------
    // LVGL mutex held.
    void UpdateDynamicUi(int64_t now) {
        using namespace launcher_ui;
        // Stopwatch
        const std::string sw_text = FormatStopwatch(sw_elapsed_ms_);
        if (sw_text != sw_shown_time_ || sw_running_ != sw_shown_running_) {
            lv_label_set_text(sw_time_label_, sw_text.c_str());
            SetButtonText(sw_start_button_, sw_running_ ? "暂停" : "开始");
            SetButtonColor(sw_start_button_, sw_running_ ? kColorWarning : kColorAccent);
            sw_shown_time_ = sw_text;
            sw_shown_running_ = sw_running_;
        }
        // Countdown
        const std::string timer_text = FormatCountdown(timer_remaining_ms_);
        const bool flash = timer_finished_ && ((now / 250000) % 2 == 0);
        const char* state_text = "待机";
        uint32_t state_color = kColorTextDim;
        if (timer_finished_) {
            state_text = "时间到!";
            state_color = flash ? kColorDanger : kColorWarning;
        } else if (timer_running_) {
            state_text = "运行中";
            state_color = kColorSuccess;
        } else if (timer_remaining_ms_ < timer_total_ms_) {
            state_text = "已暂停";
            state_color = kColorWarning;
        }
        const uint32_t time_color =
            timer_finished_ ? (flash ? kColorDanger : kColorWarning) : kColorText;
        const int fill = std::clamp(kTimerProgressWidth * timer_remaining_ms_ / timer_total_ms_, 0,
                                    kTimerProgressWidth);
        if (timer_text != timer_shown_time_ || state_text != timer_shown_state_ ||
            state_color != timer_shown_state_color_ || time_color != timer_shown_time_color_ ||
            fill != timer_shown_fill_ || timer_running_ != timer_shown_running_) {
            lv_label_set_text(timer_time_label_, timer_text.c_str());
            lv_obj_set_style_text_color(timer_time_label_, lv_color_hex(time_color), 0);
            lv_label_set_text(timer_state_label_, state_text);
            lv_obj_set_style_text_color(timer_state_label_, lv_color_hex(state_color), 0);
            lv_obj_set_width(timer_fill_, fill);
            SetButtonText(timer_start_button_, timer_running_ ? "暂停" : "开始");
            SetButtonColor(timer_start_button_, timer_running_ ? kColorWarning : kColorAccent);
            timer_shown_time_ = timer_text;
            timer_shown_state_ = state_text;
            timer_shown_state_color_ = state_color;
            timer_shown_time_color_ = time_color;
            timer_shown_fill_ = fill;
            timer_shown_running_ = timer_running_;
        }
    }

    AudioCodec* codec_ = nullptr;
    bool codec_started_ = false;
    int tool_ = kToolCalculator;
    lv_obj_t* panels_[kToolCount] = {};
    lv_obj_t* tab_buttons_[kToolCount] = {};

    // Calculator
    lv_obj_t* calc_display_ = nullptr;
    std::string calc_expr_;
    bool calc_result_shown_ = false;

    // Stopwatch
    lv_obj_t* sw_time_label_ = nullptr;
    lv_obj_t* sw_start_button_ = nullptr;
    lv_obj_t* sw_lap_labels_[kVisibleLaps] = {};
    bool sw_running_ = false;
    int64_t sw_start_us_ = 0;
    uint32_t sw_base_ms_ = 0;
    uint32_t sw_elapsed_ms_ = 0;
    uint32_t sw_lap_ms_[kVisibleLaps] = {};
    int sw_lap_count_ = 0;
    std::string sw_shown_time_;
    bool sw_shown_running_ = false;

    // Countdown
    lv_obj_t* timer_time_label_ = nullptr;
    lv_obj_t* timer_state_label_ = nullptr;
    lv_obj_t* timer_start_button_ = nullptr;
    lv_obj_t* timer_fill_ = nullptr;
    lv_obj_t* timer_preset_buttons_[kTimerPresetCount] = {};
    int timer_preset_index_ = kTimerDefaultPreset;
    bool timer_running_ = false;
    bool timer_finished_ = false;
    int64_t timer_start_us_ = 0;
    int timer_base_ms_ = 0;
    int timer_total_ms_ = kTimerPresetSeconds[kTimerDefaultPreset] * 1000;
    int timer_remaining_ms_ = kTimerPresetSeconds[kTimerDefaultPreset] * 1000;
    std::string timer_shown_time_;
    std::string timer_shown_state_;
    uint32_t timer_shown_state_color_ = 0;
    uint32_t timer_shown_time_color_ = 0;
    int timer_shown_fill_ = -1;
    bool timer_shown_running_ = false;

    // Alarm
    bool ringing_ = false;
    int ring_position_ = 0;
    int ring_total_samples_ = 0;
    float ring_phase_ = 0.0f;
};

const LauncherAppRegistration kRegisterToolbox(kOrderToolbox,
                                               [] { return std::make_unique<ToolboxApp>(); });

}  // namespace

#endif  // CONFIG_LAUNCHER_ENABLE
