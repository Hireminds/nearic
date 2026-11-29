#include <assert.h>
#include <string.h>

#include "volume_state.h"

#define FIRST_CHANGE "00112233445566778899aabbccddeeff"
#define SECOND_CHANGE "f0112233445566778899aabbccddeeff"

static void test_lost_ack_with_a_later_local_change(void)
{
    nearic_volume_state_t state = {.value = NEARIC_VOLUME_DEFAULT};
    assert(nearic_volume_set(&state, 40));
    assert(nearic_volume_begin(&state, FIRST_CHANGE));
    assert(nearic_volume_set(&state, 50));
    assert(!nearic_volume_begin(&state, SECOND_CHANGE));
    assert(state.value == 50 && state.dirty);
    assert(state.sent.active && state.sent.value == 40 && state.sent.base_revision == 0);

    nearic_volume_snapshot_t snapshot = {
        .revision = 1, .value = 40, .ack = NEARIC_VOLUME_APPLIED, .change_id = SECOND_CHANGE,
    };
    assert(!nearic_volume_reconcile(&state, &snapshot));
    assert(state.sent.active);
    memcpy(snapshot.change_id, FIRST_CHANGE, sizeof(snapshot.change_id));
    assert(nearic_volume_reconcile(&state, &snapshot));
    assert(!state.sent.active && state.dirty && state.value == 50);
    assert(nearic_volume_begin(&state, SECOND_CHANGE));
    assert(state.sent.base_revision == 1 && state.sent.value == 50);
    assert(!nearic_volume_reconcile(&state, &snapshot));

    memcpy(snapshot.change_id, SECOND_CHANGE, sizeof(snapshot.change_id));
    snapshot.revision = 2;
    snapshot.value = 50;
    assert(nearic_volume_reconcile(&state, &snapshot));
    assert(!state.sent.active && !state.dirty && state.revision == 2 && state.value == 50);
}

static void test_owner_change_supersedes_older_local_input(void)
{
    nearic_volume_state_t state = {.revision = 2, .value = 55};
    assert(nearic_volume_set(&state, 25));
    assert(nearic_volume_begin(&state, FIRST_CHANGE));
    assert(nearic_volume_set(&state, 30));
    nearic_volume_snapshot_t snapshot = {
        .revision = 4, .value = 75, .ack = NEARIC_VOLUME_SUPERSEDED, .change_id = FIRST_CHANGE,
    };
    assert(nearic_volume_reconcile(&state, &snapshot));
    assert(!state.sent.active && !state.dirty && state.value == 75 && state.revision == 4);
    assert(!nearic_volume_reconcile(&state, &snapshot));
}

static void test_sync_before_sending_local_volume(void)
{
    nearic_volume_state_t state = {.value = NEARIC_VOLUME_DEFAULT};
    assert(!nearic_volume_set(&state, UINT8_MAX));
    assert(nearic_volume_set(&state, 0));
    assert(nearic_volume_set(&state, NEARIC_VOLUME_MAX));
    assert(!nearic_volume_begin(&state, "invalid"));
    nearic_volume_snapshot_t snapshot = {.revision = 0, .value = NEARIC_VOLUME_DEFAULT};
    assert(!nearic_volume_reconcile(&state, &snapshot));
    assert(state.dirty && state.value == NEARIC_VOLUME_MAX);
    snapshot.revision = 1;
    assert(nearic_volume_reconcile(&state, &snapshot));
    assert(state.revision == 1 && state.value == NEARIC_VOLUME_DEFAULT && !state.dirty);
}

int main(void)
{
    test_lost_ack_with_a_later_local_change();
    test_owner_change_supersedes_older_local_input();
    test_sync_before_sending_local_volume();
}
