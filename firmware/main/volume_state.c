#include "volume_state.h"

#include <string.h>

bool nearic_volume_valid_change_id(const char *change_id)
{
    const size_t id_digits = NEARIC_VOLUME_CHANGE_ID_SIZE - 1;
    return change_id != NULL && strlen(change_id) == id_digits &&
           strspn(change_id, "0123456789abcdef") == id_digits;
}

bool nearic_volume_set(nearic_volume_state_t *state, uint8_t value)
{
    if (value > NEARIC_VOLUME_MAX || value == state->value) {
        return false;
    }
    state->value = value;
    state->dirty = !state->sent.active || value != state->sent.value;
    return true;
}

bool nearic_volume_begin(nearic_volume_state_t *state, const char *change_id)
{
    if (!state->dirty || state->sent.active || state->revision >= NEARIC_VOLUME_MAX_REVISION ||
        !nearic_volume_valid_change_id(change_id)) {
        return false;
    }
    state->sent.base_revision = state->revision;
    memcpy(state->sent.id, change_id, NEARIC_VOLUME_CHANGE_ID_SIZE);
    state->sent.value = state->value;
    state->sent.active = true;
    state->dirty = false;
    return true;
}

bool nearic_volume_reconcile(nearic_volume_state_t *state, const nearic_volume_snapshot_t *snapshot)
{
    if (snapshot->value > NEARIC_VOLUME_MAX || snapshot->revision > NEARIC_VOLUME_MAX_REVISION ||
        snapshot->revision <= state->revision) {
        return false;
    }
    bool retain_edit = false;
    if (state->sent.active) {
        if (memcmp(snapshot->change_id, state->sent.id, NEARIC_VOLUME_CHANGE_ID_SIZE) != 0) {
            return false;
        }
        if (snapshot->ack == NEARIC_VOLUME_APPLIED) {
            if (snapshot->revision != state->sent.base_revision + 1 || snapshot->value != state->sent.value) {
                return false;
            }
            retain_edit = state->dirty;
        } else if (snapshot->ack != NEARIC_VOLUME_SUPERSEDED) {
            return false;
        }
    } else if (snapshot->ack != NEARIC_VOLUME_NO_ACK) {
        return false;
    }
    state->revision = snapshot->revision;
    if (!retain_edit) {
        state->value = snapshot->value;
    }
    state->dirty = retain_edit;
    state->sent = (nearic_volume_change_t){0};
    return true;
}
