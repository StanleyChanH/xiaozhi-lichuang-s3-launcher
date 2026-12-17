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

enum ToneButton {
    kButtonMode = kLauncherButtonUser,
    kButtonDown,
    kButtonUp,
};

enum ToneMode {
    kModeTone = 0,
    kModeSweep,
    kModeMelody,
    kModeCount,
};

const char* const kModeNames[kModeCount] = {"单音", "扫频", "音乐"};

// Equal-tempered notes: the single tone steps through them and the melody indexes them.
struct Note {
    const char* name;
    float frequency;
};

constexpr Note kNotes[] = {
    {"A2 110 Hz", 110.00f},   {"A3 220 Hz", 220.00f}, {"C4 262 Hz", 261.63f},
    {"D4 294 Hz", 293.66f},   {"E4 330 Hz", 329.63f}, {"F4 349 Hz", 349.23f},
    {"G4 392 Hz", 391.99f},   {"A4 440 Hz", 440.00f}, {"B4 494 Hz", 493.88f},
    {"C5 523 Hz", 523.25f},   {"E5 659 Hz", 658.25f}, {"G5 784 Hz", 783.99f},
    {"C6 1047 Hz", 1046.50f},
};
constexpr int kNoteCount = static_cast<int>(sizeof(kNotes) / sizeof(kNotes[0]));
constexpr int kDefaultNote = 7;  // A4

// 小星星: note index and length in beats.
struct MelodyNote {
    int note;
    int beats;
};

constexpr MelodyNote kMelody[] = {
    {2, 1}, {2, 1}, {6, 1}, {6, 1}, {7, 1}, {7, 1}, {6, 2}, {5, 1}, {5, 1}, {4, 1}, {4, 1},
    {3, 1}, {3, 1}, {2, 2}, {6, 1}, {6, 1}, {5, 1}, {5, 1}, {4, 1}, {4, 1}, {3, 2}, {6, 1},
    {6, 1}, {5, 1}, {5, 1}, {4, 1}, {4, 1}, {3, 2}, {2, 1}, {2, 1}, {6, 1}, {6, 1}, {7, 1},
    {7, 1}, {6, 2}, {5, 1}, {5, 1}, {4, 1}, {4, 1}, {3, 1}, {3, 1}, {2, 2},
};
constexpr int kMelodyNoteCount = static_cast<int>(sizeof(kMelody) / sizeof(kMelody[0]));
constexpr int kBeatMs = 320;
constexpr float kSweepMinHz = 100.0f;
constexpr float kSweepMaxHz = 4000.0f;
constexpr float kSweepMs = 3000.0f;
constexpr size_t kChunkSamples = 720;  // 30 ms
constexpr int64_t kLabelIntervalUs = 100 * 1000;

// Sine generator for the speaker: a steady tone, a logarithmic sweep and a melody.
// The blocking write paces the loop, so there are no gaps in the audio.
class ToneApp : public LauncherApp {
public:
    const char* name() const override { return "音调播放"; }
    const char* description() const override { return "喇叭播放单音、扫频和小星星旋律"; }

protected:
    void OnStart() override {
        using namespace launcher_ui;
        codec_ = Board::GetInstance().GetAudioCodec();
        codec_->Start();

        frequency_label_ = CreateLabel(content_, "", &launcher_font_32, kColorText);
        lv_obj_set_pos(frequency_label_, 12, 8);
        note_label_ = CreateLabel(content_, "", &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(note_label_, 12, 50);

        mode_button_ =
            CreateButton(content_, "", kButtonMode, 12, 76, 140, 30, kColorSurfaceActive);
        CreateButton(content_, "-", kButtonDown, 12, 114, 64, 30, kColorSurfaceActive);
        CreateButton(content_, "+", kButtonUp, 84, 114, 68, 30, kColorSurfaceActive);
        UpdateModeButton();

        lv_obj_t* caption = CreateLabel(content_, "音量", &launcher_font_14, kColorTextDim);
        lv_obj_set_pos(caption, 12, content_height_ - 42);
        lv_obj_t* slider = lv_slider_create(content_);
        lv_obj_set_pos(slider, 60, content_height_ - 40);
        lv_obj_set_size(slider, 180, 12);
        lv_obj_set_style_bg_color(slider, lv_color_hex(kColorSurfaceActive), LV_PART_MAIN);
        lv_obj_set_style_bg_color(slider, lv_color_hex(kColorAccent), LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(slider, lv_color_hex(kColorText), LV_PART_KNOB);
        lv_slider_set_range(slider, 0, 100);
        lv_slider_set_value(slider, 60, LV_ANIM_OFF);
        lv_obj_add_event_cb(slider, OnVolumeChanged, LV_EVENT_VALUE_CHANGED, this);
        UpdateLabels();
    }

    void OnEvent(const LauncherEvent& event) override {
        const int button = event.type == LauncherEventType::TouchButton ? event.value : -1;
        const int key = event.type == LauncherEventType::Key ? event.value : 0;
        int step = 0;
        if (event.type == LauncherEventType::ButtonClick || button == kButtonMode || key == 'm') {
            mode_ = static_cast<ToneMode>((mode_ + 1) % kModeCount);
        } else if (button == kButtonUp || key == ']') {
            step = 1;
        } else if (button == kButtonDown || key == '[') {
            step = -1;
        } else {
            return;
        }
        note_ = std::clamp(note_ + step, 0, kNoteCount - 1);
        launcher_ui::LvglLock lock;
        UpdateModeButton();
        UpdateLabels();
    }

    void OnTick() override {
        if (!codec_->output_enabled()) {
            codec_->EnableOutput(true);
        }
        const float sample_rate = static_cast<float>(codec_->output_sample_rate());
        const float sample_ms = 1000.0f / sample_rate;
        std::vector<int16_t> chunk(kChunkSamples);
        for (size_t i = 0; i < kChunkSamples; i++) {
            float frequency = kNotes[note_].frequency;
            float gain = 1.0f;
            if (mode_ == kModeSweep) {
                sweep_ms_ += sample_ms;
                if (sweep_ms_ > kSweepMs) {
                    sweep_ms_ -= kSweepMs;
                }
                frequency = kSweepMinHz * powf(kSweepMaxHz / kSweepMinHz, sweep_ms_ / kSweepMs);
            } else if (mode_ == kModeMelody) {
                const MelodyNote& current = kMelody[melody_index_];
                const float note_ms = current.beats * kBeatMs;
                melody_ms_ += sample_ms;
                if (melody_ms_ >= note_ms) {
                    melody_ms_ -= note_ms;
                    melody_index_ = (melody_index_ + 1) % kMelodyNoteCount;
                }
                frequency = kNotes[current.note].frequency;
                // Short fades at the note edges avoid clicks.
                constexpr float kEdgeMs = 8.0f;
                gain = melody_ms_ < kEdgeMs             ? melody_ms_ / kEdgeMs
                       : note_ms - melody_ms_ < kEdgeMs ? (note_ms - melody_ms_) / kEdgeMs
                                                        : 1.0f;
            }
            phase_ += 2.0f * static_cast<float>(M_PI) * frequency / sample_rate;
            if (phase_ > 2.0f * static_cast<float>(M_PI)) {
                phase_ -= 2.0f * static_cast<float>(M_PI);
            }
            chunk[i] = static_cast<int16_t>(sinf(phase_) * amplitude_ * 0.5f * 32767.0f * gain);
        }
        codec_->OutputData(chunk);

        const int64_t now = esp_timer_get_time();
        if (now - label_us_ >= kLabelIntervalUs && (mode_ == kModeSweep || mode_ == kModeMelody)) {
            label_us_ = now;
            launcher_ui::LvglLock lock;
            UpdateLabels();
        }
    }

    void OnStop() override { codec_->EnableOutput(false); }

private:
    static void OnVolumeChanged(lv_event_t* event) {
        auto* app = static_cast<ToneApp*>(lv_event_get_user_data(event));
        // Leave headroom so the amplifier is never driven at full scale.
        app->amplitude_ =
            lv_slider_get_value(static_cast<lv_obj_t*>(lv_event_get_target(event))) / 100.0f * 0.8f;
    }

    // LVGL mutex held.
    void UpdateModeButton() {
        char text[32];
        snprintf(text, sizeof(text), "模式: %s", kModeNames[mode_]);
        launcher_ui::SetButtonText(mode_button_, text);
    }

    // LVGL mutex held.
    void UpdateLabels() {
        char text[32];
        if (mode_ == kModeSweep) {
            const float frequency =
                kSweepMinHz * powf(kSweepMaxHz / kSweepMinHz, sweep_ms_ / kSweepMs);
            snprintf(text, sizeof(text), "%4.0f Hz", frequency);
            lv_label_set_text(frequency_label_, text);
            lv_label_set_text(note_label_, "100 Hz 到 4000 Hz 来回扫频");
        } else if (mode_ == kModeMelody) {
            const Note& note = kNotes[kMelody[melody_index_].note];
            snprintf(text, sizeof(text), "%s", note.name);
            lv_label_set_text(frequency_label_, text);
            snprintf(text, sizeof(text), "小星星  %d / %d", melody_index_ + 1, kMelodyNoteCount);
            lv_label_set_text(note_label_, text);
        } else {
            lv_label_set_text(frequency_label_, kNotes[note_].name);
            lv_label_set_text(note_label_, "用 + / - 或串口 [ ] 换音，BOOT 短按换模式");
        }
    }

    AudioCodec* codec_ = nullptr;
    lv_obj_t* frequency_label_ = nullptr;
    lv_obj_t* note_label_ = nullptr;
    lv_obj_t* mode_button_ = nullptr;
    ToneMode mode_ = kModeTone;
    float amplitude_ = 0.48f;
    float phase_ = 0.0f;
    float sweep_ms_ = 0.0f;
    float melody_ms_ = 0.0f;
    int melody_index_ = 0;
    int note_ = kDefaultNote;
    int64_t label_us_ = 0;
};

const LauncherAppRegistration kRegisterTone(kOrderTone, [] { return std::make_unique<ToneApp>(); });

}  // namespace

#endif  // CONFIG_LAUNCHER_ENABLE
