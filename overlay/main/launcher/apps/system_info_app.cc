#include <esp_app_desc.h>
#include <esp_camera.h>
#include <esp_chip_info.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_psram.h>
#include <esp_system.h>
#include <esp_timer.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "audio_codec.h"
#include "board.h"
#include "launcher_app.h"
#include "launcher_battery.h"
#include "launcher_ui.h"
#include "qmi8658.h"
#include "system_info.h"

#if CONFIG_LAUNCHER_ENABLE

namespace {

struct InfoRow {
    std::string label;
    std::string value;
    bool is_header = false;
};

InfoRow Header(const char* text) { return {text, "", true}; }

InfoRow Row(const char* label, const std::string& value) { return {label, value, false}; }

const char* ChineseResetReason(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_POWERON:
            return "电源上电";
        case ESP_RST_EXT:
            return "外部复位 (RESET 键)";
        case ESP_RST_SW:
            return "软件重启";
        case ESP_RST_PANIC:
            return "异常崩溃";
        case ESP_RST_INT_WDT:
            return "中断看门狗";
        case ESP_RST_TASK_WDT:
            return "任务看门狗";
        case ESP_RST_WDT:
            return "其他看门狗";
        case ESP_RST_DEEPSLEEP:
            return "深度睡眠唤醒";
        case ESP_RST_BROWNOUT:
            return "欠压复位";
        default:
            return "其他";
    }
}

const char* ChineseOtaState(esp_ota_img_states_t state) {
    switch (state) {
        case ESP_OTA_IMG_NEW:
            return "新固件，待确认";
        case ESP_OTA_IMG_PENDING_VERIFY:
            return "等待校验";
        case ESP_OTA_IMG_VALID:
            return "有效";
        case ESP_OTA_IMG_INVALID:
            return "无效";
        case ESP_OTA_IMG_ABORTED:
            return "已中止";
        default:
            return "未定义";
    }
}

const char* CameraSensorName(int pid) {
    switch (pid) {
        case 0x26:
            return "OV2640";
        case 0x3660:
            return "OV3660";
        case 0x5640:
            return "OV5640";
        case 0x77:
            return "OV7725";
        case 0x9B:
            return "GC0308";
        case 0x2145:
            return "GC2145";
        default:
            return "未知型号";
    }
}

std::vector<InfoRow> CollectInfo() {
    std::vector<InfoRow> rows;
    char value[96];
    auto& board = Board::GetInstance();

    rows.push_back(Header("芯片与存储"));
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    snprintf(value, sizeof(value), "%s rev v%u.%u, %u 核", SystemInfo::GetChipModelName().c_str(),
             chip.revision / 100, chip.revision % 100, chip.cores);
    rows.push_back(Row("芯片", value));
    rows.push_back(Row("MAC", SystemInfo::GetMacAddress()));
    snprintf(value, sizeof(value), "%u MB", (unsigned)(SystemInfo::GetFlashSize() >> 20));
    rows.push_back(Row("Flash", value));
    snprintf(value, sizeof(value), "%u MB", (unsigned)(esp_psram_get_size() >> 20));
    rows.push_back(Row("PSRAM", value));

    rows.push_back(Header("固件"));
    const esp_app_desc_t* app = esp_app_get_description();
    rows.push_back(Row("版本", std::string(app->project_name) + " " + app->version));
    rows.push_back(Row("板型", std::string(BOARD_NAME) + " / " + board.GetBoardType()));
    snprintf(value, sizeof(value), "%s %s", app->date, app->time);
    rows.push_back(Row("编译时间", value));
    rows.push_back(Row("ESP-IDF", app->idf_ver));
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
    esp_ota_get_state_partition(running, &ota_state);
    snprintf(value, sizeof(value), "%s (%s)", running->label, ChineseOtaState(ota_state));
    rows.push_back(Row("运行分区", value));
    rows.push_back(Row("复位原因", ChineseResetReason(esp_reset_reason())));
    snprintf(value, sizeof(value), "%llu 秒", (unsigned long long)(esp_timer_get_time() / 1000000));
    rows.push_back(Row("运行时间", value));

    rows.push_back(Header("内存"));
    snprintf(value, sizeof(value), "空闲 %u KB, 最低 %u KB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >> 10),
             (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) >> 10));
    rows.push_back(Row("内部 RAM", value));
    snprintf(value, sizeof(value), "空闲 %u KB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) >> 10));
    rows.push_back(Row("PSRAM", value));

    rows.push_back(Header("硬件自检"));
    rows.push_back(Row("触摸屏", lv_indev_get_next(nullptr) != nullptr ? "已就绪 (电容触摸)"
                                                                       : "未检测到输入设备"));
    sensor_t* sensor = esp_camera_sensor_get();
    if (sensor != nullptr) {
        snprintf(value, sizeof(value), "%s (PID 0x%04X), %ux%u", CameraSensorName(sensor->id.PID),
                 sensor->id.PID, static_cast<unsigned>(resolution[sensor->status.framesize].width),
                 static_cast<unsigned>(resolution[sensor->status.framesize].height));
        rows.push_back(Row("摄像头", value));
    } else {
        rows.push_back(Row("摄像头", "未检测到"));
    }
    AudioCodec* codec = board.GetAudioCodec();
    snprintf(value, sizeof(value), "输入 %d Hz x%d 声道, 输出 %d Hz", codec->input_sample_rate(),
             codec->input_channels(), codec->output_sample_rate());
    rows.push_back(Row("音频", value));
    i2c_master_bus_handle_t bus = board.GetI2cBusHandle();
    if (bus != nullptr) {
        Qmi8658 imu(bus);
        rows.push_back(Row("姿态传感器", imu.Probe() ? "QMI8658 已检测到" : "未检测到"));
    } else {
        rows.push_back(Row("姿态传感器", "此板型不支持"));
    }
    Backlight* backlight = board.GetBacklight();
    if (backlight != nullptr) {
        snprintf(value, sizeof(value), "%u %%", backlight->brightness());
        rows.push_back(Row("背光", value));
    }

    // Only the board revisions with a battery carry the SY6302 fuel gauge.
    LauncherBatteryStatus battery;
    if (LauncherBattery::GetInstance().Read(battery)) {
        rows.push_back(Header("电池 (SY6302 电量计)"));
        snprintf(value, sizeof(value), "%d %%", battery.percent);
        rows.push_back(Row("电量", value));
        snprintf(value, sizeof(value), "%d.%02d V", battery.millivolts / 1000,
                 (battery.millivolts % 1000 + 5) / 10);
        rows.push_back(Row("电压", value));
        snprintf(value, sizeof(value), "%d mA (%s)", battery.current_ma,
                 battery.charging ? "充电中" : battery.discharging ? "放电中" : "静置");
        rows.push_back(Row("电流", value));
    } else {
        rows.push_back(Row("电量计", "未检测到 (只有带电池的版本才有)"));
    }
    return rows;
}

class SystemInfoApp : public LauncherApp {
public:
    const char* name() const override { return "系统信息"; }
    const char* icon() const override { return LAUNCHER_ICON_CHIP; }
    uint32_t accent() const override { return launcher_ui::kColorViolet; }
    const char* description() const override { return "芯片、内存、固件版本和板载硬件自检"; }

protected:
    void OnStart() override {
        using namespace launcher_ui;
        lv_obj_t* scroll =
            CreatePanel(content_, 0, 0, content_width_, content_height_, kColorBackground, 0);
        lv_obj_set_style_bg_opa(scroll, LV_OPA_TRANSP, 0);
        lv_obj_add_flag(scroll, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_scroll_dir(scroll, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(scroll, LV_SCROLLBAR_MODE_AUTO);
        lv_obj_set_style_pad_all(scroll, 6, 0);
        list_ = CreatePanel(scroll, 0, 0, content_width_ - 12, content_height_ - 12,
                            kColorBackground, 0);
        lv_obj_set_style_bg_opa(list_, LV_OPA_TRANSP, 0);
        Rebuild();
    }

    void OnEvent(const LauncherEvent& event) override {
        const bool refresh = event.type == LauncherEventType::ButtonClick ||
                             (event.type == LauncherEventType::Key &&
                              (event.value == 'r' || event.value == ' ' || event.value == '\r'));
        if (refresh) {
            launcher_ui::LvglLock lock;
            Rebuild();
        }
    }

private:
    // LVGL mutex held.
    void Rebuild() {
        using namespace launcher_ui;
        lv_obj_clean(list_);
        const std::vector<InfoRow> rows = CollectInfo();
        // The list is longer than the screen; repeat it on the console for remote debugging.
        for (const InfoRow& row : rows) {
            ESP_LOGI(TAG_, "%s%s%s", row.label.c_str(), row.is_header ? "" : ": ",
                     row.is_header ? "" : row.value.c_str());
        }
        // One card per section: a title with a rule under it, then the label and value pairs.
        const int card_width = content_width_ - 12;
        const int label_width = 76;
        int y = 0;      // top of the card being filled
        int row_y = 0;  // next free line inside that card
        lv_obj_t* card = nullptr;
        auto CloseCard = [&]() {
            if (card != nullptr) {
                lv_obj_set_height(card, row_y + 4);
                y += row_y + 4 + 6;
            }
        };
        for (const InfoRow& row : rows) {
            if (row.is_header) {
                CloseCard();
                card = CreateCard(list_, 0, y, card_width, 0, 10);
                lv_obj_t* label =
                    CreateLabel(card, row.label.c_str(), &launcher_font_14, kColorAccent);
                lv_obj_set_pos(label, 10, 4);
                CreateGradientLine(card, 10, 24, card_width - 20, 1, kSectionRule);
                row_y = 30;
                continue;
            }
            lv_obj_t* label =
                CreateLabel(card, row.label.c_str(), &launcher_font_14, kColorTextDim);
            lv_obj_set_pos(label, 10, row_y);
            lv_obj_set_width(label, label_width);
            lv_obj_t* text = CreateLabel(card, row.value.c_str(), &launcher_font_14, kColorText);
            lv_obj_set_pos(text, 10 + label_width, row_y);
            lv_obj_set_width(text, card_width - 20 - label_width);
            lv_label_set_long_mode(text, LV_LABEL_LONG_WRAP);
            lv_obj_update_layout(text);
            const int height = lv_obj_get_height(text);
            row_y += (height > 18 ? height : 18) + 2;
        }
        CloseCard();
        lv_obj_t* hint =
            CreateLabel(list_, "BOOT 短按或串口 r 刷新", &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(hint, 0, y + 2);
        y += 24;
        lv_obj_set_height(list_, y);
    }

    static constexpr const char* TAG_ = "SystemInfoApp";

    lv_obj_t* list_ = nullptr;
};

const LauncherAppRegistration kRegisterSystemInfo(kOrderSystemInfo,
                                                  [] { return std::make_unique<SystemInfoApp>(); });

}  // namespace

#endif  // CONFIG_LAUNCHER_ENABLE
