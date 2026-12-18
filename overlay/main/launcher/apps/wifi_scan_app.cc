#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <esp_wifi.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

#include "board.h"
#include "launcher_app.h"
#include "launcher_ui.h"

#if CONFIG_LAUNCHER_ENABLE

namespace {

enum WifiScanButton {
    kButtonScan = kLauncherButtonUser,
};

enum ScanState {
    kScanIdle,
    kScanPending,
};

constexpr int kMaxNetworks = 20;
constexpr int kRowHeight = 24;
constexpr int kListTop = 26;
constexpr int kBottomAreaHeight = 40;
// Lets the status line reach the screen before the blocking scan starts.
constexpr int kRefreshDelayMs = 80;

// Short dwell times keep a full scan of the 2.4 and 5 GHz bands around three seconds.
constexpr uint32_t kActiveScanMinMs = 100;
constexpr uint32_t kActiveScanMaxMs = 200;
constexpr uint32_t kPassiveScanMs = 200;

#define TAG "WifiScanApp"

// Brings the Wi-Fi driver up in station mode. No network interface is created: the scan
// only needs the radio, and Xiaozhi's WifiManager creates the real station interface later.
bool StartWifi() {
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return false;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return false;
    }
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    // Same as WifiManager::Initialize(): nothing about this scan goes into NVS.
    config.nvs_enable = false;
    err = esp_wifi_init(&config);
    if (err != ESP_OK) {
        return false;
    }
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err != ESP_OK) {
        esp_wifi_deinit();
        return false;
    }
    return true;
}

// Full teardown, otherwise the later esp_wifi_init() of Xiaozhi would fail.
void StopWifi() {
    esp_wifi_stop();
    esp_wifi_deinit();
}

int SignalBars(int rssi) {
    if (rssi >= -55) {
        return 4;
    }
    if (rssi >= -67) {
        return 3;
    }
    if (rssi >= -78) {
        return 2;
    }
    return 1;
}

// Lists the nearby access points sorted by signal strength. The radio is only on while a
// scan runs; Xiaozhi's own connection is untouched because it starts after the launcher.
class WifiScanApp : public LauncherApp {
public:
    const char* name() const override { return "Wi-Fi 扫描"; }
    const char* icon() const override { return LAUNCHER_ICON_WIFI; }
    uint32_t accent() const override { return launcher_ui::kColorAccent; }
    const char* description() const override { return "扫描附近热点，按信号强度显示信道和电平"; }

protected:
    void OnStart() override {
        using namespace launcher_ui;
        status_label_ = CreateLabel(content_, "", &launcher_font_14, kColorAccent);
        lv_obj_set_pos(status_label_, 12, 5);
        lv_obj_set_size(status_label_, content_width_ - 24, 20);
        lv_label_set_long_mode(status_label_, LV_LABEL_LONG_DOT);

        scroll_ = CreatePanel(content_, 0, kListTop, content_width_,
                              content_height_ - kListTop - kBottomAreaHeight, kColorBackground, 0);
        lv_obj_set_style_bg_opa(scroll_, LV_OPA_TRANSP, 0);
        lv_obj_add_flag(scroll_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_scroll_dir(scroll_, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(scroll_, LV_SCROLLBAR_MODE_AUTO);
        list_ = CreatePanel(scroll_, 0, 0, content_width_ - 8, 0, kColorBackground, 0);
        lv_obj_set_style_bg_opa(list_, LV_OPA_TRANSP, 0);

        scan_button_ = CreateButton(content_, "扫描", kButtonScan, content_width_ - 104,
                                    content_height_ - 34, 96, 30, kColorAccent);
        legend_ = CreateLabel(content_, "黄色为开放网络", &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(legend_, 12, content_height_ - 28);

        state_ = kScanPending;
        SetStatus("正在扫描 Wi-Fi，请稍候...");
    }

    void OnEvent(const LauncherEvent& event) override {
        const bool scan =
            event.type == LauncherEventType::ButtonClick ||
            (event.type == LauncherEventType::TouchButton && event.value == kButtonScan) ||
            (event.type == LauncherEventType::Key && event.value == 'r');
        if (scan && state_ == kScanIdle) {
            state_ = kScanPending;
            SetStatus("正在扫描 Wi-Fi，请稍候...");
        }
    }

    void OnTick() override {
        if (state_ != kScanPending) {
            return;
        }
        state_ = kScanIdle;
        vTaskDelay(pdMS_TO_TICKS(kRefreshDelayMs));
        RunScan();
    }

private:
    void SetStatus(const char* text, uint32_t color = launcher_ui::kColorAccent) {
        launcher_ui::LvglLock lock;
        lv_label_set_text(status_label_, text);
        lv_obj_set_style_text_color(status_label_, lv_color_hex(color), 0);
    }

    void RunScan() {
        const uint32_t heap_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        if (!StartWifi()) {
            ESP_LOGE(TAG, "Wi-Fi init failed");
            SetStatus("Wi-Fi 初始化失败", launcher_ui::kColorDanger);
            return;
        }

        const int64_t start_us = esp_timer_get_time();
        wifi_scan_config_t config = {};
        config.scan_time.active.min = kActiveScanMinMs;
        config.scan_time.active.max = kActiveScanMaxMs;
        config.scan_time.passive = kPassiveScanMs;
        esp_err_t err = esp_wifi_scan_start(&config, true);
        uint16_t count = 0;
        if (err == ESP_OK) {
            err = esp_wifi_scan_get_ap_num(&count);
        }
        std::vector<wifi_ap_record_t> records;
        if (err == ESP_OK && count > 0) {
            records.resize(std::min<uint16_t>(count, kMaxNetworks));
            uint16_t fetched = static_cast<uint16_t>(records.size());
            err = esp_wifi_scan_get_ap_records(&fetched, records.data());
            records.resize(err == ESP_OK ? fetched : 0);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Scan failed: %s", esp_err_to_name(err));
            esp_wifi_clear_ap_list();
        }
        const int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000;
        StopWifi();
        ESP_LOGI(TAG, "Scan took %d ms and returned %u networks; internal heap %u -> %u",
                 static_cast<int>(elapsed_ms), static_cast<unsigned>(records.size()),
                 static_cast<unsigned>(heap_before),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));

        std::stable_sort(
            records.begin(), records.end(),
            [](const wifi_ap_record_t& a, const wifi_ap_record_t& b) { return a.rssi > b.rssi; });

        char status[80];
        if (records.empty()) {
            snprintf(status, sizeof(status), "未发现热点，用时 %d 秒",
                     static_cast<int>(elapsed_ms / 1000));
        } else {
            snprintf(status, sizeof(status), "发现 %u 个热点，用时 %d 秒，BOOT 短按重扫",
                     static_cast<unsigned>(records.size()), static_cast<int>(elapsed_ms / 1000));
        }
        launcher_ui::LvglLock lock;
        BuildList(records);
        lv_label_set_text(status_label_, status);
    }

    // LVGL mutex held.
    void BuildList(const std::vector<wifi_ap_record_t>& records) {
        using namespace launcher_ui;
        lv_obj_clean(list_);
        int y = 0;
        for (const wifi_ap_record_t& ap : records) {
            const int bars = SignalBars(ap.rssi);
            for (int bar = 0; bar < bars; bar++) {
                const int bar_height = 4 + bar * 4;
                CreatePanel(list_, 10 + bar * 5, y + kRowHeight / 2 + 5 - bar_height, 3, bar_height,
                            bars >= 3 ? kColorSuccess : bars == 2 ? kColorWarning : kColorDanger,
                            0);
            }
            std::string ssid =
                ap.ssid[0] == '\0' ? "(隐藏网络)" : reinterpret_cast<const char*>(ap.ssid);
            // Open networks are highlighted; everything else is shown in the text colour.
            lv_obj_t* name =
                CreateLabel(list_, ssid.c_str(), &launcher_font_14,
                            ap.authmode == WIFI_AUTH_OPEN ? kColorWarning : kColorText);
            lv_obj_set_pos(name, 38, y + 4);
            lv_obj_set_size(name, content_width_ - 150, kRowHeight - 4);
            lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);

            char text[48];
            snprintf(text, sizeof(text), "CH%d", ap.primary);
            lv_obj_t* channel = CreateLabel(list_, text, &launcher_font_14, kColorTextDim);
            lv_obj_set_pos(channel, content_width_ - 108, y + 4);
            lv_obj_set_size(channel, 40, kRowHeight - 4);

            snprintf(text, sizeof(text), "%d dBm", ap.rssi);
            lv_obj_t* level = CreateLabel(list_, text, &launcher_font_14, kColorText);
            lv_obj_set_pos(level, content_width_ - 66, y + 4);
            lv_obj_set_size(level, 58, kRowHeight - 4);
            lv_obj_set_style_text_align(level, LV_TEXT_ALIGN_RIGHT, 0);
            y += kRowHeight;
        }
        lv_obj_set_height(list_, y);
        lv_obj_scroll_to_y(scroll_, 0, LV_ANIM_OFF);
    }

    lv_obj_t* status_label_ = nullptr;
    lv_obj_t* scroll_ = nullptr;
    lv_obj_t* list_ = nullptr;
    lv_obj_t* scan_button_ = nullptr;
    lv_obj_t* legend_ = nullptr;
    ScanState state_ = kScanIdle;
};

const LauncherAppRegistration kRegisterWifiScan(kOrderWifiScan,
                                                [] { return std::make_unique<WifiScanApp>(); });

}  // namespace

#endif  // CONFIG_LAUNCHER_ENABLE
