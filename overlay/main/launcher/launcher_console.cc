#include "launcher_console.h"

#if CONFIG_LAUNCHER_ENABLE

#include <driver/uart.h>
#include <driver/uart_vfs.h>
#include <esp_log.h>
#include <esp_system.h>
#include <freertos/task.h>

#include <cstdint>

#include "launcher.h"

#define TAG "LauncherConsole"

namespace {

constexpr uart_port_t kConsoleUart = static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM);
constexpr int kConsoleBaudRate = CONFIG_ESP_CONSOLE_UART_BAUDRATE;
bool s_started = false;

void ConsoleTask(void* arg) {
    (void)arg;
    uint8_t buffer[16];
    for (;;) {
        const int count = uart_read_bytes(kConsoleUart, buffer, sizeof(buffer), pdMS_TO_TICKS(50));
        for (int i = 0; i < count; i++) {
            const char character = static_cast<char>(buffer[i]);
            if (character == 's' || character == 'S') {
                if (LauncherIsActive()) {
                    LauncherPostEvent(LauncherEventType::DebugSnapshot, 0);
                } else {
                    // Xiaozhi is running: nothing dispatches launcher events any more.
                    LauncherDebugSnapshot();
                }
                continue;
            }
            // b and B stand in for the BOOT button, which cannot be pressed remotely.
            if (LauncherIsActive() && (character == 'b' || character == 'B')) {
                LauncherPostEvent(character == 'b' ? LauncherEventType::ButtonClick
                                                   : LauncherEventType::ButtonLongPress,
                                  0);
                continue;
            }
            LauncherPostEvent(LauncherEventType::Key, character);
            if (!LauncherIsActive() && (character == 'q' || character == 'Q')) {
                ESP_LOGW(TAG, "Rebooting into the launcher (received 'q' on the console)");
                vTaskDelay(pdMS_TO_TICKS(100));
                esp_restart();
            }
        }
    }
}

}  // namespace

void ConsoleInput::Start(QueueHandle_t queue) {
    if (s_started || queue == nullptr) {
        return;
    }
    s_started = true;

    // The startup code already set the console baud rate and frame format, and the
    // driver picks up the live settings. Reconfiguring here would only corrupt the
    // character on the line at that moment.
    esp_err_t err = uart_driver_install(kConsoleUart, 512, 0, 0, nullptr, 0);
    if (err == ESP_ERR_INVALID_STATE) {
        // Already installed by the startup code; reuse it.
        err = ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "uart_driver_install failed: %s, console input is disabled",
                 esp_err_to_name(err));
        return;
    }
    // Line endings do not matter to the launcher: every character is forwarded as is.
    uart_vfs_dev_use_driver(kConsoleUart);

    // Roomy enough for a screenshot taken from this task while Xiaozhi runs.
    if (xTaskCreate(ConsoleTask, "launcher_console", 8192, queue, 5, nullptr) != pdPASS) {
        ESP_LOGW(TAG, "Failed to start the console reader task");
    }
    ESP_LOGI(TAG, "Console input enabled on UART%d (%d baud)", kConsoleUart, kConsoleBaudRate);
}

#endif  // CONFIG_LAUNCHER_ENABLE
