#include <esp_log.h>
#include <esp_timer.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "audio_codec.h"
#include "board.h"
#include "launcher_app.h"
#include "launcher_ui.h"

#if CONFIG_LAUNCHER_ENABLE

namespace {

enum RecorderButton {
    kButtonRecord = kLauncherButtonUser,
    kButtonPlay,
};

enum RecorderState {
    kRecorderIdle,
    kRecorderRecording,
    kRecorderPlaying,
};

constexpr int kRecordSeconds = 5;
// 10 ms per channel at the 24 kHz the codec runs at.
constexpr size_t kChunkSamples = 240;
constexpr int kMeterFullWidth = 190;
constexpr int64_t kMeterIntervalUs = 50 * 1000;
// Upper bound for the audio handled in one tick: 6 chunks are 120 ms of input or 180 ms
// of output, so key presses are never delayed for long.
constexpr int kMaxChunksPerTick = 6;

// Records the microphone channel with the ES7210 and plays it back through the ES8311
// and the speaker, with live level meters for both input channels.
class RecorderApp : public LauncherApp {
public:
    const char* name() const override { return "录音机"; }
    const char* icon() const override { return LAUNCHER_ICON_MICROPHONE; }
    uint32_t accent() const override { return launcher_ui::kNeonCoral; }
    const char* description() const override { return "麦克风录音 5 秒后用喇叭回放，显示实时电平"; }

protected:
    void OnStart() override {
        using namespace launcher_ui;
        codec_ = Board::GetInstance().GetAudioCodec();
        codec_->Start();
        max_samples_ = static_cast<size_t>(kRecordSeconds) * codec_->input_sample_rate();
        samples_.reserve(max_samples_);

        BuildMeter(14, "麦克风");
        BuildMeter(40, "参考通道");

        time_label_ = CreateLabel(content_, "00:00", &launcher_font_32, kColorText);
        lv_obj_set_pos(time_label_, 12, 70);
        char duration[24];
        snprintf(duration, sizeof(duration), "/ 00:%02d", kRecordSeconds);
        lv_obj_t* duration_label =
            CreateLabel(content_, duration, &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(duration_label, 120, 90);

        state_label_ =
            CreateLabel(content_, "按 BOOT 短按或点「录音」开始", &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(state_label_, 12, 124);
        lv_obj_set_width(state_label_, content_width_ - 24);
        lv_label_set_long_mode(state_label_, LV_LABEL_LONG_WRAP);

        CreateButton(content_, "录音", kButtonRecord, 12, content_height_ - 40, 100, 32,
                     kColorAccent);
        CreateButton(content_, "播放", kButtonPlay, 124, content_height_ - 40, 100, 32,
                     kColorAccent);
    }

    void OnEvent(const LauncherEvent& event) override {
        const bool record =
            event.type == LauncherEventType::ButtonClick ||
            (event.type == LauncherEventType::TouchButton && event.value == kButtonRecord) ||
            (event.type == LauncherEventType::Key && event.value == ' ');
        const bool play = event.type == LauncherEventType::TouchButton &&
                          event.value == kButtonPlay && !samples_.empty();
        if (state_ != kRecorderIdle) {
            // A second press stops the current recording and starts playback.
            if (state_ == kRecorderRecording && record) {
                StartPlayback();
            }
            return;
        }
        if (record) {
            StartRecording();
        } else if (play) {
            StartPlayback();
        }
    }

    void OnTick() override {
        // Tick intervals are only approximate, so drain whatever the codec has rather than
        // taking one chunk per tick; otherwise the recording runs slower than real time.
        for (int chunk_index = 0; chunk_index < kMaxChunksPerTick &&
                                  (state_ == kRecorderRecording || state_ == kRecorderPlaying);
             chunk_index++) {
            if (state_ == kRecorderRecording) {
                ReadChunk();
            } else {
                WriteChunk();
            }
        }
    }

    void OnStop() override {
        codec_->EnableInput(false);
        codec_->EnableOutput(false);
    }

private:
    // LVGL mutex held.
    void BuildMeter(int y, const char* caption) {
        using namespace launcher_ui;
        lv_obj_t* label = CreateLabel(content_, caption, &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(label, 12, y - 1);
        lv_obj_set_width(label, 70);
        lv_obj_t* background =
            CreatePanel(content_, 84, y, kMeterFullWidth, 12, kColorSurfaceActive, 6);
        SetOutline(background, kColorAccent, kOutlineOpacity, 1);
        meters_.push_back(CreatePanel(background, 0, 0, 1, 12, kColorSuccess, 6));
    }

    void SetStateLabel(const char* text) {
        launcher_ui::LvglLock lock;
        lv_label_set_text(state_label_, text);
    }

    void StartRecording() {
        samples_.clear();
        codec_->EnableOutput(false);
        codec_->EnableInput(true);
        state_ = kRecorderRecording;
        start_us_ = esp_timer_get_time();
        SetStateLabel("录音中...");
    }

    void StartPlayback() {
        if (samples_.empty()) {
            return;
        }
        codec_->EnableInput(false);
        codec_->EnableOutput(true);
        play_position_ = 0;
        state_ = kRecorderPlaying;
        start_us_ = esp_timer_get_time();
        SetStateLabel("回放中...");
    }

    void FinishPlayback() {
        codec_->EnableOutput(false);
        state_ = kRecorderIdle;
        char text[48];
        snprintf(text, sizeof(text), "录音 %.1f 秒，回放结束",
                 samples_.size() / static_cast<float>(codec_->input_sample_rate()));
        SetStateLabel(text);
        {
            launcher_ui::LvglLock lock;
            SetMeterLevels(0, 0);
        }
    }

    void ReadChunk() {
        std::vector<int16_t> chunk(kChunkSamples * codec_->input_channels());
        if (!codec_->InputData(chunk)) {
            return;
        }
        const int channels = codec_->input_channels();
        int peaks[2] = {0, 0};
        for (size_t frame = 0; frame < kChunkSamples; frame++) {
            for (int channel = 0; channel < channels && channel < 2; channel++) {
                peaks[channel] =
                    std::max(peaks[channel], std::abs(chunk[frame * channels + channel]));
            }
        }
        const size_t count = std::min(kChunkSamples, max_samples_ - samples_.size());
        for (size_t frame = 0; frame < count; frame++) {
            samples_.push_back(chunk[frame * channels]);
        }
        UpdateTimeLabel();
        launcher_ui::LvglLock lock;
        SetMeterLevels(peaks[0], peaks[1]);
        if (samples_.size() >= max_samples_) {
            StartPlayback();
        }
    }

    void WriteChunk() {
        constexpr size_t kPlaybackChunk = 720;  // 30 ms
        const size_t count = std::min(kPlaybackChunk, samples_.size() - play_position_);
        if (count == 0) {
            FinishPlayback();
            return;
        }
        std::vector<int16_t> chunk(samples_.begin() + play_position_,
                                   samples_.begin() + play_position_ + count);
        // Blocks while the codec buffer is full, which is what paces the playback.
        codec_->OutputData(chunk);
        play_position_ += count;
        UpdateTimeLabel();
    }

    // Seconds since recording or playback started.
    void UpdateTimeLabel() {
        const int64_t now = esp_timer_get_time();
        if (now - meter_us_ < kMeterIntervalUs) {
            return;
        }
        meter_us_ = now;
        char text[8];
        snprintf(text, sizeof(text), "00:%02d", static_cast<int>((now - start_us_) / 1000000));
        launcher_ui::LvglLock lock;
        lv_label_set_text(time_label_, text);
    }

    // LVGL mutex held.
    void SetMeterLevels(int peak_a, int peak_b) {
        const int peaks[2] = {peak_a, peak_b};
        for (int channel = 0; channel < static_cast<int>(meters_.size()); channel++) {
            // Map -60 dBFS..0 dBFS onto the meter width.
            const float db =
                peaks[channel] > 0 ? 20.0f * log10f(peaks[channel] / 32768.0f) : -60.0f;
            const int width = std::clamp(static_cast<int>((db + 60.0f) / 60.0f * kMeterFullWidth),
                                         1, kMeterFullWidth);
            lv_obj_set_width(meters_[channel], width);
            lv_obj_set_style_bg_color(
                meters_[channel],
                lv_color_hex(db > -6.0f ? launcher_ui::kColorDanger : launcher_ui::kColorSuccess),
                0);
        }
    }

    AudioCodec* codec_ = nullptr;
    std::vector<int16_t> samples_;
    std::vector<lv_obj_t*> meters_;
    lv_obj_t* time_label_ = nullptr;
    lv_obj_t* state_label_ = nullptr;
    size_t play_position_ = 0;
    size_t max_samples_ = 0;
    RecorderState state_ = kRecorderIdle;
    int64_t start_us_ = 0;
    int64_t meter_us_ = 0;
};

const LauncherAppRegistration kRegisterRecorder(kOrderRecorder,
                                                [] { return std::make_unique<RecorderApp>(); });

}  // namespace

#endif  // CONFIG_LAUNCHER_ENABLE
