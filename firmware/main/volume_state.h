#pragma once

#include <stdbool.h>
#include <stdint.h>

#define NEARIC_VOLUME_MAX_REVISION UINT64_C(9007199254740991)

enum {
    NEARIC_VOLUME_DEFAULT = 60,
    NEARIC_VOLUME_MAX = 100,
    NEARIC_VOLUME_CHANGE_ID_SIZE = 33,
};

typedef struct {
    uint64_t base_revision;
    char id[NEARIC_VOLUME_CHANGE_ID_SIZE];
    uint8_t value;
    bool active;
} nearic_volume_change_t;

typedef struct {
    uint64_t revision;
    uint8_t value;
    bool dirty;
    nearic_volume_change_t sent;
} nearic_volume_state_t;

typedef enum {
    NEARIC_VOLUME_NO_ACK,
    NEARIC_VOLUME_APPLIED,
    NEARIC_VOLUME_SUPERSEDED,
} nearic_volume_ack_t;

typedef struct {
    uint64_t revision;
    uint8_t value;
    nearic_volume_ack_t ack;
    char change_id[NEARIC_VOLUME_CHANGE_ID_SIZE];
} nearic_volume_snapshot_t;

bool nearic_volume_valid_change_id(const char *change_id);
bool nearic_volume_set(nearic_volume_state_t *state, uint8_t value);
bool nearic_volume_begin(nearic_volume_state_t *state, const char *change_id);
bool nearic_volume_reconcile(nearic_volume_state_t *state, const nearic_volume_snapshot_t *snapshot);
