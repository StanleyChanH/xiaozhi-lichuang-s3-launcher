#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "board.h"
#include "launcher_app.h"
#include "launcher_ui.h"

#if CONFIG_LAUNCHER_ENABLE

namespace {

enum SdCardButton {
    kButtonTest = kLauncherButtonUser,
    kButtonRemount,
};

enum SdCardState {
    kSdIdle,
    kSdMountPending,
    kSdTestPending,
};

constexpr const char* kMountPoint = "/sdcard";
constexpr const char* kTestFile = "/sdcard/launcher_test.txt";
// Written and read back for the speed measurement, then deleted again.
constexpr const char* kSpeedFile = "/sdcard/.launcher_speed_test.bin";
constexpr size_t kSpeedChunkBytes = 32 * 1024;
constexpr int kSpeedChunks = 16;  // 512 KB in total
constexpr size_t kTestFileLimit = 512;
constexpr int kRowHeight = 20;
constexpr int kMaxListedEntries = 60;
constexpr int kListTop = 48;
constexpr int kBottomAreaHeight = 60;
// Lets the status line reach the screen before a blocking call starts.
constexpr int kRefreshDelayMs = 80;

struct FileEntry {
    std::string name;
    bool is_directory = false;
    uint64_t size = 0;
};

std::string FormatSize(uint64_t bytes) {
    char text[24];
    if (bytes >= 1024ULL * 1024 * 1024) {
        snprintf(text, sizeof(text), "%llu.%llu GB", (unsigned long long)(bytes >> 30),
                 (unsigned long long)(bytes * 10 >> 30) % 10);
    } else if (bytes >= 1024 * 1024) {
        snprintf(text, sizeof(text), "%llu.%llu MB", (unsigned long long)(bytes >> 20),
                 (unsigned long long)(bytes * 10 >> 20) % 10);
    } else {
        snprintf(text, sizeof(text), "%llu KB", (unsigned long long)(bytes >> 10));
    }
    return text;
}

// Mounts the microSD card, lists its root directory and measures the read/write speed.
// The card is mounted in the first OnTick() so LVGL can draw the "mounting" message first.
class SdCardApp : public LauncherApp {
public:
    const char* name() const override { return "TF 卡"; }
    const char* icon() const override { return LAUNCHER_ICON_SDCARD; }
    uint32_t accent() const override { return launcher_ui::kNeonOrange; }
    const char* description() const override { return "显示 TF 卡容量和文件列表，测试读写速度"; }

protected:
    void OnStart() override {
        using namespace launcher_ui;
        info_label_ = CreateLabel(content_, "", &launcher_font_20, kColorText);
        lv_obj_set_pos(info_label_, 12, 2);
        usage_label_ = CreateLabel(content_, "", &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(usage_label_, 12, 28);

        scroll_ = CreatePanel(content_, 0, kListTop, content_width_,
                              content_height_ - kListTop - kBottomAreaHeight, kColorBackground, 0);
        lv_obj_set_style_bg_opa(scroll_, LV_OPA_TRANSP, 0);
        lv_obj_add_flag(scroll_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_scroll_dir(scroll_, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(scroll_, LV_SCROLLBAR_MODE_AUTO);
        list_ = CreatePanel(scroll_, 0, 0, content_width_ - 8, 0, kColorBackground, 0);
        lv_obj_set_style_bg_opa(list_, LV_OPA_TRANSP, 0);

        status_label_ = CreateLabel(content_, "", &launcher_font_14, kColorAccent);
        lv_obj_set_pos(status_label_, 12, content_height_ - 56);
        lv_obj_set_width(status_label_, content_width_ - 24);
        lv_label_set_long_mode(status_label_, LV_LABEL_LONG_DOT);
        test_button_ = CreateButton(content_, "读写测试", kButtonTest, content_width_ - 206,
                                    content_height_ - 34, 96, 30, kColorSurface);
        CreateButton(content_, "重新挂载", kButtonRemount, content_width_ - 104,
                     content_height_ - 34, 96, 30, kColorAccent);

        state_ = kSdMountPending;
        SetStatus("正在挂载 TF 卡...");
    }

    void OnEvent(const LauncherEvent& event) override {
        const int button = event.type == LauncherEventType::TouchButton ? event.value : -1;
        const int key = event.type == LauncherEventType::Key ? event.value : 0;
        if (button == kButtonRemount || key == 'r') {
            state_ = kSdMountPending;
            SetStatus("正在挂载 TF 卡...");
        } else if (event.type == LauncherEventType::ButtonClick || button == kButtonTest ||
                   key == 't') {
            if (mounted_) {
                state_ = kSdTestPending;
                SetStatus("正在测试写入和读取...");
            }
        }
    }

    void OnTick() override {
        if (state_ == kSdMountPending) {
            state_ = kSdIdle;
            Mount();
        } else if (state_ == kSdTestPending) {
            state_ = kSdIdle;
            RunTest();
        }
    }

    void OnStop() override { Board::GetInstance().UnmountSdCard(); }

private:
    void SetStatus(const char* text, uint32_t color = launcher_ui::kColorAccent) {
        launcher_ui::LvglLock lock;
        lv_label_set_text(status_label_, text);
        lv_obj_set_style_text_color(status_label_, lv_color_hex(color), 0);
    }

    void Mount() {
        auto& board = Board::GetInstance();
        board.UnmountSdCard();
        vTaskDelay(pdMS_TO_TICKS(kRefreshDelayMs));
        SdCardInfo info;
        const int64_t start_us = esp_timer_get_time();
        const bool mounted = board.MountSdCard(kMountPoint, info);
        const int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000;

        mounted_ = mounted;
        launcher_ui::LvglLock lock;
        launcher_ui::SetButtonColor(
            test_button_, mounted ? launcher_ui::kColorAccent : launcher_ui::kColorSurface);
        if (!mounted) {
            lv_label_set_text(info_label_, "未检测到 TF 卡");
            lv_label_set_text(usage_label_, "");
            lv_obj_clean(list_);
            lv_obj_set_height(list_, 0);
            lv_obj_set_style_text_color(status_label_, lv_color_hex(launcher_ui::kColorWarning), 0);
            lv_label_set_text(status_label_, "请插入 FAT32 或 exFAT 格式的 TF 卡后重新挂载");
            return;
        }
        char text[96];
        snprintf(text, sizeof(text), "%s  %s", info.name.c_str(),
                 FormatSize(info.capacity_bytes).c_str());
        lv_label_set_text(info_label_, text);
        snprintf(text, sizeof(text), "可用 %s / 共 %s，时钟 %u MHz，挂载 %d ms",
                 FormatSize(info.free_bytes).c_str(), FormatSize(info.capacity_bytes).c_str(),
                 static_cast<unsigned>(info.clock_khz / 1000), static_cast<int>(elapsed_ms));
        lv_label_set_text(usage_label_, text);
        const int count = ListFiles();
        snprintf(text, sizeof(text), "根目录共 %d 项", count);
        lv_obj_set_style_text_color(status_label_, lv_color_hex(launcher_ui::kColorAccent), 0);
        lv_label_set_text(status_label_, text);
    }

    // LVGL mutex held. Returns the number of entries shown.
    int ListFiles() {
        lv_obj_clean(list_);
        std::vector<FileEntry> entries;
        DIR* directory = opendir(kMountPoint);
        if (directory != nullptr) {
            while (entries.size() < kMaxListedEntries) {
                const dirent* entry = readdir(directory);
                if (entry == nullptr) {
                    break;
                }
                if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                    continue;
                }
                FileEntry file;
                file.name = entry->d_name;
                file.is_directory = entry->d_type == DT_DIR;
                if (!file.is_directory) {
                    struct stat status{};
                    if (stat((std::string(kMountPoint) + "/" + file.name).c_str(), &status) == 0) {
                        file.size = status.st_size;
                    }
                }
                entries.push_back(std::move(file));
            }
            closedir(directory);
        }
        std::sort(entries.begin(), entries.end(), [](const FileEntry& a, const FileEntry& b) {
            if (a.is_directory != b.is_directory) {
                return a.is_directory;
            }
            return strcasecmp(a.name.c_str(), b.name.c_str()) < 0;
        });

        using namespace launcher_ui;
        const int name_width = content_width_ - 110;
        int y = 0;
        for (const FileEntry& entry : entries) {
            lv_obj_t* name = CreateLabel(list_, entry.name.c_str(), &launcher_font_14,
                                         entry.is_directory ? kColorAccent : kColorText);
            lv_obj_set_pos(name, 10, y);
            lv_obj_set_size(name, name_width, kRowHeight);
            lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
            char text[32];
            if (entry.is_directory) {
                snprintf(text, sizeof(text), "文件夹");
            } else {
                snprintf(text, sizeof(text), "%s", FormatSize(entry.size).c_str());
            }
            lv_obj_t* size = CreateLabel(list_, text, &launcher_font_14, kColorTextDim);
            lv_obj_set_pos(size, name_width + 12, y);
            lv_obj_set_size(size, content_width_ - name_width - 24, kRowHeight);
            lv_obj_set_style_text_align(size, LV_TEXT_ALIGN_RIGHT, 0);
            y += kRowHeight;
        }
        lv_obj_set_height(list_, y);
        lv_obj_scroll_to_y(scroll_, 0, LV_ANIM_OFF);
        return static_cast<int>(entries.size());
    }

    // Writes a buffer, reads it back and compares, then leaves a small readable text file.
    void RunTest() {
        vTaskDelay(pdMS_TO_TICKS(kRefreshDelayMs));
        uint8_t* buffer = static_cast<uint8_t*>(
            heap_caps_aligned_alloc(64, kSpeedChunkBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (buffer == nullptr) {
            SetStatus("内存不足，无法测试", launcher_ui::kColorDanger);
            return;
        }
        for (size_t i = 0; i < kSpeedChunkBytes; i++) {
            buffer[i] = static_cast<uint8_t>(i * 31 + (i >> 8));
        }

        bool ok = true;
        int64_t start_us = esp_timer_get_time();
        FILE* file = fopen(kSpeedFile, "wb");
        ok = file != nullptr;
        for (int i = 0; ok && i < kSpeedChunks; i++) {
            ok = fwrite(buffer, 1, kSpeedChunkBytes, file) == kSpeedChunkBytes;
        }
        if (file != nullptr) {
            ok = fclose(file) == 0 && ok;
        }
        const int64_t write_ms = std::max<int64_t>(1, (esp_timer_get_time() - start_us) / 1000);

        start_us = esp_timer_get_time();
        file = ok ? fopen(kSpeedFile, "rb") : nullptr;
        ok = file != nullptr;
        for (int i = 0; ok && i < kSpeedChunks; i++) {
            ok = fread(buffer, 1, kSpeedChunkBytes, file) == kSpeedChunkBytes;
            for (size_t j = 0; ok && j < kSpeedChunkBytes; j++) {
                ok = buffer[j] == static_cast<uint8_t>(j * 31 + (j >> 8));
            }
        }
        if (file != nullptr) {
            ok = fclose(file) == 0 && ok;
        }
        const int64_t read_ms = std::max<int64_t>(1, (esp_timer_get_time() - start_us) / 1000);
        heap_caps_free(buffer);
        remove(kSpeedFile);

        // A file the user can open on a computer.
        const esp_app_desc_t* app = esp_app_get_description();
        file = ok ? fopen(kTestFile, "w") : nullptr;
        if (file != nullptr) {
            fprintf(file, "Written by the Xiaozhi launcher TF card test.\r\n");
            fprintf(file, "Firmware: %s %s (%s)\r\n", app->project_name, app->version,
                    app->idf_ver);
            fprintf(file, "Uptime: %lld s\r\n", (long long)(esp_timer_get_time() / 1000000));
            ok = fclose(file) == 0;
        }
        if (ok) {
            file = fopen(kTestFile, "r");
            ok = file != nullptr;
            if (file != nullptr) {
                char text[64];
                ok = fgets(text, sizeof(text), file) != nullptr;
                ok = fclose(file) == 0 && ok;
            }
        }

        char status[96];
        uint32_t color = launcher_ui::kColorSuccess;
        if (ok) {
            const uint32_t total_kb = kSpeedChunkBytes * kSpeedChunks / 1024;
            snprintf(status, sizeof(status), "写入 %u KB/s，读取 %u KB/s，校验通过",
                     static_cast<unsigned>(total_kb * 1000 / write_ms),
                     static_cast<unsigned>(total_kb * 1000 / read_ms));
        } else {
            color = launcher_ui::kColorDanger;
            snprintf(status, sizeof(status), "读写失败，请检查 TF 卡是否写保护");
        }
        launcher_ui::LvglLock lock;
        ListFiles();
        lv_obj_set_style_text_color(status_label_, lv_color_hex(color), 0);
        lv_label_set_text(status_label_, status);
    }

    lv_obj_t* info_label_ = nullptr;
    lv_obj_t* usage_label_ = nullptr;
    lv_obj_t* scroll_ = nullptr;
    lv_obj_t* list_ = nullptr;
    lv_obj_t* status_label_ = nullptr;
    lv_obj_t* test_button_ = nullptr;
    SdCardState state_ = kSdIdle;
    bool mounted_ = false;
};

const LauncherAppRegistration kRegisterSdCard(kOrderSdCard,
                                              [] { return std::make_unique<SdCardApp>(); });

}  // namespace

#endif  // CONFIG_LAUNCHER_ENABLE
