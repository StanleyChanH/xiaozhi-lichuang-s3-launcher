#include "qmi8658.h"

#if CONFIG_LAUNCHER_ENABLE

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <math.h>
#include <algorithm>

#define TAG "QMI8658"

namespace {

constexpr uint8_t kRegWhoAmI = 0x00;
constexpr uint8_t kWhoAmIValue = 0x05;
constexpr uint8_t kRegCtrl1 = 0x02;
constexpr uint8_t kRegCtrl2 = 0x03;  // accelerometer
constexpr uint8_t kRegCtrl3 = 0x04;  // gyroscope
constexpr uint8_t kRegCtrl7 = 0x08;  // sensor enable
constexpr uint8_t kRegTempLow = 0x33;
constexpr uint8_t kRegAccelXLow = 0x35;  // AX_L .. GZ_H, 12 bytes, little endian
constexpr uint8_t kRegReset = 0x60;

constexpr uint8_t kResetCommand = 0xB0;
constexpr uint8_t kCtrl1AutoIncrement = 0x40;
constexpr uint8_t kCtrl2AccelOn = 0x95;  // ±4 g, 250 Hz
constexpr uint8_t kCtrl3GyroOn = 0xD5;   // ±512 dps, 250 Hz
constexpr uint8_t kCtrl7EnableAll = 0x03;

}  // namespace

Qmi8658::Qmi8658(i2c_master_bus_handle_t bus) : I2cDevice(bus, kDefaultAddress) {}

Qmi8658::~Qmi8658() {
    if (i2c_device_ != nullptr) {
        i2c_master_bus_rm_device(i2c_device_);
        i2c_device_ = nullptr;
    }
}

esp_err_t Qmi8658::ReadRegs(uint8_t reg, uint8_t* buffer, size_t length) {
    return i2c_master_transmit_receive(i2c_device_, &reg, 1, buffer, length, 50);
}

esp_err_t Qmi8658::WriteReg(uint8_t reg, uint8_t value) {
    const uint8_t buffer[2] = {reg, value};
    return i2c_master_transmit(i2c_device_, buffer, 2, 50);
}

bool Qmi8658::Probe() {
    uint8_t who_am_i = 0;
    return ReadRegs(kRegWhoAmI, &who_am_i, 1) == ESP_OK && who_am_i == kWhoAmIValue;
}

bool Qmi8658::Start() {
    if (!Probe()) {
        return false;
    }
    bool ok = WriteReg(kRegReset, kResetCommand) == ESP_OK;
    if (ok) {
        vTaskDelay(pdMS_TO_TICKS(15));
        ok = WriteReg(kRegCtrl1, kCtrl1AutoIncrement) == ESP_OK &&
             WriteReg(kRegCtrl7, kCtrl7EnableAll) == ESP_OK &&
             WriteReg(kRegCtrl2, kCtrl2AccelOn) == ESP_OK &&
             WriteReg(kRegCtrl3, kCtrl3GyroOn) == ESP_OK;
    }
    if (!ok) {
        ESP_LOGW(TAG, "Configuration failed");
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    return ok;
}

void Qmi8658::Stop() { WriteReg(kRegCtrl7, 0x00); }

bool Qmi8658::ReadRaw(int16_t accel[3], int16_t gyro[3]) {
    // The six data registers are read in one burst, so the chip's register lock keeps the
    // sample consistent. The caller polls faster than the output rate and may therefore
    // see the same sample twice.
    uint8_t buffer[12];
    if (ReadRegs(kRegAccelXLow, buffer, sizeof(buffer)) != ESP_OK) {
        return false;
    }
    for (int axis = 0; axis < 3; axis++) {
        accel[axis] = static_cast<int16_t>(buffer[axis * 2] | (buffer[axis * 2 + 1] << 8));
        gyro[axis] = static_cast<int16_t>(buffer[6 + axis * 2] | (buffer[6 + axis * 2 + 1] << 8));
    }
    return true;
}

bool Qmi8658::Calibrate() {
    int32_t accel_sum[3] = {0, 0, 0};
    int32_t gyro_sum[3] = {0, 0, 0};
    int samples = 0;
    // The first readings after the sensors are enabled are worthless: the data registers
    // read zero for about 100 ms and the gyroscope then needs some 200 ms to settle.
    // Throw away that many valid samples before averaging.
    constexpr int kWarmUpSamples = 30;
    for (int attempt = 0; attempt < 120 && samples < kWarmUpSamples + 25; attempt++) {
        int16_t accel[3];
        int16_t gyro[3];
        if (ReadRaw(accel, gyro) && (accel[0] | accel[1] | accel[2]) != 0) {
            samples++;
            if (samples > kWarmUpSamples) {
                for (int axis = 0; axis < 3; axis++) {
                    accel_sum[axis] += accel[axis];
                    gyro_sum[axis] += gyro[axis];
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    samples = std::max(0, samples - kWarmUpSamples);
    if (samples == 0) {
        return false;
    }

    float accel[3];
    float gyro[3];
    for (int axis = 0; axis < 3; axis++) {
        accel[axis] = static_cast<float>(accel_sum[axis]) / samples;
        gyro[axis] = static_cast<float>(gyro_sum[axis]) / samples;
    }

    // At rest |accel| is exactly 1 g. Check that it matches the expected ±4 g scale and
    // fall back to the nearest power-of-two scale if the chip was configured differently.
    const float magnitude = sqrtf(accel[0] * accel[0] + accel[1] * accel[1] + accel[2] * accel[2]);
    const float kCandidates[] = {2048.0f, 4096.0f, 8192.0f, 16384.0f};
    float best = kCandidates[2];  // 8192
    float best_error = fabsf(magnitude - best);
    for (float candidate : kCandidates) {
        const float error = fabsf(magnitude - candidate);
        if (error < best_error) {
            best = candidate;
            best_error = error;
        }
    }
    accel_scale_ = 1.0f / best;

    for (int axis = 0; axis < 3; axis++) {
        gyro_bias_[axis] = gyro[axis] * gyro_scale_;
    }
    ESP_LOGI(TAG,
             "Calibrated from %d samples: |accel| = %.0f counts (scale %.0f counts/g), "
             "gyro bias %.2f %.2f %.2f dps",
             samples, magnitude, best, gyro_bias_[0], gyro_bias_[1], gyro_bias_[2]);
    return true;
}

bool Qmi8658::Read(float accel[3], float gyro[3], float* temperature) {
    int16_t raw_accel[3];
    int16_t raw_gyro[3];
    if (!ReadRaw(raw_accel, raw_gyro)) {
        return false;
    }
    for (int axis = 0; axis < 3; axis++) {
        if (accel != nullptr) {
            accel[axis] = raw_accel[axis] * accel_scale_;
        }
        if (gyro != nullptr) {
            gyro[axis] = raw_gyro[axis] * gyro_scale_ - gyro_bias_[axis];
        }
    }
    if (temperature != nullptr) {
        uint8_t buffer[2];
        *temperature = 0.0f;
        if (ReadRegs(kRegTempLow, buffer, sizeof(buffer)) == ESP_OK) {
            *temperature = static_cast<int16_t>(buffer[0] | (buffer[1] << 8)) / 256.0f;
        }
    }
    return true;
}

#endif  // CONFIG_LAUNCHER_ENABLE
