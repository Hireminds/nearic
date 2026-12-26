#include "voice_presence.h"

#include <string.h>

static void refresh_ota_lock(nearic_presence_sm_t *sm)
{
    sm->ota_locked = (sm->state != NEARIC_PRESENCE_SLEEP && sm->state != NEARIC_PRESENCE_OFFLINE);
    if (sm->tracked_watchdog_state != sm->state) {
        ++sm->detection_epoch;
        sm->followup_vad_streak = 0;
        sm->followup_gap_frames = 0;
        sm->followup_pending = 0;
        sm->tracked_watchdog_state = sm->state;
        sm->state_entered_ms = 0;
    }
}

void nearic_presence_enter(nearic_presence_sm_t *sm, nearic_presence_state_t state, uint64_t now_ms)
{
    sm->state = state;
    refresh_ota_lock(sm);
    sm->state_entered_ms = now_ms;
}

static void assign_turn_id(nearic_voice_turn_state_t *turn, const char *turn_id)
{
    memset(turn->turn_id, 0, sizeof(turn->turn_id));
    if (turn_id != NULL && turn_id[0] != '\0') {
        strncpy(turn->turn_id, turn_id, sizeof(turn->turn_id) - 1U);
    } else {
        strcpy(turn->turn_id, "00000000-0000-4000-8000-000000000001");
    }
}

static uint16_t alloc_turn_slot(nearic_presence_sm_t *sm)
{
    ++sm->next_turn_slot;
    if (sm->next_turn_slot == 0) {
        sm->next_turn_slot = 1;
    }
    return sm->next_turn_slot;
}

static void begin_turn(nearic_presence_sm_t *sm,
                       const char *turn_id,
                       nearic_voice_trigger_t trigger,
                       uint16_t preroll_ms,
                       uint32_t interrupted_stream_id,
                       uint32_t interrupted_at_ms)
{
    memset(&sm->turn, 0, sizeof(sm->turn));
    assign_turn_id(&sm->turn, turn_id);
    sm->turn.turn_slot = alloc_turn_slot(sm);
    sm->turn.trigger_source = trigger;
    sm->turn.preroll_ms = preroll_ms;
    sm->turn.tx_seq = 0;
    sm->turn.playback_stream_id = 0;
    sm->turn.played_ms = 0;
    sm->turn.interrupted_stream_id = interrupted_stream_id;
    sm->turn.interrupted_at_ms = interrupted_at_ms;
    sm->turn.playback_is_final = true;
    sm->turn.outcome = NEARIC_TURN_OUTCOME_IN_PROGRESS;

    sm->wait_cue_armed = false;
    sm->wait_cue_playing = false;
    sm->duck_gain_permille = NEARIC_VOICE_DUCK_GAIN_FULL;
    sm->duck_restore_deadline_ms = 0;
    sm->follow_up_deadline_ms = 0;
    sm->state = NEARIC_PRESENCE_LISTEN;
    sm->state_entered_ms = 0;
    refresh_ota_lock(sm);
}

void nearic_presence_init(nearic_presence_sm_t *sm)
{
    if (sm == NULL) {
        return;
    }
    memset(sm, 0, sizeof(*sm));
    sm->state = NEARIC_PRESENCE_OFFLINE;
    sm->tracked_watchdog_state = NEARIC_PRESENCE_OFFLINE;
    sm->activation_mode = NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP;
    sm->follow_up_window_ms = NEARIC_VOICE_FOLLOWUP_DEFAULT_MS;
    sm->wait_cue_delay_ms = NEARIC_VOICE_WAIT_CUE_DEFAULT_MS;
    sm->duck_gain_permille = NEARIC_VOICE_DUCK_GAIN_FULL;
    sm->wss_connected = false;
    sm->ota_locked = false;
}

bool nearic_presence_set_activation_mode(nearic_presence_sm_t *sm, nearic_voice_activation_mode_t mode)
{
    if (sm == NULL) {
        return false;
    }
    /* live_call is reserved in enum for Iteration 2; Iteration 1 activates spotter_followup and tap_to_talk. */
    if (mode == NEARIC_VOICE_MODE_LIVE_CALL) {
        return false;
    }
    if (sm->activation_mode != mode) ++sm->detection_epoch;
    sm->activation_mode = mode;
    if (mode == NEARIC_VOICE_MODE_TAP_TO_TALK && sm->state == NEARIC_PRESENCE_FOLLOW_UP) {
        sm->state = NEARIC_PRESENCE_SLEEP;
        sm->follow_up_deadline_ms = 0;
        refresh_ota_lock(sm);
    }
    return true;
}

void nearic_presence_set_follow_up_window(nearic_presence_sm_t *sm, uint16_t window_ms)
{
    if (sm == NULL) {
        return;
    }
    if (window_ms < NEARIC_VOICE_FOLLOWUP_MIN_MS) window_ms = NEARIC_VOICE_FOLLOWUP_MIN_MS;
    if (window_ms > NEARIC_VOICE_FOLLOWUP_MAX_MS) window_ms = NEARIC_VOICE_FOLLOWUP_MAX_MS;
    sm->follow_up_window_ms = window_ms;
}

void nearic_presence_set_wait_cue_delay(nearic_presence_sm_t *sm, uint16_t delay_ms)
{
    if (sm == NULL) {
        return;
    }
    if (delay_ms < NEARIC_VOICE_WAIT_CUE_MIN_MS) delay_ms = NEARIC_VOICE_WAIT_CUE_MIN_MS;
    if (delay_ms > NEARIC_VOICE_WAIT_CUE_MAX_MS) delay_ms = NEARIC_VOICE_WAIT_CUE_MAX_MS;
    sm->wait_cue_delay_ms = delay_ms;
}

void nearic_presence_set_wss_connected(nearic_presence_sm_t *sm, bool connected)
{
    if (sm == NULL) {
        return;
    }
    sm->wss_connected = connected;
    if (!connected) {
        if (sm->turn.outcome == NEARIC_TURN_OUTCOME_IN_PROGRESS) {
            sm->turn.outcome = NEARIC_TURN_OUTCOME_OFFLINE_ABORTED;
        }
        sm->wait_cue_armed = false;
        sm->wait_cue_playing = false;
        sm->duck_gain_permille = NEARIC_VOICE_DUCK_GAIN_FULL;
        sm->duck_restore_deadline_ms = 0;
        sm->follow_up_deadline_ms = 0;
        sm->state = NEARIC_PRESENCE_OFFLINE;
    } else if (sm->state == NEARIC_PRESENCE_OFFLINE) {
        sm->state = NEARIC_PRESENCE_SLEEP;
    }
    refresh_ota_lock(sm);
}

bool nearic_presence_allow_uplink(const nearic_presence_sm_t *sm)
{
    if (sm == NULL || !sm->wss_connected) {
        return false;
    }
    /* Zero uplink frames in sleep or offline (FR-001). */
    return sm->state == NEARIC_PRESENCE_LISTEN || sm->state == NEARIC_PRESENCE_SPEAK;
}

bool nearic_presence_cue_listen(const nearic_presence_sm_t *sm, bool spotter_hit)
{
    return sm != NULL && sm->state == NEARIC_PRESENCE_LISTEN &&
           (spotter_hit || sm->turn.trigger_source == NEARIC_VOICE_TRIGGER_TAP_TO_TALK);
}

bool nearic_presence_on_wake_word(nearic_presence_sm_t *sm,
                                  const char *turn_id,
                                  uint16_t preroll_ms)
{
    if (sm == NULL || !sm->wss_connected ||
        sm->activation_mode != NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP) {
        return false;
    }
    if (sm->state != NEARIC_PRESENCE_SLEEP && sm->state != NEARIC_PRESENCE_FOLLOW_UP) {
        return false;
    }
    begin_turn(sm, turn_id, NEARIC_VOICE_TRIGGER_WAKE_WORD, preroll_ms, 0, 0);
    return true;
}

bool nearic_presence_on_midwork_wake(nearic_presence_sm_t *sm,
                                     const char *new_turn_id,
                                     uint16_t preroll_ms)
{
    if (sm == NULL || !sm->wss_connected ||
        sm->activation_mode != NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP ||
        sm->state != NEARIC_PRESENCE_WORK) {
        return false;
    }
    begin_turn(sm, new_turn_id, NEARIC_VOICE_TRIGGER_BARGE_IN, preroll_ms, 0, 0);
    return true;
}

bool nearic_presence_on_followup_speech(nearic_presence_sm_t *sm,
                                        const char *turn_id,
                                        uint16_t preroll_ms)
{
    if (sm == NULL || !sm->wss_connected || sm->state != NEARIC_PRESENCE_FOLLOW_UP) {
        return false;
    }
    begin_turn(sm, turn_id, NEARIC_VOICE_TRIGGER_FOLLOW_UP, preroll_ms, 0, 0);
    return true;
}

void nearic_presence_on_tap(nearic_presence_sm_t *sm,
                            const char *new_turn_id,
                            uint16_t preroll_ms,
                            uint64_t now_ms,
                            bool *out_started_turn,
                            bool *out_ended_audio,
                            bool *out_stopped_playback)
{
    if (out_started_turn != NULL) *out_started_turn = false;
    if (out_ended_audio != NULL) *out_ended_audio = false;
    if (out_stopped_playback != NULL) *out_stopped_playback = false;
    if (sm == NULL || !sm->wss_connected) {
        return;
    }

    if (sm->state == NEARIC_PRESENCE_SLEEP || sm->state == NEARIC_PRESENCE_FOLLOW_UP) {
        begin_turn(sm, new_turn_id, NEARIC_VOICE_TRIGGER_TAP_TO_TALK, preroll_ms, 0, 0);
        if (out_started_turn != NULL) *out_started_turn = true;
        return;
    }

    if (sm->state == NEARIC_PRESENCE_LISTEN) {
        (void)nearic_presence_on_eou(sm, sm->wait_cue_delay_ms, now_ms);
        if (out_ended_audio != NULL) *out_ended_audio = true;
        return;
    }

    if (sm->state == NEARIC_PRESENCE_SPEAK || sm->state == NEARIC_PRESENCE_WORK) {
        sm->turn.outcome = NEARIC_TURN_OUTCOME_CANCELLED_BY_TAP;
        sm->turn.playback_stream_id = 0;
        sm->turn.playback_is_cue = false;
        sm->wait_cue_armed = false;
        sm->wait_cue_playing = false;
        sm->duck_gain_permille = NEARIC_VOICE_DUCK_GAIN_FULL;
        sm->duck_restore_deadline_ms = 0;
        sm->state = NEARIC_PRESENCE_SLEEP;
        refresh_ota_lock(sm);
        if (out_stopped_playback != NULL) *out_stopped_playback = true;
    }
}

bool nearic_presence_cancel_turn(nearic_presence_sm_t *sm)
{
    if (sm == NULL || !sm->wss_connected) {
        return false;
    }
    if (sm->state == NEARIC_PRESENCE_SLEEP || sm->state == NEARIC_PRESENCE_OFFLINE) {
        return false;
    }
    const bool had_turn = (sm->state == NEARIC_PRESENCE_LISTEN ||
                           sm->state == NEARIC_PRESENCE_WORK ||
                           sm->state == NEARIC_PRESENCE_SPEAK);
    if (had_turn) {
        sm->turn.outcome = NEARIC_TURN_OUTCOME_CANCELLED_BY_TAP;
    }
    sm->turn.playback_stream_id = 0;
    sm->turn.playback_is_cue = false;
    sm->wait_cue_armed = false;
    sm->wait_cue_playing = false;
    sm->duck_gain_permille = NEARIC_VOICE_DUCK_GAIN_FULL;
    sm->duck_restore_deadline_ms = 0;
    sm->follow_up_deadline_ms = 0;
    sm->state = NEARIC_PRESENCE_SLEEP;
    refresh_ota_lock(sm);
    return had_turn;
}

bool nearic_presence_on_eou(nearic_presence_sm_t *sm, uint16_t custom_wait_ms, uint64_t now_ms)
{
    if (sm == NULL || !sm->wss_connected || sm->state != NEARIC_PRESENCE_LISTEN) {
        return false;
    }
    if (custom_wait_ms >= NEARIC_VOICE_WAIT_CUE_MIN_MS && custom_wait_ms <= NEARIC_VOICE_WAIT_CUE_MAX_MS) {
        sm->wait_cue_delay_ms = custom_wait_ms;
    }
    sm->state = NEARIC_PRESENCE_WORK;
    sm->state_entered_ms = now_ms;
    sm->wait_cue_armed = true;
    sm->wait_cue_playing = false;
    sm->wait_cue_deadline_ms = now_ms + sm->wait_cue_delay_ms;
    refresh_ota_lock(sm);
    if (now_ms > 0) {
        sm->state_entered_ms = now_ms;
    }
    return true;
}

void nearic_presence_on_turn_cancelled(nearic_presence_sm_t *sm)
{
    if (sm == NULL || !sm->wss_connected) {
        return;
    }
    if (sm->state == NEARIC_PRESENCE_LISTEN ||
        sm->state == NEARIC_PRESENCE_WORK ||
        sm->state == NEARIC_PRESENCE_SPEAK) {
        sm->turn.playback_stream_id = 0;
        sm->wait_cue_armed = false;
        sm->wait_cue_playing = false;
        sm->duck_gain_permille = NEARIC_VOICE_DUCK_GAIN_FULL;
        sm->duck_restore_deadline_ms = 0;
        sm->state = NEARIC_PRESENCE_SLEEP;
        refresh_ota_lock(sm);
    }
}

bool nearic_presence_on_playback_audio_start_ex(nearic_presence_sm_t *sm,
                                                uint32_t playback_stream_id,
                                                bool is_final_playback,
                                                bool *out_stop_wait_cue)
{
    if (out_stop_wait_cue != NULL) {
        *out_stop_wait_cue = false;
    }
    if (sm == NULL || !sm->wss_connected || playback_stream_id == 0) {
        return false;
    }
    if (sm->wait_cue_playing && out_stop_wait_cue != NULL) {
        *out_stop_wait_cue = true;
    }
    sm->wait_cue_armed = false;
    sm->wait_cue_playing = false;
    if (sm->turn.playback_stream_id != playback_stream_id) {
        if (sm->state == NEARIC_PRESENCE_SPEAK) ++sm->detection_epoch;
        sm->turn.playback_stream_id = playback_stream_id;
        sm->turn.played_ms = 0;
    }
    sm->turn.playback_is_final = is_final_playback;
    sm->turn.playback_is_cue = false;
    sm->duck_gain_permille = NEARIC_VOICE_DUCK_GAIN_FULL;
    sm->duck_restore_deadline_ms = 0;
    sm->state = NEARIC_PRESENCE_SPEAK;
    refresh_ota_lock(sm);
    return true;
}

void nearic_presence_set_playback_cue(nearic_presence_sm_t *sm, bool is_cue)
{
    if (sm != NULL && sm->state == NEARIC_PRESENCE_SPEAK) {
        sm->turn.playback_is_cue = is_cue;
    }
}

bool nearic_presence_on_playback_audio_start(nearic_presence_sm_t *sm,
                                             uint32_t playback_stream_id,
                                             bool *out_stop_wait_cue)
{
    return nearic_presence_on_playback_audio_start_ex(sm, playback_stream_id, true, out_stop_wait_cue);
}

bool nearic_presence_accept_downlink_frame(nearic_presence_sm_t *sm, uint16_t frame_turn_slot)
{
    if (sm == NULL || !sm->wss_connected || sm->turn.playback_stream_id == 0) {
        return false;
    }
    if (sm->state != NEARIC_PRESENCE_SPEAK && sm->state != NEARIC_PRESENCE_WORK) {
        return false;
    }
    return (uint16_t)(sm->turn.playback_stream_id & 0xFFFFU) == frame_turn_slot;
}

void nearic_presence_update_played_ms(nearic_presence_sm_t *sm, uint32_t played_ms)
{
    if (sm == NULL || sm->state != NEARIC_PRESENCE_SPEAK) {
        return;
    }
    if (played_ms > 3600000U) {
        played_ms = 3600000U;
    }
    if (played_ms >= sm->turn.played_ms) {
        sm->turn.played_ms = played_ms;
    }
}

bool nearic_presence_on_duck(nearic_presence_sm_t *sm,
                             uint32_t playback_stream_id,
                             uint16_t gain_permille,
                             uint16_t hold_ms,
                             uint64_t now_ms)
{
    if (sm == NULL || sm->state != NEARIC_PRESENCE_SPEAK ||
        sm->turn.playback_stream_id != playback_stream_id) {
        return false;
    }
    if (gain_permille < NEARIC_VOICE_DUCK_GAIN_MIN) gain_permille = NEARIC_VOICE_DUCK_GAIN_MIN;
    if (gain_permille > NEARIC_VOICE_DUCK_GAIN_FULL) gain_permille = NEARIC_VOICE_DUCK_GAIN_FULL;
    if (hold_ms == 0) hold_ms = 450U;
    sm->duck_gain_permille = gain_permille;
    sm->duck_restore_deadline_ms = now_ms + hold_ms;
    return true;
}

bool nearic_presence_on_barge_in(nearic_presence_sm_t *sm,
                                 const char *new_turn_id,
                                 uint32_t exact_played_ms,
                                 uint16_t preroll_ms)
{
    if (sm == NULL || !sm->wss_connected) {
        return false;
    }
    if (sm->state != NEARIC_PRESENCE_SPEAK && sm->state != NEARIC_PRESENCE_WORK) {
        return false;
    }
    const uint32_t prev_stream = sm->turn.playback_stream_id;
    const uint32_t played = exact_played_ms > sm->turn.played_ms ? exact_played_ms : sm->turn.played_ms;
    sm->turn.outcome = NEARIC_TURN_OUTCOME_BARGE_IN_INTERRUPTED;
    begin_turn(sm, new_turn_id, NEARIC_VOICE_TRIGGER_BARGE_IN, preroll_ms, prev_stream, played);
    return true;
}

bool nearic_presence_on_playback_finished(nearic_presence_sm_t *sm,
                                          uint32_t playback_stream_id,
                                          uint32_t final_played_ms,
                                          uint64_t now_ms)
{
    if (sm == NULL || sm->state != NEARIC_PRESENCE_SPEAK ||
        sm->turn.playback_stream_id != playback_stream_id) {
        return false;
    }
    if (final_played_ms >= sm->turn.played_ms) {
        sm->turn.played_ms = final_played_ms;
    }
    const bool is_final = sm->turn.playback_is_final;
    sm->turn.playback_stream_id = 0;
    sm->turn.playback_is_cue = false;
    sm->duck_gain_permille = NEARIC_VOICE_DUCK_GAIN_FULL;
    sm->duck_restore_deadline_ms = 0;

    if (!is_final) {
        /* Intermediate voice_progress or queued acknowledgement finished -> return to WORK while agent continues! */
        sm->state = NEARIC_PRESENCE_WORK;
        refresh_ota_lock(sm);
        if (now_ms > 0) {
            sm->state_entered_ms = now_ms;
        }
        return true;
    }

    sm->turn.outcome = NEARIC_TURN_OUTCOME_COMPLETED;
    if (sm->activation_mode == NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP) {
        sm->state = NEARIC_PRESENCE_FOLLOW_UP;
        sm->follow_up_deadline_ms = now_ms + sm->follow_up_window_ms;
    } else {
        sm->state = NEARIC_PRESENCE_SLEEP;
        sm->follow_up_deadline_ms = 0;
    }
    refresh_ota_lock(sm);
    if (sm->state == NEARIC_PRESENCE_FOLLOW_UP && now_ms > 0) {
        sm->state_entered_ms = now_ms;
    }
    return true;
}

void nearic_presence_tick(nearic_presence_sm_t *sm,
                          uint64_t now_ms,
                          nearic_presence_tick_actions_t *out_actions)
{
    nearic_presence_tick_actions_t act = {0};
    if (sm == NULL) {
        if (out_actions != NULL) *out_actions = act;
        return;
    }

    if ((sm->state == NEARIC_PRESENCE_LISTEN || sm->state == NEARIC_PRESENCE_WORK) && now_ms > 0) {
        if (sm->state_entered_ms == 0) {
            sm->state_entered_ms = now_ms;
        } else {
            const uint64_t limit = (sm->state == NEARIC_PRESENCE_LISTEN)
                ? NEARIC_VOICE_LISTEN_WATCHDOG_MS
                : NEARIC_VOICE_WORK_WATCHDOG_MS;
            if (now_ms >= sm->state_entered_ms + limit) {
                if (sm->state == NEARIC_PRESENCE_LISTEN) {
                    /* Long dictation: finish the turn and deliver it like a tap on "done". */
                    (void)nearic_presence_on_eou(sm, sm->wait_cue_delay_ms, now_ms);
                    act.listen_cap_reached = true;
                    if (out_actions != NULL) *out_actions = act;
                    return;
                }
                sm->wait_cue_armed = false;
                sm->wait_cue_playing = false;
                sm->turn.playback_stream_id = 0;
                sm->turn.playback_is_cue = false;
                sm->state = NEARIC_PRESENCE_SLEEP;
                refresh_ota_lock(sm);
                act.watchdog_timed_out = true;
                act.entered_sleep = true;
                if (out_actions != NULL) *out_actions = act;
                return;
            }
        }
    }

    if (sm->state == NEARIC_PRESENCE_WORK && sm->wait_cue_armed &&
        !sm->wait_cue_playing && now_ms >= sm->wait_cue_deadline_ms) {
        sm->wait_cue_armed = false;
        sm->wait_cue_playing = true;
        act.trigger_wait_cue = true;
    }

    if (sm->state == NEARIC_PRESENCE_SPEAK && sm->duck_restore_deadline_ms > 0 &&
        now_ms >= sm->duck_restore_deadline_ms) {
        sm->duck_gain_permille = NEARIC_VOICE_DUCK_GAIN_FULL;
        sm->duck_restore_deadline_ms = 0;
        act.restore_duck_gain = true;
    }

    if (sm->state == NEARIC_PRESENCE_FOLLOW_UP && sm->follow_up_deadline_ms > 0 &&
        now_ms >= sm->follow_up_deadline_ms &&
        sm->followup_pending == 0 && sm->followup_vad_streak == 0) {
        sm->follow_up_deadline_ms = 0;
        sm->state = NEARIC_PRESENCE_SLEEP;
        refresh_ota_lock(sm);
        act.entered_sleep = true;
        act.follow_up_expired = true;
    }

    if (out_actions != NULL) {
        *out_actions = act;
    }
}

nearic_demo_mode_t nearic_presence_to_hero_mode(const nearic_presence_sm_t *sm)
{
    if (sm == NULL) {
        return NEARIC_DEMO_MODE_OFFLINE;
    }
    switch (sm->state) {
    case NEARIC_PRESENCE_LISTEN:
    case NEARIC_PRESENCE_FOLLOW_UP:
        return NEARIC_DEMO_MODE_LISTEN;
    case NEARIC_PRESENCE_WORK:
        return NEARIC_DEMO_MODE_WORK;
    case NEARIC_PRESENCE_SPEAK:
        return sm->turn.playback_is_cue ? NEARIC_DEMO_MODE_WORK : NEARIC_DEMO_MODE_SPEAK;
    case NEARIC_PRESENCE_OFFLINE:
        return NEARIC_DEMO_MODE_OFFLINE;
    case NEARIC_PRESENCE_SLEEP:
    default:
        return NEARIC_DEMO_MODE_IDLE;
    }
}
