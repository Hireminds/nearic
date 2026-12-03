#pragma once

#include "esp_err.h"
#include "provisioning.h"
#include "registration.h"
#include "join_progress.h"

typedef void (*nearic_wifi_setup_action_t)(bool cancel);

esp_err_t nearic_display_init(const char *version, nearic_wifi_setup_action_t action,
                              void (*renew_code)(void));
esp_err_t nearic_display_status(const char *status);
esp_err_t nearic_display_wifi(const nearic_setup_status_t *setup, bool online, bool configured, bool awaiting_ip);
esp_err_t nearic_display_registration(const nearic_registration_t *registration, const char *url,
                                      bool service_reachable, nearic_join_status_t join);
