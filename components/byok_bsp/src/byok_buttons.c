#include "byok_bsp.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const int s_btn_gpios[BYOK_BTN_COUNT] = {
    [BYOK_BTN_POWER]   = BYOK_GPIO_BTN_POWER,
    [BYOK_BTN_EXECUTE] = BYOK_GPIO_BTN_EXECUTE,
    [BYOK_BTN_LIGHT]   = BYOK_GPIO_BTN_LIGHT,
    [BYOK_BTN_UP]      = BYOK_GPIO_BTN_UP,
    [BYOK_BTN_DOWN]    = BYOK_GPIO_BTN_DOWN,
};

typedef struct {
    bool stable;
    bool last_raw;
    int64_t change_ms;
    int64_t press_ms;
    int64_t next_repeat_ms;
    bool long_fired;
    bool suppress_release;
} btn_state_t;

static btn_state_t s_st[BYOK_BTN_COUNT];
static QueueHandle_t s_q = NULL;
static bool s_combo_fired = false;
static int64_t s_combo_start_ms = 0;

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

        // Update debounced state for all 5 buttons
        for (int i = 0; i < BYOK_BTN_COUNT; i++) {
            bool raw = (gpio_get_level(s_btn_gpios[i]) == 0);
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
                    if (i == BYOK_BTN_UP || i == BYOK_BTN_DOWN) {
                        push_evt((byok_btn_id_t)i, BYOK_BTN_EVT_PRESS);
                        s_st[i].next_repeat_ms = t + 360;
                    }
                } else {
                    if (i != BYOK_BTN_UP && i != BYOK_BTN_DOWN &&
                        !s_st[i].long_fired && !s_st[i].suppress_release) {
                        push_evt((byok_btn_id_t)i, BYOK_BTN_EVT_PRESS);
                    }
                    s_st[i].long_fired = false;
                    s_st[i].suppress_release = false;
                }
            }
        }

        // Check LIGHT + EXECUTE combo -> Return to Launcher!
        if (s_st[BYOK_BTN_LIGHT].stable && s_st[BYOK_BTN_EXECUTE].stable) {
            if (s_combo_start_ms == 0) s_combo_start_ms = t;
            if (!s_combo_fired && (t - s_combo_start_ms) >= 550) {
                s_combo_fired = true;
                s_st[BYOK_BTN_LIGHT].suppress_release = true;
                s_st[BYOK_BTN_EXECUTE].suppress_release = true;
                s_st[BYOK_BTN_LIGHT].long_fired = true;
                s_st[BYOK_BTN_EXECUTE].long_fired = true;
                push_evt(BYOK_BTN_LIGHT, BYOK_BTN_EVT_COMBO_LAUNCHER);
            }
        } else {
            s_combo_start_ms = 0;
            s_combo_fired = false;
        }

        // Repeat & long press checks
        for (int i = 0; i < BYOK_BTN_COUNT; i++) {
            if (!s_st[i].stable) continue;
            if (i == BYOK_BTN_UP || i == BYOK_BTN_DOWN) {
                if (t >= s_st[i].next_repeat_ms) {
                    push_evt((byok_btn_id_t)i, BYOK_BTN_EVT_REPEAT);
                    s_st[i].next_repeat_ms = t + 110;
                }
            } else {
                // Avoid firing single long-press while combo is held
                if (s_combo_start_ms > 0 && (i == BYOK_BTN_LIGHT || i == BYOK_BTN_EXECUTE)) continue;
                int64_t threshold = (i == BYOK_BTN_POWER) ? 1200 : 750;
                if (!s_st[i].long_fired && (t - s_st[i].press_ms) >= threshold) {
                    s_st[i].long_fired = true;
                    push_evt((byok_btn_id_t)i, BYOK_BTN_EVT_LONG);
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

void byok_buttons_init(void) {
    if (s_q) return;
    uint64_t mask = 0;
    for (int i = 0; i < BYOK_BTN_COUNT; i++) mask |= (1ULL << s_btn_gpios[i]);
    gpio_config_t io = {
        .pin_bit_mask = mask,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    // Initialize stable state from current pin levels so buttons held during boot don't trigger false presses
    int64_t t = now_ms();
    for (int i = 0; i < BYOK_BTN_COUNT; i++) {
        bool down = (gpio_get_level(s_btn_gpios[i]) == 0);
        s_st[i].stable = down;
        s_st[i].last_raw = down;
        s_st[i].change_ms = t;
        s_st[i].press_ms = t;
        s_st[i].suppress_release = down;
        s_st[i].long_fired = down;
    }
    s_q = xQueueCreate(24, sizeof(byok_btn_event_t));
    xTaskCreate(btn_task, "byok_btn", 2560, NULL, 6, NULL);
}

bool byok_buttons_poll(byok_btn_event_t *out, uint32_t timeout_ms) {
    if (!s_q || !out) return false;
    return xQueueReceive(s_q, out, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

bool byok_btn_is_down(byok_btn_id_t id) {
    if (id < 0 || id >= BYOK_BTN_COUNT) return false;
    return gpio_get_level(s_btn_gpios[id]) == 0;
}
