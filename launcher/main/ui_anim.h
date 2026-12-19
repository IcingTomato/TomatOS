#pragma once

// Smooth OLED_UI-style Physics & Interpolation Engine for TomatOS (240x80 STN LCD)
// - Underdamped spring-damper (PID-like feel) for rounded selection capsule Y & width
// - Smooth exponential easing for inertial pixel-level list scrolling & submenu slide-in
// - Zero CPU / I2C load once settled!

#include <math.h>
#include <stdbool.h>

typedef struct {
    float val;
    float vel;
    float target;
} ui_spring_t;

typedef struct {
    float val;
    float target;
} ui_ease_t;

static inline void ui_spring_snap(ui_spring_t *s, float v) {
    s->val = v;
    s->vel = 0.0f;
    s->target = v;
}

static inline void ui_spring_set(ui_spring_t *s, float t) {
    s->target = t;
}

// Snappy, slightly underdamped spring (omega=28 rad/s, zeta=0.76 -> ~170ms settle, ~1-2px organic cushion)
static inline bool ui_spring_step(ui_spring_t *s, float dt, float omega, float zeta) {
    float err = s->target - s->val;
    if (fabsf(err) < 0.22f && fabsf(s->vel) < 2.0f) {
        s->val = s->target;
        s->vel = 0.0f;
        return false;
    }
    if (dt > 0.045f) dt = 0.045f;
    if (dt < 0.002f) dt = 0.002f;
    // Two semi-implicit Euler substeps for unconditional stability
    float h = dt * 0.5f;
    float k = omega * omega;
    float c = 2.0f * zeta * omega;
    for (int i = 0; i < 2; i++) {
        float acc = k * (s->target - s->val) - c * s->vel;
        s->vel += acc * h;
        s->val += s->vel * h;
    }
    if (fabsf(s->target - s->val) < 0.22f && fabsf(s->vel) < 2.0f) {
        s->val = s->target;
        s->vel = 0.0f;
        return false;
    }
    return true;
}

static inline void ui_ease_snap(ui_ease_t *e, float v) {
    e->val = v;
    e->target = v;
}

static inline void ui_ease_set(ui_ease_t *e, float t) {
    e->target = t;
}

static inline bool ui_ease_step(ui_ease_t *e, float dt, float speed) {
    float diff = e->target - e->val;
    if (fabsf(diff) < 0.22f) {
        e->val = e->target;
        return false;
    }
    if (dt > 0.045f) dt = 0.045f;
    if (dt < 0.002f) dt = 0.002f;
    float alpha = 1.0f - expf(-speed * dt);
    e->val += diff * alpha;
    if (fabsf(e->target - e->val) < 0.22f) {
        e->val = e->target;
        return false;
    }
    return true;
}

typedef struct {
    ui_spring_t cur_y;     // Selected pill Y in screen pixels
    ui_spring_t cur_w;     // Selected pill width in pixels (morphs to hug item label!)
    ui_ease_t   scroll_y;  // List vertical scroll offset in pixels (smooth sub-row!)
    ui_ease_t   slide_x;   // Submenu enter/back horizontal slide-in offset
    bool        inited;
} ui_list_anim_t;

static inline void ui_list_anim_reset(ui_list_anim_t *a) {
    a->inited = false;
}

static inline void ui_list_anim_enter(ui_list_anim_t *a, float start_slide_x) {
    a->inited = false;
    ui_ease_snap(&a->slide_x, start_slide_x);
    ui_ease_set(&a->slide_x, 0.0f);
}

static inline void ui_list_anim_target(ui_list_anim_t *a, float cur_y, float cur_w, float scroll_y) {
    if (!a->inited) {
        ui_spring_snap(&a->cur_y, cur_y);
        ui_spring_snap(&a->cur_w, cur_w);
        ui_ease_snap(&a->scroll_y, scroll_y);
        a->inited = true;
    } else {
        ui_spring_set(&a->cur_y, cur_y);
        ui_spring_set(&a->cur_w, cur_w);
        ui_ease_set(&a->scroll_y, scroll_y);
    }
}

static inline bool ui_list_anim_step(ui_list_anim_t *a, float dt) {
    if (!a->inited) return false;
    bool act = false;
    // Cursor Y: crisp snappy spring (small overshoot cushion); Width: slightly tighter spring
    act |= ui_spring_step(&a->cur_y, dt, 29.0f, 0.74f);
    act |= ui_spring_step(&a->cur_w, dt, 26.0f, 0.80f);
    // List scroll & horizontal slide: clean exponential ease-out (zero muddy bounce on STN!)
    act |= ui_ease_step(&a->scroll_y, dt, 18.0f);
    act |= ui_ease_step(&a->slide_x, dt, 22.0f);
    return act;
}

static inline int ui_roundi(float v) {
    return (v >= 0.0f) ? (int)(v + 0.5f) : (int)(v - 0.5f);
}
