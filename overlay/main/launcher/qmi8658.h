#pragma once

#include <driver/i2c_master.h>
#include <cstdint>

#if CONFIG_LAUNCHER_ENABLE

#include "i2c_device.h"

// Minimal driver for the QMI8658 6-axis IMU (accelerometer + gyroscope).
//
// Every access is error tolerant: a missing or failing chip never aborts the device,
// unlike the helpers in I2cDevice.
class Qmi8658 : public I2cDevice {
public:
    static constexpr uint8_t kDefaultAddress = 0x6A;

    // The caller must make sure `bus` is not null before constructing.
    explicit Qmi8658(i2c_master_bus_handle_t bus);
    ~Qmi8658();

    // True when the chip answers with its WHO_AM_I code.
    bool Probe();

    // Resets the chip and configures accelerometer ±4 g @ 250 Hz and gyroscope
    // ±512 dps @ 250 Hz, the setup the board vendor's BSP uses.
    bool Start();
    void Stop();

    // Takes up to 25 samples with the board at rest. The accelerometer scale is
    // verified against the 1 g gravity vector and the gyroscope bias is recorded.
    // Call with the board lying still.
    bool Calibrate();

    // accel in g, gyro in dps (bias removed), temperature in degrees Celsius.
    // Any of the outputs may be null. Returns false when the chip does not answer.
    bool Read(float accel[3], float gyro[3], float* temperature = nullptr);

private:
    esp_err_t ReadRegs(uint8_t reg, uint8_t* buffer, size_t length);
    esp_err_t WriteReg(uint8_t reg, uint8_t value);
    bool ReadRaw(int16_t accel[3], int16_t gyro[3]);

    float accel_scale_ = 1.0f / 8192.0f;  // ±4 g on a 16 bit value
    float gyro_scale_ = 1.0f / 64.0f;     // ±512 dps on a 16 bit value
    float gyro_bias_[3] = {0.0f, 0.0f, 0.0f};
};

#endif  // CONFIG_LAUNCHER_ENABLE
