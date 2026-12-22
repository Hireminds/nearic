#pragma once

#include <stdbool.h>

#include "demo_wire.h"
#include "lvgl.h"

// Initialize PSRAM clip buffers and bind the RGB565 frame descriptor to img.
bool nearic_hero_player_init(lv_obj_t *img);

// Select the active 3D animation choreography for the current demo state.
void nearic_hero_player_set_state(nearic_demo_mode_t mode, bool audio_playing);

// Advance animation frames on schedule; call from an LVGL timer (~33-40 ms).
void nearic_hero_player_tick(void);

// Commit a staged hero pack on the LVGL thread while the hero stage is hidden.
void nearic_hero_player_commit_pending(void);
