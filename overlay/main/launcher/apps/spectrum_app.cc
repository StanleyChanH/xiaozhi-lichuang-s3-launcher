#include <esp_log.h>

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

constexpr int kFftSize = 512;
constexpr int kBarCount = 32;
constexpr size_t kChunkSamples = 240;
constexpr float kMinFrequency = 60.0f;
constexpr float kMaxFrequency = 8000.0f;
// Magnitude of a full-scale sine after the Hann window.
constexpr float kFullScaleMagnitude = kFftSize / 4.0f;
constexpr float kDynamicRangeDb = 80.0f;
constexpr int kChartTop = 30;
constexpr int kChartBottomMargin = 22;

// In-place radix-2 FFT. `real` holds the input and the result.
void Fft(float* real, float* imag, int n) {
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            std::swap(real[i], real[j]);
            std::swap(imag[i], imag[j]);
        }
    }
    for (int length = 2; length <= n; length <<= 1) {
        const float angle = -2.0f * static_cast<float>(M_PI) / length;
        const float step_real = cosf(angle);
        const float step_imag = sinf(angle);
        for (int i = 0; i < n; i += length) {
            float twiddle_real = 1.0f;
            float twiddle_imag = 0.0f;
            const int half = length / 2;
            for (int k = 0; k < half; k++) {
                const float even_real = real[i + k];
                const float even_imag = imag[i + k];
                const float odd_real = real[i + k + half];
                const float odd_imag = imag[i + k + half];
                const float product_real = odd_real * twiddle_real - odd_imag * twiddle_imag;
                const float product_imag = odd_real * twiddle_imag + odd_imag * twiddle_real;
                real[i + k] = even_real + product_real;
                imag[i + k] = even_imag + product_imag;
                real[i + k + half] = even_real - product_real;
                imag[i + k + half] = even_imag - product_imag;
                const float next_real = twiddle_real * step_real - twiddle_imag * step_imag;
                twiddle_imag = twiddle_real * step_imag + twiddle_imag * step_real;
                twiddle_real = next_real;
            }
        }
    }
}

uint32_t BarColor(int bar) {
    // Hue runs from green (low frequencies) to red (high frequencies).
    const float hue = 120.0f * (1.0f - static_cast<float>(bar) / (kBarCount - 1));
    const float chroma = 0.85f;
    const float x = chroma * (1.0f - std::abs(fmodf(hue / 60.0f, 2.0f) - 1.0f));
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    if (hue < 60.0f) {
        r = chroma;
        g = x;
    } else {
        r = x;
        g = chroma;
    }
    return (static_cast<uint32_t>(r * 255) << 16) | (static_cast<uint32_t>(g * 255) << 8) |
           static_cast<uint32_t>(b * 255);
}

// Live spectrum analyser fed by the microphone channel: FFT of 512-sample blocks drawn
// as 32 logarithmically spaced bars, plus peak frequency and level readouts.
class SpectrumApp : public LauncherApp {
public:
    const char* name() const override { return "频谱分析"; }
    const char* icon() const override { return LAUNCHER_ICON_BARS; }
    uint32_t accent() const override { return launcher_ui::kNeonSky; }
    const char* description() const override { return "麦克风实时频谱、峰值频率和声级"; }

protected:
    void OnStart() override {
        using namespace launcher_ui;
        codec_ = Board::GetInstance().GetAudioCodec();
        codec_->Start();
        codec_->EnableInput(true);

        peak_label_ = CreateLabel(content_, "峰值  ---- Hz", &launcher_font_20, kColorAccent);
        lv_obj_set_pos(peak_label_, 10, 2);
        level_label_ = CreateLabel(content_, "声级  -- dB", &launcher_font_14, kColorText);
        lv_obj_set_pos(level_label_, 196, 7);

        chart_left_ = 8;
        chart_height_ = content_height_ - kChartTop - kChartBottomMargin;
        chart_width_ = content_width_ - 2 * chart_left_;
        const float bin_hz = static_cast<float>(codec_->input_sample_rate()) / kFftSize;
        for (int bar = 0; bar <= kBarCount; bar++) {
            const float frequency = kMinFrequency * powf(kMaxFrequency / kMinFrequency,
                                                         bar / static_cast<float>(kBarCount));
            bar_bins_[bar] = static_cast<int>(frequency / bin_hz);
        }
        CreateCard(content_, chart_left_ - 4, kChartTop - 4, chart_width_ + 8, chart_height_ + 8,
                   10);
        const int slot = chart_width_ / kBarCount;
        for (int bar = 0; bar < kBarCount; bar++) {
            lv_obj_t* object =
                CreatePanel(content_, chart_left_ + bar * slot, kChartTop + chart_height_ - 1,
                            slot - 2, 1, BarColor(bar), 2);
            bars_.push_back(object);
        }
        const char* const scale_labels[] = {"60 Hz", "250", "1k", "4k", "8k"};
        const float scale_frequencies[] = {60.0f, 250.0f, 1000.0f, 4000.0f, 8000.0f};
        constexpr int kLabelWidth = 48;
        for (int i = 0; i < 5; i++) {
            const float ratio =
                logf(scale_frequencies[i] / kMinFrequency) / logf(kMaxFrequency / kMinFrequency);
            lv_obj_t* label =
                CreateLabel(content_, scale_labels[i], &launcher_font_14, kColorTextDim);
            lv_obj_set_size(label, kLabelWidth, 16);
            const int center = chart_left_ + static_cast<int>(ratio * (chart_width_ - 4));
            lv_obj_set_pos(label,
                           i == 0 ? chart_left_ - 4
                                  : (i == 4 ? chart_left_ + chart_width_ - 4 - kLabelWidth
                                            : center - kLabelWidth / 2),
                           kChartTop + chart_height_ + 2);
            lv_obj_set_style_text_align(label,
                                        i == 0   ? LV_TEXT_ALIGN_LEFT
                                        : i == 4 ? LV_TEXT_ALIGN_RIGHT
                                                 : LV_TEXT_ALIGN_CENTER,
                                        0);
        }

        samples_.reserve(kFftSize);
        real_.assign(kFftSize, 0.0f);
        imag_.assign(kFftSize, 0.0f);
        window_.resize(kFftSize);
        for (int i = 0; i < kFftSize; i++) {
            window_[i] = 0.5f - 0.5f * cosf(2.0f * static_cast<float>(M_PI) * i / kFftSize);
        }
    }

    void OnTick() override {
        std::vector<int16_t> chunk(kChunkSamples * codec_->input_channels());
        while (samples_.size() < kFftSize) {
            if (!codec_->InputData(chunk)) {
                return;
            }
            const int channels = codec_->input_channels();
            for (size_t frame = 0; frame < kFftSize - samples_.size() && frame < kChunkSamples;
                 frame++) {
                samples_.push_back(chunk[frame * channels]);
            }
        }
        ProcessBlock();
        samples_.clear();
    }

    void OnStop() override { codec_->EnableInput(false); }

private:
    void ProcessBlock() {
        float energy = 0.0f;
        for (int i = 0; i < kFftSize; i++) {
            const float sample = samples_[i] / 32768.0f;
            energy += sample * sample;
            real_[i] = sample * window_[i];
            imag_[i] = 0.0f;
        }
        Fft(real_.data(), imag_.data(), kFftSize);

        int heights[kBarCount];
        float peak_magnitude = 0.0f;
        int peak_bin = 1;
        for (int bar = 0; bar < kBarCount; bar++) {
            float maximum = 0.0f;
            for (int bin = bar_bins_[bar]; bin < bar_bins_[bar + 1] && bin < kFftSize / 2; bin++) {
                const float magnitude = sqrtf(real_[bin] * real_[bin] + imag_[bin] * imag_[bin]);
                if (magnitude > peak_magnitude) {
                    peak_magnitude = magnitude;
                    peak_bin = bin;
                }
                maximum = std::max(maximum, magnitude);
            }
            const float db =
                maximum > 0.0f ? 20.0f * log10f(maximum / kFullScaleMagnitude) : -kDynamicRangeDb;
            heights[bar] = std::clamp(
                static_cast<int>((db + kDynamicRangeDb) / kDynamicRangeDb * chart_height_), 1,
                chart_height_);
        }

        const float rms_db = energy > 0.0f ? 10.0f * log10f(energy / kFftSize) : -90.0f;
        const int peak_hz =
            peak_magnitude > 0.5f
                ? static_cast<int>(peak_bin * codec_->input_sample_rate() / kFftSize)
                : 0;
        char peak_text[32];
        if (peak_hz > 0) {
            snprintf(peak_text, sizeof(peak_text), "峰值  %d Hz", peak_hz);
        } else {
            snprintf(peak_text, sizeof(peak_text), "峰值  ---- Hz");
        }
        char level_text[32];
        snprintf(level_text, sizeof(level_text), "声级  %.0f dB", rms_db);

        block_ = 1 - block_;
        if (block_ != 0) {
            return;  // redraw every other block
        }
        launcher_ui::LvglLock lock;
        for (int bar = 0; bar < kBarCount; bar++) {
            lv_obj_set_pos(bars_[bar], chart_left_ + bar * (chart_width_ / kBarCount),
                           kChartTop + chart_height_ - heights[bar]);
            lv_obj_set_height(bars_[bar], heights[bar]);
        }
        lv_label_set_text(peak_label_, peak_text);
        lv_label_set_text(level_label_, level_text);
    }

    AudioCodec* codec_ = nullptr;
    std::vector<int16_t> samples_;
    std::vector<float> real_;
    std::vector<float> imag_;
    std::vector<float> window_;
    std::vector<lv_obj_t*> bars_;
    lv_obj_t* peak_label_ = nullptr;
    lv_obj_t* level_label_ = nullptr;
    int bar_bins_[kBarCount + 1] = {};
    int chart_left_ = 0;
    int chart_width_ = 0;
    int chart_height_ = 0;
    int block_ = 0;
};

const LauncherAppRegistration kRegisterSpectrum(kOrderSpectrum,
                                                [] { return std::make_unique<SpectrumApp>(); });

}  // namespace

#endif  // CONFIG_LAUNCHER_ENABLE
