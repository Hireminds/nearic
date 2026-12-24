#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t nearic_display_port_init(lv_display_t **out_disp);
bool nearic_display_port_lock(uint32_t timeout_ms);
void nearic_display_port_unlock(void);
esp_err_t nearic_display_port_backlight_on(void);

#ifdef __cplusplus
}
#endif
