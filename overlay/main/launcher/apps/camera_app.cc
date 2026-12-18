#include <esp_camera.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>

#include <cstdint>
#include <cstdio>

#include "board.h"
#include "launcher_app.h"
#include "launcher_ui.h"

#if CONFIG_LAUNCHER_ENABLE

namespace {

enum CameraButton {
    kButtonFreeze = kLauncherButtonUser,
    kButtonFilter,
};

// Image effects applied while a frame is copied into the display buffer.
const char* const kFilterNames[] = {"正常", "镜像", "灰度", "负片"};
constexpr int kFilterNormal = 0;
constexpr int kFilterMirror = 1;
constexpr int kFilterGray = 2;
constexpr int kFilterNegative = 3;
constexpr int kFilterCount = 4;

constexpr int kBarHeight = 34;
constexpr size_t kMaxFrameBytes = 320 * 240 * 2;

// Live viewfinder. Every frame is copied out of the camera driver into one of two PSRAM
// buffers (the driver reuses its own buffer as soon as it is returned) and shown with an
// lv_image. The buffers alternate so LVGL never renders a half-written frame.
class CameraApp : public LauncherApp {
public:
    const char* name() const override { return "相机"; }
    const char* icon() const override { return LAUNCHER_ICON_CAMERA; }
    uint32_t accent() const override { return launcher_ui::kNeonGreen; }
    const char* description() const override { return "实时取景、定格，可切换镜像、灰度、负片"; }

    bool IsAvailable() override { return Board::GetInstance().GetCamera() != nullptr; }

protected:
    void OnStart() override {
        using namespace launcher_ui;
        view_height_ = content_height_ - kBarHeight - 4;
        view_ = CreatePanel(content_, 0, 0, content_width_, view_height_, 0x000000, 0);
        image_ = lv_image_create(view_);
        lv_obj_add_event_cb(image_, OnViewClicked, LV_EVENT_CLICKED, this);

        lv_obj_t* bar = CreatePanel(content_, 0, view_height_ + 4, content_width_, kBarHeight,
                                    kColorBackground, 0);
        freeze_button_ =
            CreateButton(bar, "定格", kButtonFreeze, 6, 4, 80, kBarHeight - 8, kColorAccent);
        filter_button_ =
            CreateButton(bar, "", kButtonFilter, 94, 4, 120, kBarHeight - 8, kColorAccent);
        UpdateFilterButton();
        fps_label_ = CreateLabel(bar, "", &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(fps_label_, 222, 0);
        lv_obj_set_size(fps_label_, 94, kBarHeight);
        lv_obj_set_style_text_align(fps_label_, LV_TEXT_ALIGN_CENTER, 0);

        for (auto& buffer : buffers_) {
            buffer = static_cast<uint8_t*>(
                heap_caps_malloc(kMaxFrameBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        }
        if (buffers_[0] == nullptr || buffers_[1] == nullptr) {
            ESP_LOGE(TAG_, "Failed to allocate the frame buffers");
            lv_obj_t* error =
                CreateLabel(view_, "内存不足，无法显示画面", &launcher_font_14, kColorDanger);
            lv_obj_center(error);
            return;
        }
    }

    void OnEvent(const LauncherEvent& event) override {
        const bool freeze =
            event.type == LauncherEventType::ButtonClick ||
            (event.type == LauncherEventType::TouchButton && event.value == kButtonFreeze) ||
            (event.type == LauncherEventType::Key && event.value == ' ');
        const bool filter =
            (event.type == LauncherEventType::TouchButton && event.value == kButtonFilter) ||
            (event.type == LauncherEventType::Key && event.value == 'f');
        if (!freeze && !filter) {
            return;
        }
        launcher_ui::LvglLock lock;
        if (freeze) {
            frozen_ = !frozen_;
            launcher_ui::SetButtonText(freeze_button_, frozen_ ? "继续" : "定格");
            launcher_ui::SetButtonColor(freeze_button_, frozen_ ? launcher_ui::kColorDanger
                                                                : launcher_ui::kColorAccent);
        } else {
            filter_ = (filter_ + 1) % kFilterCount;
            UpdateFilterButton();
        }
    }

    void OnTick() override {
        if (frozen_ || buffers_[0] == nullptr) {
            return;
        }
        camera_fb_t* frame = esp_camera_fb_get();
        if (frame == nullptr) {
            ESP_LOGW(TAG_, "Camera returned no frame");
            vTaskDelay(pdMS_TO_TICKS(100));
            return;
        }
        if (frame->format == PIXFORMAT_RGB565 &&
            frame->width * frame->height * 2 <= kMaxFrameBytes) {
            const int back = 1 - current_;
            CopyFrame(frame, reinterpret_cast<uint16_t*>(buffers_[back]));
            {
                launcher_ui::LvglLock lock;
                if (!image_configured_) {
                    ConfigureImage(static_cast<int>(frame->width), static_cast<int>(frame->height));
                }
                lv_image_set_src(image_, &descriptors_[back]);
                lv_obj_invalidate(image_);
            }
            current_ = back;
        }
        esp_camera_fb_return(frame);
        UpdateFps();
    }

    void OnStop() override {
        for (auto& buffer : buffers_) {
            heap_caps_free(buffer);
            buffer = nullptr;
        }
        image_ = nullptr;
        image_configured_ = false;
    }

private:
    static void OnViewClicked(lv_event_t* event) {
        if (lv_event_get_code(event) != LV_EVENT_CLICKED) {
            return;
        }
        // Tapping the picture acts like the freeze button.
        LauncherPostEvent(LauncherEventType::TouchButton, kButtonFreeze);
    }

    static uint16_t ToGray(uint16_t pixel) {
        const int r8 = (((pixel >> 11) & 0x1F) << 3) | (((pixel >> 11) & 0x1F) >> 2);
        const int g8 = (((pixel >> 5) & 0x3F) << 2) | (((pixel >> 5) & 0x3F) >> 4);
        const int b8 = ((pixel & 0x1F) << 3) | ((pixel & 0x1F) >> 2);
        const int y8 = (r8 * 77 + g8 * 150 + b8 * 29) >> 8;
        return static_cast<uint16_t>(((y8 >> 3) << 11) | ((y8 >> 2) << 5) | (y8 >> 3));
    }

    // The LCD path expects big-endian RGB565, exactly what Esp32Camera::Capture() feeds it.
    void CopyFrame(const camera_fb_t* frame, uint16_t* destination) {
        const uint16_t* source = reinterpret_cast<const uint16_t*>(frame->buf);
        const int width = static_cast<int>(frame->width);
        const int height = static_cast<int>(frame->height);
        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                const int source_x = filter_ == kFilterMirror ? width - 1 - x : x;
                uint16_t pixel = source[y * width + source_x];
                if (filter_ == kFilterGray) {
                    pixel = ToGray(pixel);
                } else if (filter_ == kFilterNegative) {
                    pixel = static_cast<uint16_t>(~pixel);
                }
                destination[y * width + x] = __builtin_bswap16(pixel);
            }
        }
    }

    // LVGL mutex held.
    void ConfigureImage(int width, int height) {
        for (auto& descriptor : descriptors_) {
            descriptor = {};
            descriptor.header.magic = LV_IMAGE_HEADER_MAGIC;
            descriptor.header.cf = LV_COLOR_FORMAT_RGB565;
            descriptor.header.w = static_cast<uint32_t>(width);
            descriptor.header.h = static_cast<uint32_t>(height);
            descriptor.data_size = static_cast<uint32_t>(width * height * 2);
        }
        descriptors_[0].data = static_cast<const uint8_t*>(buffers_[0]);
        descriptors_[1].data = static_cast<const uint8_t*>(buffers_[1]);
        // The 320x240 frame is taller than the view area: crop it centred.
        lv_obj_set_pos(image_, (content_width_ - width) / 2, (view_height_ - height) / 2);
        image_configured_ = true;
    }

    void UpdateFps() {
        frames_++;
        const int64_t now = esp_timer_get_time();
        if (now - fps_start_us_ < 1000000) {
            return;
        }
        char text[24];
        snprintf(text, sizeof(text), "%d 帧/秒",
                 static_cast<int>(frames_ * 1000000LL / (now - fps_start_us_)));
        frames_ = 0;
        fps_start_us_ = now;
        launcher_ui::LvglLock lock;
        lv_label_set_text(fps_label_, text);
    }

    // LVGL mutex held.
    void UpdateFilterButton() {
        char text[32];
        snprintf(text, sizeof(text), "滤镜: %s", kFilterNames[filter_]);
        launcher_ui::SetButtonText(filter_button_, text);
    }

    static constexpr const char* TAG_ = "CameraApp";

    lv_obj_t* view_ = nullptr;
    lv_obj_t* image_ = nullptr;
    lv_obj_t* freeze_button_ = nullptr;
    lv_obj_t* filter_button_ = nullptr;
    lv_obj_t* fps_label_ = nullptr;
    lv_image_dsc_t descriptors_[2] = {};
    uint8_t* buffers_[2] = {nullptr, nullptr};
    int view_height_ = 0;
    int filter_ = kFilterNormal;
    int current_ = 0;
    int frames_ = 0;
    int64_t fps_start_us_ = esp_timer_get_time();
    bool image_configured_ = false;
    bool frozen_ = false;
};

const LauncherAppRegistration kRegisterCamera(kOrderCamera,
                                              [] { return std::make_unique<CameraApp>(); });

}  // namespace

#endif  // CONFIG_LAUNCHER_ENABLE
