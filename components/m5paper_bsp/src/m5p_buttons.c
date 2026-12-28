// M5Stack PaperMono-Lite Physical Side Keys (KEY1=GPIO2, KEY2=GPIO3) -> TomatOS Button Events
// - KEY1 (GPIO2): short -> UP,   long (650ms) -> EXECUTE
// - KEY2 (GPIO3): short -> DOWN, long (650ms) -> POWER (Back / Menu)
// - KEY1 + KEY2 held together (600ms) -> COMBO_LAUNCHER (Return to TomatOS Launcher!)

#include "byok_bsp.h"

#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

typedef struct {
    bool    stable;
    bool    last_raw;
    int64_t change_ms;
    int64_t press_ms;
    bool    long_fired;
    bool    suppress_release;
} key_st_t;

static const int s_gpios[2] = {M5P_GPIO_BTN_A, M5P_GPIO_BTN_B};
static key_st_t      s_st[2];
static QueueHandle_t s_q = NULL;
static bool          s_combo_fired = false;
static int64_t       s_combo_start_ms = 0;

static inline int64_t now_ms(void) {
    return esp_timer_get_time() / 1000LL;
}

static void push_evt(byok_btn_id_t id, byok_btn_evt_kind_t kind) {
    if (!s_q) return;
    byok_btn_event_t ev = {.id = id, .kind = kind};
    xQueueSend(s_q, &ev, 0);
}

static void btn_task(void *arg) {
    (void)arg;
    for (;;) {
        int64_t t = now_ms();

        for (int i = 0; i < 2; i++) {
            bool raw = (gpio_get_level(s_gpios[i]) == 0);
            if (raw != s_st[i].last_raw) {
                s_st[i].last_raw = raw;
                s_st[i].change_ms = t;
            }
            if ((t - s_st[i].change_ms) >= 25 && raw != s_st[i].stable) {
                s_st[i].stable = raw;
                if (raw) {
                    s_st[i].press_ms = t;
                    s_st[i].long_fired = false;
                    s_st[i].suppress_release = false;
                } else {
                    if (!s_st[i].long_fired && !s_st[i].suppress_release) {
                        push_evt(i == 0 ? BYOK_BTN_UP : BYOK_BTN_DOWN, BYOK_BTN_EVT_PRESS);
                    }
                    s_st[i].long_fired = false;
                    s_st[i].suppress_release = false;
                }
            }
        }

        // KEY1 + KEY2 combo -> Return to TomatOS Launcher from any SD app!
        if (s_st[0].stable && s_st[1].stable) {
            if (s_combo_start_ms == 0) s_combo_start_ms = t;
            if (!s_combo_fired && (t - s_combo_start_ms) >= 600) {
                s_combo_fired = true;
                s_st[0].suppress_release = s_st[1].suppress_release = true;
                s_st[0].long_fired = s_st[1].long_fired = true;
                push_evt(BYOK_BTN_LIGHT, BYOK_BTN_EVT_COMBO_LAUNCHER);
            }
        } else {
            s_combo_start_ms = 0;
            s_combo_fired = false;
        }

        // Single-key long-press mappings (KEY1 long = EXECUTE, KEY2 long = POWER/Back)
        if (s_combo_start_ms == 0) {
            for (int i = 0; i < 2; i++) {
                if (s_st[i].stable && !s_st[i].long_fired && (t - s_st[i].press_ms) >= 650) {
                    s_st[i].long_fired = true;
                    push_evt(i == 0 ? BYOK_BTN_EXECUTE : BYOK_BTN_POWER, BYOK_BTN_EVT_PRESS);
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

void byok_buttons_init(void) {
    if (s_q) return;
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << M5P_GPIO_BTN_A) | (1ULL << M5P_GPIO_BTN_B),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);

    int64_t t = now_ms();
    for (int i = 0; i < 2; i++) {
        bool down = (gpio_get_level(s_gpios[i]) == 0);
        s_st[i].stable = down;
        s_st[i].last_raw = down;
        s_st[i].change_ms = t;
        s_st[i].press_ms = t;
        s_st[i].suppress_release = down;
        s_st[i].long_fired = down;
    }

    s_q = xQueueCreate(24, sizeof(byok_btn_event_t));
    xTaskCreate(btn_task, "m5p_btn", 2560, NULL, 6, NULL);
}

bool byok_buttons_poll(byok_btn_event_t *out, uint32_t timeout_ms) {
    if (!s_q || !out) return false;
    return xQueueReceive(s_q, out, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

bool byok_btn_is_down(byok_btn_id_t id) {
    if (id == BYOK_BTN_UP)   return gpio_get_level(M5P_GPIO_BTN_A) == 0;
    if (id == BYOK_BTN_DOWN) return gpio_get_level(M5P_GPIO_BTN_B) == 0;
    return false;
}
