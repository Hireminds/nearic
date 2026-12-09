#pragma once

#include "clock_sync.h"
#include "device_https.h"
#include "registration.h"

typedef struct {
    nearic_update_endpoint_t origin;
    nearic_clock_source_t clock;
    const char *registration_url;
} nearic_pilot_profile_t;

// The optional NEARIC_PILOT_PROFILE CMake input defines a static const
// nearic_pilot_profile_t named nearic_pilot_profile. It provides trust roots and
// addresses. The device's access token comes exclusively from local storage.
const nearic_pilot_profile_t *nearic_service_pilot_profile(void);

// Call once from app_main. The profile and all referenced data must stay valid.
esp_err_t nearic_service_runtime_start(const nearic_pilot_profile_t *profile);
void nearic_service_runtime_set_online(bool online);
// Reserve the link for local setup unless the verified OTA is being activated.
bool nearic_service_runtime_begin_setup(void);
// Return whether the current link has a successful service response.
bool nearic_service_runtime_get_registration(nearic_registration_t *registration, nearic_join_status_t *join);
void nearic_service_runtime_renew_code(void);
void nearic_service_runtime_wake(void);
