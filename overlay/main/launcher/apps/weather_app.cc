#include <esp_log.h>
#include <esp_timer.h>
#include <lvgl.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "assets.h"
#include "cbin_font.h"
#include "launcher_app.h"
#include "launcher_battery.h"
#include "launcher_ui.h"
#include "weather_client.h"

#if CONFIG_LAUNCHER_ENABLE

#define TAG "WeatherApp"

namespace {

enum WeatherButton {
    kButtonRefresh = kLauncherButtonUser,
};

constexpr int kDayCount = 5;
constexpr int kHourCount = 24;
constexpr int kMetricCount = 8;

// The dashboard layout in content coordinates (below the 26 px title bar): current
// conditions at the top, a five-day strip under them, two cards side by side (readings on
// the left, the 24 hour outlook on the right) and a status bar along the bottom.
constexpr int kDaysTop = 54;
constexpr int kDayColumn = 62;
constexpr int kCardsTop = 110;
constexpr int kCardsHeight = 82;
constexpr int kMetricsLeft = 8;
constexpr int kMetricsColumn = 82;
constexpr int kMetricsTop = 113;
constexpr int kMetricsRow = 19;
constexpr int kMetricsIconOffset = 16;
constexpr int kMetricsValueWidth = 62;

// The outlook graph: temperature as a line, precipitation probability as bars behind it.
constexpr int kPlotX = 178;
constexpr int kPlotY = 131;
constexpr int kPlotWidth = 132;
constexpr int kPlotHeight = 39;
constexpr int kBarWidth = 3;
constexpr int kBarMaxHeight = 22;
constexpr int kBarBaseY = 170;

constexpr int kStatusY = 194;
constexpr int kStatusIconY = 196;
constexpr int kRefreshWidth = 104;
// While the screen stays open, the city and the forecast are fetched again this often: the
// public IP (and with it the place) can change when the phone providing the hotspot
// moves or switches networks.
constexpr int64_t kAutoRefreshUs = 10 * 60 * 1000 * 1000;

// The name of the common CJK font in the assets partition (the one Xiaozhi uses for its
// own text); only consulted for characters the launcher fonts do not have, i.e. place
// names.
constexpr const char* kFallbackFontAsset = "font_noto_sans_common_20_4.bin";

const char* const kWeekdayNames[7] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};

// The last good readings stay while the launcher runs, so coming back to the screen shows
// them at once and refreshes behind them.
WeatherData g_last;
bool g_last_valid = false;

class WeatherApp : public LauncherApp {
public:
    const char* name() const override { return "天气看板"; }
    const char* icon() const override { return LAUNCHER_ICON_CLOUD_SUN; }
    uint32_t accent() const override { return launcher_ui::kColorAccent; }
    const char* description() const override { return "实时天气、5 天预报和 24 小时气温降水图"; }

protected:
    void OnStart() override {
        using namespace launcher_ui;
        LoadFallbackFont();
        Build();

        if (g_last_valid) {
            data_ = g_last;
            has_data_ = true;
            RenderData();
        } else {
            SetButtonText(refresh_button_, LAUNCHER_ICON_SYNC " 刷新");
            lv_label_set_text(current_desc_, "正在获取天气...");
            lv_label_set_text(place_label_, "定位中");
            lv_obj_set_style_text_color(place_label_, lv_color_hex(kColorTextDim), 0);
        }
        UpdateStatusBar();
        refresh_requested_ = true;
    }

    void OnEvent(const LauncherEvent& event) override {
        const bool refresh = event.type == LauncherEventType::ButtonClick ||
                             (event.type == LauncherEventType::TouchButton &&
                              event.value == kButtonRefresh) ||
                             (event.type == LauncherEventType::Key &&
                              (event.value == 'r' || event.value == 'R' || event.value == ' '));
        if (refresh) {
            refresh_requested_ = true;
        }
    }

    void OnTick() override {
        WeatherJob& job = WeatherJob::GetInstance();
        // OnTick() runs without the LVGL mutex, unlike the event callbacks; the screen
        // objects it touches take it first.
        if (!refresh_requested_ && !job.Running() && has_data_ &&
            esp_timer_get_time() - auto_refresh_us_ > kAutoRefreshUs) {
            refresh_requested_ = true;
        }
        if (refresh_requested_ && !job.Running()) {
            refresh_requested_ = false;
            auto_refresh_us_ = esp_timer_get_time();
            launcher_ui::LvglLock lock;
            BeginFetch(job);
        }
        std::string stage;
        if (job.TakeStage(stage)) {
            launcher_ui::LvglLock lock;
            lv_label_set_text(current_desc_, stage.c_str());
        }
        WeatherData fresh;
        WeatherResult result;
        if (job.TakeResult(fresh, result)) {
            launcher_ui::LvglLock lock;
            FinishFetch(fresh, result);
            return;
        }
        const int64_t now = esp_timer_get_time();
        if (now - status_us_ > 2 * 1000 * 1000) {
            status_us_ = now;
            launcher_ui::LvglLock lock;
            UpdateStatusBar();
        }
    }

    void OnStop() override {
        // The worker owns the Wi-Fi driver while it runs: stop it and wait, so the menu or
        // Xiaozhi starts only after the driver has been shut down again. OnStop() runs
        // with the LVGL mutex held; the worker never touches LVGL, so waiting here is safe.
        WeatherJob& job = WeatherJob::GetInstance();
        job.Cancel();
        job.WaitIdle();
        WeatherData fresh;
        WeatherResult result;
        job.TakeResult(fresh, result);  // drop a result the screen is not going to show
        if (fallback_font_ != nullptr) {
            cbin_font_delete(fallback_font_);
            fallback_font_ = nullptr;
            place_font_.fallback = nullptr;
        }
    }

private:
    // ---- construction ---------------------------------------------------------------
    void LoadFallbackFont() {
        auto& assets = Assets::GetInstance();
        void* data = nullptr;
        size_t size = 0;
        if (!assets.partition_valid() || !assets.GetAssetData(kFallbackFontAsset, data, size)) {
            ESP_LOGW(TAG, "Common CJK font not found in the assets partition");
            return;
        }
        fallback_font_ = cbin_font_create(static_cast<uint8_t*>(data));
        if (fallback_font_ == nullptr) {
            ESP_LOGW(TAG, "Common CJK font could not be loaded");
            return;
        }
        // A private copy of the 20 px font, so only the place name falls back to the
        // common font for characters the launcher font does not carry.
        place_font_ = launcher_ui::launcher_font_20;
        place_font_.fallback = fallback_font_;
    }

    lv_obj_t* Label(lv_obj_t* parent, int x, int y, int width, lv_text_align_t align,
                    const lv_font_t* font, uint32_t color, const char* text = "") {
        lv_obj_t* label = launcher_ui::CreateLabel(parent, text, font, color);
        lv_obj_set_pos(label, x, y);
        lv_obj_set_width(label, width);
        lv_obj_set_style_text_align(label, align, 0);
        return label;
    }

    void Build() {
        using namespace launcher_ui;
        const lv_font_t* font = &launcher_font_12;

        // Current conditions.
        current_icon_ = CreateLabel(content_, "", &launcher_font_48, kColorText);
        lv_obj_set_pos(current_icon_, 8, 0);
        current_temp_ = CreateLabel(content_, "--°", &launcher_font_32, kColorText);
        lv_obj_set_pos(current_temp_, 62, 0);
        current_desc_ = Label(content_, 64, 40, 248, LV_TEXT_ALIGN_LEFT, font, kColorTextDim,
                              "正在获取天气...");
        lv_label_set_long_mode(current_desc_, LV_LABEL_LONG_DOT);
        lv_obj_set_height(current_desc_, 18);  // one line: a long error must not reach the days
        place_label_ = Label(content_, 122, 0, 190, LV_TEXT_ALIGN_RIGHT, &place_font_, kColorText);
        lv_label_set_long_mode(place_label_, LV_LABEL_LONG_DOT);
        date_label_ = Label(content_, 152, 26, 160, LV_TEXT_ALIGN_RIGHT, font, kColorTextDim);

        // Five-day strip.
        for (int i = 0; i < kDayCount; i++) {
            const int x = 5 + i * kDayColumn;
            day_name_[i] = Label(content_, x, kDaysTop, kDayColumn, LV_TEXT_ALIGN_CENTER, font,
                                 i == 0 ? kColorText : kColorTextDim);
            day_icon_[i] = Label(content_, x, kDaysTop + 15, kDayColumn, LV_TEXT_ALIGN_CENTER,
                                 &launcher_font_20, kColorAccent);
            day_temp_[i] = Label(content_, x, kDaysTop + 39, kDayColumn, LV_TEXT_ALIGN_CENTER,
                                 font, kColorText);
        }

        // Readings card: an icon for each reading (droplet = humidity, wind, gauge =
        // pressure, eye = visibility, sun = UV, leaf = air quality, arrows = sun up/down).
        CreateCard(content_, 4, kCardsTop, 170, kCardsHeight, 8);
        static const char* const kMetricIcons[kMetricCount] = {
            LAUNCHER_ICON_TINT, LAUNCHER_ICON_WIND, LAUNCHER_ICON_GAUGE, LAUNCHER_ICON_EYE,
            LAUNCHER_ICON_SUN, LAUNCHER_ICON_LEAF, LAUNCHER_ICON_ARROW_UP, LAUNCHER_ICON_ARROW_DOWN};
        for (int i = 0; i < kMetricCount; i++) {
            const int column = i % 2;
            const int row = i / 2;
            const int left = kMetricsLeft + column * kMetricsColumn;
            const int y = kMetricsTop + row * kMetricsRow;
            lv_obj_t* icon = CreateLabel(content_, kMetricIcons[i], font, kColorTextDim);
            lv_obj_set_pos(icon, left, y);
            metric_value_[i] = Label(content_, left + kMetricsIconOffset, y, kMetricsValueWidth,
                                     LV_TEXT_ALIGN_LEFT, font, kColorText, "--");
        }

        // Outlook card.
        CreateCard(content_, 174, kCardsTop, 142, kCardsHeight, 8);
        Label(content_, 178, kCardsTop + 3, 50, LV_TEXT_ALIGN_LEFT, font, kColorTextDim,
              "24 小时");
        graph_range_ = Label(content_, 240, kCardsTop + 3, 72, LV_TEXT_ALIGN_RIGHT, font,
                             kColorTextDim);
        for (int i = 0; i < kHourCount; i++) {
            bars_[i] = CreatePanel(content_, 0, 0, kBarWidth, 1, kColorViolet, 1);
            lv_obj_set_style_bg_opa(bars_[i], 0xA0, 0);
            lv_obj_add_flag(bars_[i], LV_OBJ_FLAG_HIDDEN);
        }
        line_ = lv_line_create(content_);
        lv_obj_set_pos(line_, kPlotX, kPlotY);
        lv_obj_set_size(line_, kPlotWidth, kPlotHeight);
        lv_obj_remove_flag(line_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(line_, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(line_, 0, 0);
        lv_obj_set_style_pad_all(line_, 0, 0);
        lv_obj_set_style_line_width(line_, 2, 0);
        lv_obj_set_style_line_color(line_, lv_color_hex(kColorAccent), 0);
        lv_obj_set_style_line_rounded(line_, true, 0);
        lv_obj_add_flag(line_, LV_OBJ_FLAG_HIDDEN);

        for (int i = 0; i < 3; i++) {
            axis_label_[i] = Label(content_, kPlotX + i * (kPlotWidth / 3), kPlotY + 43,
                                   kPlotWidth / 3, i == 0   ? LV_TEXT_ALIGN_LEFT
                                                   : i == 2 ? LV_TEXT_ALIGN_RIGHT
                                                            : LV_TEXT_ALIGN_CENTER,
                                   font, kColorTextDim);
        }

        // Status bar: the refresh button, signal, battery and the data source.
        refresh_button_ = CreateButton(content_, LAUNCHER_ICON_SYNC " 刷新", kButtonRefresh, 4,
                                       kStatusY, kRefreshWidth, 20, kColorSurface);
        wifi_icon_ = CreateLabel(content_, LAUNCHER_ICON_WIFI, font, kColorAccent);
        lv_obj_set_pos(wifi_icon_, 110, kStatusIconY);
        wifi_text_ = Label(content_, 128, kStatusIconY, 46, LV_TEXT_ALIGN_LEFT, font, kColorText,
                           "--");
        battery_icon_ = CreateLabel(content_, LAUNCHER_ICON_BATTERY, font, kColorText);
        lv_obj_set_pos(battery_icon_, 176, kStatusIconY);
        battery_text_ = Label(content_, 194, kStatusIconY, 40, LV_TEXT_ALIGN_LEFT, font,
                              kColorText);
        Label(content_, 236, kStatusIconY, 76, LV_TEXT_ALIGN_RIGHT, font, kColorTextDim,
              "Open-Meteo");
    }

    // ---- fetching -------------------------------------------------------------------
    std::string ErrorText(const WeatherResult& result) const {
        switch (result.error) {
            case WeatherError::kWifiNotConfigured:
                return "未配置 Wi-Fi，请先进入小智配网";
            case WeatherError::kCancelled:
                return "已取消";
            case WeatherError::kWifiConnectFailed:
                return "连不上 Wi-Fi，请检查热点后刷新";
            case WeatherError::kNetwork:
                return "天气服务暂不可用：" + result.detail;
            case WeatherError::kParse:
                return "天气数据解析失败";
            default:
                return "";
        }
    }

    // LVGL mutex held.
    void BeginFetch(WeatherJob& job) {
        launcher_ui::SetButtonText(refresh_button_, LAUNCHER_ICON_SYNC " 更新中");
        lv_obj_set_style_text_color(current_desc_, lv_color_hex(launcher_ui::kColorTextDim), 0);
        lv_label_set_text(current_desc_, has_data_ ? "正在更新天气..." : "正在获取天气...");
        fetching_ = true;
        if (!job.Start()) {
            fetching_ = false;
            launcher_ui::SetButtonText(refresh_button_, LAUNCHER_ICON_SYNC " 刷新");
        }
    }

    // LVGL mutex held.
    void FinishFetch(WeatherData& fresh, const WeatherResult& result) {
        fetching_ = false;
        if (result.error == WeatherError::kNone) {
            data_ = std::move(fresh);
            has_data_ = true;
            g_last = data_;
            g_last_valid = true;
            RenderData();
            ESP_LOGI(TAG, "Weather updated: %s %.3f, %.3f, %d day(s), %d hour(s)",
                     data_.place.c_str(), data_.latitude, data_.longitude, data_.day_count,
                     data_.hour_count);
        } else {
            ESP_LOGW(TAG, "Weather update failed: %s (%s)", ErrorText(result).c_str(),
                     result.detail.c_str());
            char text[80];
            snprintf(text, sizeof(text), "更新失败：%s", ErrorText(result).c_str());
            lv_label_set_text(current_desc_, text);
            lv_obj_set_style_text_color(current_desc_, lv_color_hex(launcher_ui::kColorWarning),
                                        0);
            if (!has_data_) {
                ShowNoData();
            }
            launcher_ui::SetButtonText(refresh_button_, LAUNCHER_ICON_SYNC " 刷新");
        }
        UpdateStatusBar();
    }

    // ---- rendering ------------------------------------------------------------------
    void ShowNoData() {
        using namespace launcher_ui;
        lv_label_set_text(current_icon_, LAUNCHER_ICON_CLOUD);
        lv_obj_set_style_text_color(current_icon_, lv_color_hex(kColorTextDim), 0);
        lv_label_set_text(current_temp_, "--°");
        lv_label_set_text(place_label_, "未获取");
        lv_obj_set_style_text_color(place_label_, lv_color_hex(kColorTextDim), 0);
        lv_label_set_text(date_label_, "");
    }

    void SetMetric(int index, const char* text, uint32_t color) {
        lv_label_set_text(metric_value_[index], text);
        lv_obj_set_style_text_color(metric_value_[index], lv_color_hex(color), 0);
    }

    // LVGL mutex held.
    void RenderData() {
        using namespace launcher_ui;
        const WeatherData& d = data_;
        char text[64];

        // Current conditions.
        lv_label_set_text(current_icon_, WeatherIcon(d.now.weather_code, d.now.is_day == 0));
        lv_obj_set_style_text_color(
            current_icon_, lv_color_hex(WeatherIconColor(d.now.weather_code, d.now.is_day == 0)), 0);
        snprintf(text, sizeof(text), "%d°", static_cast<int>(std::lround(d.now.temperature)));
        lv_label_set_text(current_temp_, text);
        snprintf(text, sizeof(text), "%s · 体感 %d°", WeatherDescription(d.now.weather_code),
                 static_cast<int>(std::lround(d.now.apparent)));
        lv_label_set_text(current_desc_, text);
        lv_obj_set_style_text_color(current_desc_, lv_color_hex(kColorTextDim), 0);
        lv_label_set_text(place_label_, d.place.c_str());
        lv_obj_set_style_text_color(place_label_, lv_color_hex(kColorText), 0);
        if (d.now.observed_at > 0) {
            const LocalTime t = WeatherToLocal(d.now.observed_at, d.utc_offset);
            snprintf(text, sizeof(text), "%d月%d日 %s", t.month, t.day, kWeekdayNames[t.weekday]);
            lv_label_set_text(date_label_, text);
        } else {
            lv_label_set_text(date_label_, "");
        }

        // Five-day strip.
        for (int i = 0; i < kDayCount; i++) {
            if (i >= d.day_count) {
                lv_label_set_text(day_name_[i], "");
                lv_label_set_text(day_icon_[i], "");
                lv_label_set_text(day_temp_[i], "");
                continue;
            }
            const WeatherDay& day = d.days[i];
            const int code = i == 0 ? d.now.weather_code : day.weather_code;
            const bool night = i == 0 && d.now.is_day == 0;
            if (i == 0) {
                lv_label_set_text(day_name_[i], "今天");
            } else if (i == 1) {
                lv_label_set_text(day_name_[i], "明天");
            } else {
                lv_label_set_text(day_name_[i],
                                  kWeekdayNames[WeatherToLocal(day.time, d.utc_offset).weekday]);
            }
            lv_label_set_text(day_icon_[i], WeatherIcon(code, night));
            lv_obj_set_style_text_color(day_icon_[i], lv_color_hex(WeatherIconColor(code, night)),
                                        0);
            snprintf(text, sizeof(text), "%d°/%d°", static_cast<int>(std::lround(day.high)),
                     static_cast<int>(std::lround(day.low)));
            lv_label_set_text(day_temp_[i], text);
        }

        // Readings.
        snprintf(text, sizeof(text), "%d%%", d.now.humidity);
        SetMetric(0, text, kColorText);
        snprintf(text, sizeof(text), "%.0fkm/h", d.now.wind_speed);
        SetMetric(1, text, kColorText);
        snprintf(text, sizeof(text), "%.0fhPa", d.now.pressure);
        SetMetric(2, text, kColorText);
        snprintf(text, sizeof(text), "%.0fkm", d.now.visibility);
        SetMetric(3, text, kColorText);
        const float uv = d.day_count > 0 ? d.days[0].uv_index : 0.0f;
        snprintf(text, sizeof(text), "%d %s", static_cast<int>(std::lround(uv)), WeatherUvLabel(uv));
        SetMetric(4, text, WeatherUvColor(uv));
        if (d.aqi >= 0) {
            snprintf(text, sizeof(text), "%d %s", d.aqi, WeatherAqiLabel(d.aqi));
            SetMetric(5, text, WeatherAqiColor(d.aqi));
        } else {
            SetMetric(5, "--", kColorTextDim);
        }
        if (d.day_count > 0) {
            const LocalTime sunrise = WeatherToLocal(d.days[0].sunrise, d.utc_offset);
            snprintf(text, sizeof(text), "%02d:%02d", sunrise.hour, sunrise.minute);
            SetMetric(6, text, kColorText);
            const LocalTime sunset = WeatherToLocal(d.days[0].sunset, d.utc_offset);
            snprintf(text, sizeof(text), "%02d:%02d", sunset.hour, sunset.minute);
            SetMetric(7, text, kColorText);
        } else {
            SetMetric(6, "--", kColorTextDim);
            SetMetric(7, "--", kColorTextDim);
        }

        RenderGraph();
    }

    // LVGL mutex held.
    void RenderGraph() {
        using namespace launcher_ui;
        const WeatherData& d = data_;
        const int count = std::clamp(d.hour_count, 0, kHourCount);
        if (count < 2) {
            lv_obj_add_flag(line_, LV_OBJ_FLAG_HIDDEN);
            for (lv_obj_t* bar : bars_) {
                lv_obj_add_flag(bar, LV_OBJ_FLAG_HIDDEN);
            }
            lv_label_set_text(graph_range_, "");
            return;
        }
        float low = d.hours[0].temperature;
        float high = low;
        for (int i = 1; i < count; i++) {
            low = std::min(low, d.hours[i].temperature);
            high = std::max(high, d.hours[i].temperature);
        }
        const float span = high - low;
        const int points_x = kPlotWidth - 2;
        const int points_y = kPlotHeight - 1;
        for (int i = 0; i < count; i++) {
            points_[i].x = i * points_x / (count - 1);
            points_[i].y = span < 1.0f
                               ? points_y / 2
                               : static_cast<int>((high - d.hours[i].temperature) * points_y / span);
        }
        lv_line_set_points_mutable(line_, points_, count);
        lv_obj_remove_flag(line_, LV_OBJ_FLAG_HIDDEN);

        for (int i = 0; i < kHourCount; i++) {
            if (i >= count) {
                lv_obj_add_flag(bars_[i], LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            const int probability = std::clamp(d.hours[i].precipitation_probability, 0, 100);
            int height = probability * kBarMaxHeight / 100;
            if (probability > 0 && height < 2) {
                height = 2;  // a sliver still shows that rain is possible
            }
            if (height == 0) {
                lv_obj_add_flag(bars_[i], LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            const int x = kPlotX + i * (kPlotWidth - kBarWidth) / (kHourCount - 1);
            lv_obj_set_pos(bars_[i], x, kBarBaseY - height);
            lv_obj_set_height(bars_[i], height);
            lv_obj_remove_flag(bars_[i], LV_OBJ_FLAG_HIDDEN);
        }

        char text[32];
        snprintf(text, sizeof(text), "%d°/%d°", static_cast<int>(std::lround(high)),
                 static_cast<int>(std::lround(low)));
        lv_label_set_text(graph_range_, text);
        lv_label_set_text(axis_label_[0], "现在");
        for (int i = 1; i < 3; i++) {
            const int index = i == 2 ? count - 1 : count / 2;
            snprintf(text, sizeof(text), "%d时",
                     WeatherToLocal(d.hours[index].time, d.utc_offset).hour);
            lv_label_set_text(axis_label_[i], text);
        }
    }

    // LVGL mutex held.
    void UpdateStatusBar() {
        using namespace launcher_ui;
        if (has_data_) {
            const LocalTime local = WeatherToLocal(data_.fetched_at, data_.utc_offset);
            char text[40];
            snprintf(text, sizeof(text), LAUNCHER_ICON_SYNC " %02d:%02d 更新", local.hour,
                     local.minute);
            if (!fetching_) {
                SetButtonText(refresh_button_, text);
            }
            snprintf(text, sizeof(text), "%ddBm", data_.rssi);
            lv_label_set_text(wifi_text_, text);
        } else {
            lv_label_set_text(wifi_text_, "--");
        }
        LauncherBatteryStatus battery;
        if (LauncherBattery::GetInstance().Read(battery)) {
            const int level = std::clamp(battery.percent, 0, 100);
            uint32_t color = kColorText;
            if (battery.charging) {
                color = kColorSuccess;
            } else if (level <= 10) {
                color = kColorDanger;
            } else if (level <= 20) {
                color = kColorWarning;
            }
            char text[8];
            snprintf(text, sizeof(text), "%d%%", level);
            lv_label_set_text(battery_text_, text);
            lv_obj_set_style_text_color(battery_text_, lv_color_hex(color), 0);
            lv_obj_set_style_text_color(battery_icon_, lv_color_hex(color), 0);
            lv_obj_remove_flag(battery_icon_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(battery_text_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(battery_icon_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(battery_text_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    // ---- state ------------------------------------------------------------------------
    WeatherData data_;
    bool has_data_ = false;
    bool refresh_requested_ = false;
    bool fetching_ = false;
    int64_t status_us_ = 0;
    int64_t auto_refresh_us_ = 0;

    lv_font_t* fallback_font_ = nullptr;
    lv_font_t place_font_ = {};
    lv_obj_t* current_icon_ = nullptr;
    lv_obj_t* current_temp_ = nullptr;
    lv_obj_t* current_desc_ = nullptr;
    lv_obj_t* place_label_ = nullptr;
    lv_obj_t* date_label_ = nullptr;
    lv_obj_t* day_name_[kDayCount] = {};
    lv_obj_t* day_icon_[kDayCount] = {};
    lv_obj_t* day_temp_[kDayCount] = {};
    lv_obj_t* metric_value_[kMetricCount] = {};
    lv_obj_t* graph_range_ = nullptr;
    lv_obj_t* bars_[kHourCount] = {};
    lv_obj_t* line_ = nullptr;
    lv_point_precise_t points_[kHourCount] = {};
    lv_obj_t* axis_label_[3] = {};
    lv_obj_t* refresh_button_ = nullptr;
    lv_obj_t* wifi_icon_ = nullptr;
    lv_obj_t* wifi_text_ = nullptr;
    lv_obj_t* battery_icon_ = nullptr;
    lv_obj_t* battery_text_ = nullptr;
};

const LauncherAppRegistration kRegisterWeather(kOrderWeather,
                                               [] { return std::make_unique<WeatherApp>(); });

}  // namespace

#endif  // CONFIG_LAUNCHER_ENABLE
