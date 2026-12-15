#pragma once

#include "cJSON.h"
#include "demo_wire.h"
#include "hero_pack.h"
#include "registration.h"
#include "update_download.h"
#include "volume_state.h"

typedef struct {
    bool staged;
    size_t size;
    char version[32];
    uint8_t sha256[NEARIC_UPDATE_SHA256_SIZE];
} nearic_service_ota_t;

typedef struct {
    const char *word_id;
    const char *version;
    uint8_t sha256[NEARIC_UPDATE_SHA256_SIZE];
} nearic_active_wake_report_t;

typedef struct {
    const char *state;
    const char *stage;
    int32_t err_code;
    uint32_t free_internal_bytes;
} nearic_voice_sync_status_t;

typedef struct {
    const char *const *capabilities;
    int capability_count;
    const cJSON *operation_result;
    const char *renew_registration_code;
    const nearic_volume_change_t *volume_change;
    const nearic_demo_answer_t *demo_answer;
    const nearic_active_wake_report_t *active_wake_word;
    const nearic_hero_active_report_t *active_hero;
    const nearic_voice_sync_status_t *voice_init_status;
    uint32_t demo_revision;
    uint32_t demo_wait_ms;
    bool (*can_update)(void *context);
    void *context;
} nearic_service_sync_input_t;

typedef struct {
    cJSON *snapshot;
    nearic_registration_t registration;
    nearic_volume_snapshot_t volume;
    bool volume_available;
    nearic_demo_state_t demo_state;
    nearic_hero_desired_t desired_hero;
    int http_status;
    int file_status;
    esp_err_t ota_error;
    bool reboot_ready;
} nearic_service_sync_output_t;

// Use one owner for the endpoint, pending operation, HTTPS requests and staged image.
// On success the caller owns snapshot and decides how to present it and when to restart.
esp_err_t nearic_service_sync(nearic_service_ota_t *ota, const nearic_update_endpoint_t *endpoint,
                              const nearic_service_sync_input_t *input,
                              nearic_service_sync_output_t *output);
