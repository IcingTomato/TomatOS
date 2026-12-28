// TomatOS Paper Edition On-Device SD File Manager + Text Editor + Wireless Web/WebDAV UI
#pragma once

#include <stdbool.h>
#include "byok_bsp.h"

void file_mgr_open(void);
void file_mgr_close(void); // Frees PSRAM editor buffer if open (keeps web_files running if BG enabled)
bool file_mgr_anim_step(float dt);
void file_mgr_render(bool wifi, bool bt, int batt_pct, bool charging);

// Returns true to stay in File Manager, false to return to TomatOS Main Menu.
bool file_mgr_handle_btn(const byok_btn_event_t *bev);
bool file_mgr_handle_key(const byok_key_t *kev);
bool file_mgr_handle_touch(const m5p_touch_event_t *tev);
