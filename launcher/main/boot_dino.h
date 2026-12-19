// Authentic Chrome 404 T-Rex Dino boot animation for TomatOS (240x80 monochrome LCD)
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "byok_bsp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// 20x18 upper body of Chrome 404 T-Rex (MSB = bit 19 = left pixel)
static const uint32_t DINO_BODY[18] = {
    0x003FC, // ..........########..
    0x007FE, // .........##########.
    0x006FE, // .........##.#######. (white eye)
    0x007FE, // .........##########.
    0x007FE, // .........##########.
    0x007C0, // .........#####...... (jaw)
    0x007FC, // .........#########..
    0x00FC0, // ........######......
    0x81FC0, // #......#######......
    0x83FE0, // #.....#########.....
    0xC7FF0, // ##...###########.... (tiny arm)
    0xE7FD0, // ###..#########.#....
    0xFFFC0, // ##############......
    0xFFFC0, // ##############......
    0x7FF80, // .############.......
    0x3FF00, // ..##########........
    0x1FE00, // ...########.........
    0x0FC00, // ....######..........
};

// 3 leg frames (20x4): [0]=jump, [1]=run stride A, [2]=run stride B
static const uint32_t DINO_LEGS[3][4] = {
    {0x0CC00, 0x0CC00, 0x08800, 0x0CC00}, // jump (both legs)
    {0x0CC00, 0x08600, 0x08000, 0x0C000}, // run A
    {0x0CC00, 0x06400, 0x00400, 0x00600}, // run B
};

// Cactus 1: small saguaro (8x14)
static const uint16_t CACTUS_SMALL[14] = {
    0x18, 0x18, 0x98, 0x99, 0x99, 0xF9, 0x79, 0x1F, 0x1E, 0x18, 0x18, 0x18, 0x18, 0x18
};

// Cactus 2: tall saguaro (10x18)
static const uint16_t CACTUS_TALL[18] = {
    0x030, 0x030, 0x033, 0x333, 0x333, 0x333, 0x33F, 0x3F6, 0x1F6,
    0x030, 0x030, 0x030, 0x030, 0x030, 0x030, 0x030, 0x030, 0x030
};

// Cactus 3: double saguaro cluster (15x14)
static const uint16_t CACTUS_DOUBLE[14] = {
    0x0C0C, 0x0C0C, 0x4C0D, 0x4CAD, 0x4CAD, 0x7CBF, 0x3CBE,
    0x0F8C, 0x0F0C, 0x0C0C, 0x0C0C, 0x0C0C, 0x0C0C, 0x0C0C
};

// Minimalist Chrome 404 cloud (18x6)
static const uint32_t DINO_CLOUD[6] = {
    0x00F80, // ......#####.......
    0x03060, // ....##.....##.....
    0x0C01C, // ..##.........###..
    0x10002, // .#..............#.
    0x20001, // #................#
    0x3FFFF, // ##################
};

static inline void dino_draw_u32(int x, int y, int w, int h, const uint32_t *rows) {
    for (int r = 0; r < h; r++) {
        uint32_t bits = rows[r];
        for (int c = 0; c < w; c++) {
            if ((bits >> (w - 1 - c)) & 1u) {
                byok_gfx_pixel(x + c, y + r, true);
            }
        }
    }
}

static inline void dino_draw_u16(int x, int y, int w, int h, const uint16_t *rows) {
    for (int r = 0; r < h; r++) {
        uint16_t bits = rows[r];
        for (int c = 0; c < w; c++) {
            if ((bits >> (w - 1 - c)) & 1u) {
                byok_gfx_pixel(x + c, y + r, true);
            }
        }
    }
}

static void play_dino_boot_animation(void) {
    const int GROUND_Y = 68;
    static const struct {
        int x, w, h, peak, half_span;
        const uint16_t *art;
    } obs[3] = {
        { 64,  8, 14, 24, 26, CACTUS_SMALL  },
        {126, 10, 18, 29, 27, CACTUS_TALL   },
        {188, 15, 14, 26, 30, CACTUS_DOUBLE },
    };
    static const int pebbles[8][3] = {
        {12, 72, 5}, {38, 74, 2}, {75, 71, 7}, {108, 75, 3},
        {145, 72, 6}, {172, 74, 2}, {210, 71, 5}, {231, 74, 3},
    };

    int step = 0;
    for (int dino_x = -18; dino_x <= BYOK_LCD_W + 4; dino_x += 6, step++) {
        int64_t t0 = esp_timer_get_time();

        byok_gfx_clear(true);

        // Minimalist Chrome 404 sky with 2 tiny clouds (no text!)
        dino_draw_u32(28, 12, 18, 6, DINO_CLOUD);
        dino_draw_u32(158, 8, 18, 6, DINO_CLOUD);

        // Ground horizon & desert pebbles
        byok_gfx_hline(0, GROUND_Y, BYOK_LCD_W, true);
        for (int i = 0; i < 8; i++) {
            byok_gfx_hline(pebbles[i][0], pebbles[i][1], pebbles[i][2], true);
        }

        // Draw 3 cacti
        for (int i = 0; i < 3; i++) {
            dino_draw_u16(obs[i].x, GROUND_Y - obs[i].h, obs[i].w, obs[i].h, obs[i].art);
        }

        // Smooth parabolic jump over each cactus
        int dino_cx = dino_x + 10;
        int jump_y = 0;
        for (int i = 0; i < 3; i++) {
            int obs_cx = obs[i].x + obs[i].w / 2;
            int dist = dino_cx - obs_cx;
            if (dist < 0) dist = -dist;
            if (dist < obs[i].half_span) {
                int hs = obs[i].half_span;
                int jy = (obs[i].peak * (hs * hs - dist * dist) + (hs * hs) / 2) / (hs * hs);
                if (jy > jump_y) jump_y = jy;
            }
        }

        int leg_frame = (jump_y > 0) ? 0 : (1 + (step & 1));
        int dino_top = GROUND_Y - 22 - jump_y;
        dino_draw_u32(dino_x, dino_top, 20, 18, DINO_BODY);
        dino_draw_u32(dino_x, dino_top + 18, 20, 4, DINO_LEGS[leg_frame]);

        byok_lcd_flush();

        // Allow skipping by pressing EXECUTE or POWER if desired
        byok_btn_event_t bev;
        if (byok_buttons_poll(&bev, 0) &&
            bev.kind == BYOK_BTN_EVT_PRESS &&
            (bev.id == BYOK_BTN_EXECUTE || bev.id == BYOK_BTN_POWER)) {
            break;
        }

        // Pace smoothly at ~18 FPS (55ms/frame) so jump arcs look crisp on FSTN glass
        int64_t elapsed_ms = (esp_timer_get_time() - t0) / 1000LL;
        if (elapsed_ms < 55) {
            vTaskDelay(pdMS_TO_TICKS((uint32_t)(55 - elapsed_ms)));
        }
    }
}
