#pragma once

#include <stdbool.h>

#include "lvgl.h"
#include "registration.h"

typedef void (*nearic_demo_wifi_cb_t)(void);

void nearic_demo_ui_create(lv_obj_t *home_panel, const char *version, nearic_demo_wifi_cb_t on_wifi_change);
void nearic_demo_ui_set_connection(nearic_registration_phase_t phase, bool service_reachable);
void nearic_demo_ui_hide_overlays(void);
