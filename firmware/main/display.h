#pragma once

#include "esp_err.h"
#include "provisioning.h"

typedef void (*nearic_wifi_setup_action_t)(bool cancel);

esp_err_t nearic_display_init(const char *version, nearic_wifi_setup_action_t action);
esp_err_t nearic_display_status(const char *status);
esp_err_t nearic_display_wifi(const nearic_setup_status_t *setup, bool online, bool configured);
