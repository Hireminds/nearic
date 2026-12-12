#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "esp_err.h"

/*
 * Deterministic host-test stubs for external Flash A/B wake-word slots
 * (0xE20000 and 0xE40000, 128 KiB each), NVS metadata persistence,
 * ESP-AFE feed/fetch frames, and WSS outbound capture.
 */

#define NEARIC_VOICE_STUB_SLOT_BYTES (128U * 1024U)
#define NEARIC_VOICE_STUB_SLOT_A_OFFSET 0xE20000U
#define NEARIC_VOICE_STUB_SLOT_B_OFFSET 0xE40000U

typedef struct {
    uint8_t slot_a[NEARIC_VOICE_STUB_SLOT_BYTES];
    uint8_t slot_b[NEARIC_VOICE_STUB_SLOT_BYTES];
    uint8_t nvs_blob[256];
    size_t nvs_blob_len;
    bool has_nvs_blob;
    uint32_t erase_calls;
    uint32_t write_calls;
    uint32_t read_calls;
} nearic_voice_hal_flash_stub_t;

static inline void nearic_voice_hal_flash_stub_init(nearic_voice_hal_flash_stub_t *s)
{
    memset(s->slot_a, 0xFF, sizeof(s->slot_a));
    memset(s->slot_b, 0xFF, sizeof(s->slot_b));
    memset(s->nvs_blob, 0, sizeof(s->nvs_blob));
    s->nvs_blob_len = 0;
    s->has_nvs_blob = false;
    s->erase_calls = 0;
    s->write_calls = 0;
    s->read_calls = 0;
}

static inline uint8_t *nearic_voice_hal_flash_slot_ptr(nearic_voice_hal_flash_stub_t *s, uint8_t slot_index)
{
    if (slot_index == 1) {
        return s->slot_a;
    }
    if (slot_index == 2) {
        return s->slot_b;
    }
    return NULL;
}
