#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#if CONFIG_LAUNCHER_ENABLE

// Serial console input for the launcher.
//
// Routes the console UART through its driver (the same arrangement esp_console uses,
// logging keeps working) so that keystrokes can be read with a timeout, and forwards
// them to the launcher as Key events.
class ConsoleInput {
public:
    // Idempotent. The reader task keeps running afterwards: while Xiaozhi is running it
    // reboots the device, which brings the launcher back, when 'q' is received.
    static void Start(QueueHandle_t queue);
};

#endif  // CONFIG_LAUNCHER_ENABLE
