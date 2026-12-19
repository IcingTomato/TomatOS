#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_err.h"

// Start a lightweight background task that reads bytes from ESP32-S3 USB-Serial/JTAG
// and translates ASCII + VT100 escape sequences into byok_key_t events on key_q.
// Lets you type into BYOK Launcher / SSH Terminal right from your Mac over USB!
esp_err_t byok_usb_serial_input_start(QueueHandle_t key_q);
