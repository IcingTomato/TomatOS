// Non-blocking USB-Serial/JTAG keyboard input reader.
// Allows typing into Launcher / SSH Terminal from Mac/PC over USB (`screen /dev/cu.usbmodem* 115200`).

#include "byok_bsp.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "byok_usbs";
static QueueHandle_t s_q = NULL;
static bool s_started = false;

static void send_key(byok_key_t k) {
    if (s_q) xQueueSend(s_q, &k, 0);
}

static void serial_rx_task(void *arg) {
    (void)arg;
    uint8_t buf[32];
    int esc_state = 0; // 0=normal, 1=got ESC, 2=got ESC [
    int csi_param = 0;

    for (;;) {
        int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), pdMS_TO_TICKS(30));
        if (n <= 0) {
            if (esc_state == 1) {
                // Lone ESC timeout -> emit ESC key
                byok_key_t k = {.kind = BYOK_KEY_ESC};
                send_key(k);
                esc_state = 0;
            }
            continue;
        }

        for (int i = 0; i < n; i++) {
            uint8_t b = buf[i];
            if (esc_state == 0) {
                if (b == 0x1B) {
                    esc_state = 1;
                    csi_param = 0;
                } else if (b == '\r' || b == '\n') {
                    byok_key_t k = {.kind = BYOK_KEY_ENTER};
                    send_key(k);
                } else if (b == 0x7F || b == 0x08) {
                    byok_key_t k = {.kind = BYOK_KEY_BKSP};
                    send_key(k);
                } else if (b == '\t') {
                    byok_key_t k = {.kind = BYOK_KEY_TAB};
                    send_key(k);
                } else if (b >= 0x01 && b <= 0x1F) {
                    byok_key_t k = {.kind = BYOK_KEY_CHAR, .ch = (char)b, .ctrl = true};
                    send_key(k);
                } else if (b >= 0x20 && b <= 0x7E) {
                    byok_key_t k = {.kind = BYOK_KEY_CHAR, .ch = (char)b};
                    send_key(k);
                }
            } else if (esc_state == 1) {
                if (b == '[' || b == 'O') {
                    esc_state = 2;
                    csi_param = 0;
                } else {
                    // Alt + key
                    byok_key_t k = {.kind = BYOK_KEY_CHAR, .ch = (char)b, .alt = true};
                    send_key(k);
                    esc_state = 0;
                }
            } else if (esc_state == 2) {
                if (b >= '0' && b <= '9') {
                    csi_param = csi_param * 10 + (b - '0');
                } else if (b == ';') {
                    // ignore modifiers
                } else {
                    byok_key_t k = {0};
                    switch (b) {
                        case 'A': k.kind = BYOK_KEY_UP; break;
                        case 'B': k.kind = BYOK_KEY_DOWN; break;
                        case 'C': k.kind = BYOK_KEY_RIGHT; break;
                        case 'D': k.kind = BYOK_KEY_LEFT; break;
                        case 'H': k.kind = BYOK_KEY_HOME; break;
                        case 'F': k.kind = BYOK_KEY_END; break;
                        case '~':
                            if (csi_param == 1 || csi_param == 7) k.kind = BYOK_KEY_HOME;
                            else if (csi_param == 3) k.kind = BYOK_KEY_DEL;
                            else if (csi_param == 4 || csi_param == 8) k.kind = BYOK_KEY_END;
                            else if (csi_param == 5) k.kind = BYOK_KEY_PGUP;
                            else if (csi_param == 6) k.kind = BYOK_KEY_PGDN;
                            break;
                        default: break;
                    }
                    if (k.kind != BYOK_KEY_NONE) send_key(k);
                    esc_state = 0;
                }
            }
        }
    }
}

esp_err_t byok_usb_serial_input_start(QueueHandle_t key_q) {
    s_q = key_q;
    if (s_started) return ESP_OK;
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = 512;
    cfg.tx_buffer_size = 512;
    esp_err_t e = usb_serial_jtag_driver_install(&cfg);
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "usb_serial_jtag_driver_install: %s", esp_err_to_name(e));
        return e;
    }
    usb_serial_jtag_vfs_use_driver();
    s_started = true;
    xTaskCreate(serial_rx_task, "byok_usbs", 3072, NULL, 4, NULL);
    return ESP_OK;
}
