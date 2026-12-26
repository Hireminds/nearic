#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "voice_presence.h"
#include "voice_waiting_clips.h"

int main(void)
{
    nearic_presence_sm_t sm;
    nearic_presence_init(&sm);
    /* Synced defaults (voice.ready may override): 4000 ms follow-up window, 300 ms wait-cue delay. */
    assert(NEARIC_VOICE_FOLLOWUP_DEFAULT_MS == 4000U && NEARIC_VOICE_WAIT_CUE_DEFAULT_MS == 300U);
    assert(sm.follow_up_window_ms == 4000U && sm.wait_cue_delay_ms == 300U);

    /* 1. Initial offline state: 0 uplink allowed, otaLocked == false, hero == OFFLINE. */
    assert(sm.state == NEARIC_PRESENCE_OFFLINE);
    assert(!sm.ota_locked);
    assert(!nearic_presence_allow_uplink(&sm));
    assert(nearic_presence_to_hero_mode(&sm) == NEARIC_DEMO_MODE_OFFLINE);
    assert(!nearic_presence_on_wake_word(&sm, "turn-offline", 500));

    /* 2. WSS connects -> sleep: 0 uplink allowed (FR-001), otaLocked == false, hero == IDLE. */
    nearic_presence_set_wss_connected(&sm, true);
    assert(sm.state == NEARIC_PRESENCE_SLEEP);
    assert(!sm.ota_locked);
    assert(!nearic_presence_allow_uplink(&sm));
    assert(nearic_presence_to_hero_mode(&sm) == NEARIC_DEMO_MODE_IDLE);

    /* Reserved live_call mode is rejected in Iteration 1. */
    assert(!nearic_presence_set_activation_mode(&sm, NEARIC_VOICE_MODE_LIVE_CALL));

    /* 3. Wake word hit -> listen with 500 ms pre-roll, otaLocked == true, uplink enabled! */
    assert(nearic_presence_on_wake_word(&sm, "11111111-1111-4111-8111-111111111111", 500));
    assert(sm.state == NEARIC_PRESENCE_LISTEN);
    assert(sm.ota_locked);
    assert(nearic_presence_allow_uplink(&sm));
    assert(sm.turn.trigger_source == NEARIC_VOICE_TRIGGER_WAKE_WORD);
    assert(sm.turn.preroll_ms == 500);
    assert(nearic_presence_cue_listen(&sm, true));
    assert(nearic_presence_to_hero_mode(&sm) == NEARIC_DEMO_MODE_LISTEN);

    /* 4. Fast reply (< 700 ms): EOU at t=1000 ms, first downlink frame at t=1350 ms -> NO WaitingClip! */
    assert(nearic_presence_on_eou(&sm, 700, 1000));
    assert(sm.state == NEARIC_PRESENCE_WORK && sm.ota_locked);
    assert(nearic_presence_to_hero_mode(&sm) == NEARIC_DEMO_MODE_WORK);

    nearic_presence_tick_actions_t act = {0};
    nearic_presence_tick(&sm, 1340, &act);
    assert(!act.trigger_wait_cue);

    bool stop_wait = false;
    assert(nearic_presence_on_playback_audio_start(&sm, 7, &stop_wait));
    assert(!stop_wait);
    assert(sm.state == NEARIC_PRESENCE_SPEAK && sm.ota_locked);
    assert(nearic_presence_accept_downlink_frame(&sm, 7));
    assert(!nearic_presence_accept_downlink_frame(&sm, 6));

    /* 5. Audio ducking on short backchannel ("угу"): 280 permille for 450 ms, then restores 1000! */
    assert(nearic_presence_on_duck(&sm, 7, 280, 450, 1500));
    assert(sm.duck_gain_permille == 280);
    nearic_presence_tick(&sm, 1949, &act);
    assert(!act.restore_duck_gain && sm.duck_gain_permille == 280);
    nearic_presence_tick(&sm, 1950, &act);
    assert(act.restore_duck_gain && sm.duck_gain_permille == 1000);

    /* 6. Playback finishes -> follow_up window (4000 ms), preserves state_entered_ms, otaLocked stays true! */
    nearic_presence_update_played_ms(&sm, 3400);
    assert(nearic_presence_on_playback_finished(&sm, 7, 3420, 5000));
    assert(sm.state == NEARIC_PRESENCE_FOLLOW_UP);
    assert(sm.state_entered_ms == 5000);
    assert(sm.ota_locked);
    assert(!nearic_presence_allow_uplink(&sm));

    assert(!nearic_presence_cue_listen(&sm, false));
    /* Follow-up speech at t=6500 ms (within 4000 ms window) starts new turn WITHOUT wake word! */
    assert(nearic_presence_on_followup_speech(&sm, "22222222-2222-4222-8222-222222222222", 500));
    assert(sm.state == NEARIC_PRESENCE_LISTEN);
    assert(sm.turn.trigger_source == NEARIC_VOICE_TRIGGER_FOLLOW_UP);
    assert(!nearic_presence_cue_listen(&sm, false));
    assert(nearic_presence_cue_listen(&sm, true)); /* Explicit spotter hit inside the same window. */

    /* 7. Slow agent reasoning (>= 700 ms): WaitingClip fires at exact 700 ms, then preempts on audio! */
    assert(nearic_presence_on_eou(&sm, 700, 10000));
    nearic_presence_tick(&sm, 10699, &act);
    assert(!act.trigger_wait_cue);
    nearic_presence_tick(&sm, 10700, &act);
    assert(act.trigger_wait_cue);

    size_t clip_bytes = 0;
    uint8_t *pcm = nearic_waiting_clip_render_pcm("hmm_soft_01", &clip_bytes);
    assert(pcm != NULL && clip_bytes == (16000U * 420U / 1000U) * 2U);
    free(pcm);

    assert(nearic_presence_on_playback_audio_start(&sm, 8, &stop_wait));
    assert(stop_wait);

    /* 8. Substantive Barge-in during speak: captures exact playedMs + streamId 8 and enters listen! */
    nearic_presence_update_played_ms(&sm, 2140);
    assert(nearic_presence_on_barge_in(&sm, "33333333-3333-4333-8333-333333333333", 2160, 500));
    assert(sm.state == NEARIC_PRESENCE_LISTEN);
    assert(sm.turn.trigger_source == NEARIC_VOICE_TRIGGER_BARGE_IN);
    assert(nearic_presence_cue_listen(&sm, true));
    assert(sm.turn.interrupted_stream_id == 8);
    assert(sm.turn.interrupted_at_ms == 2160);
    /* Stale packets from old stream 8 must be rejected immediately! */
    assert(!nearic_presence_accept_downlink_frame(&sm, 8));

    /* 9. Complete turn -> 4000 ms follow_up expires in silence -> returns to sleep and unlocks OTA! */
    assert(nearic_presence_on_eou(&sm, NEARIC_VOICE_WAIT_CUE_DEFAULT_MS, 15000));
    assert(nearic_presence_on_playback_audio_start(&sm, 9, &stop_wait));
    assert(nearic_presence_on_playback_finished(&sm, 9, 1200, 17000));
    assert(sm.state == NEARIC_PRESENCE_FOLLOW_UP && sm.ota_locked && sm.state_entered_ms == 17000);
    assert(sm.follow_up_deadline_ms == 21000);
    nearic_presence_tick(&sm, 19999, &act); /* the former 3000 ms deadline no longer closes the window */
    assert(!act.entered_sleep && sm.state == NEARIC_PRESENCE_FOLLOW_UP);
    nearic_presence_tick(&sm, 20999, &act);
    assert(!act.entered_sleep && sm.state == NEARIC_PRESENCE_FOLLOW_UP);
    sm.followup_pending = 1;
    nearic_presence_tick(&sm, 21000, &act);
    assert(!act.entered_sleep && sm.state == NEARIC_PRESENCE_FOLLOW_UP);
    sm.followup_pending = 0;
    sm.followup_vad_streak = 3;
    nearic_presence_tick(&sm, 21020, &act);
    assert(!act.entered_sleep && sm.state == NEARIC_PRESENCE_FOLLOW_UP);
    sm.followup_vad_streak = 0;
    nearic_presence_tick(&sm, 21040, &act);
    assert(act.entered_sleep && act.follow_up_expired && sm.state == NEARIC_PRESENCE_SLEEP && !sm.ota_locked);

    /* 9b. Explicit VoiceBar Stop during follow_up closes cleanly to sleep without cancelling a turn or expiring later. */
    assert(nearic_presence_on_wake_word(&sm, "33333333-3333-4333-8333-333333333334", 500));
    assert(nearic_presence_on_eou(&sm, NEARIC_VOICE_WAIT_CUE_DEFAULT_MS, 21500));
    assert(nearic_presence_on_playback_audio_start(&sm, 10, &stop_wait));
    assert(nearic_presence_on_playback_finished(&sm, 10, 800, 22000));
    assert(sm.state == NEARIC_PRESENCE_FOLLOW_UP && sm.follow_up_deadline_ms == 26000 && sm.ota_locked);
    sm.followup_pending = 2;
    sm.followup_vad_streak = 4;
    sm.followup_gap_frames = 1;
    const uint32_t epoch_before_cancel = sm.detection_epoch;
    assert(!nearic_presence_cancel_turn(&sm));
    assert(sm.state == NEARIC_PRESENCE_SLEEP && sm.follow_up_deadline_ms == 0 && !sm.ota_locked);
    assert(sm.detection_epoch != epoch_before_cancel);
    assert(sm.followup_pending == 0 && sm.followup_vad_streak == 0 && sm.followup_gap_frames == 0);
    assert(sm.turn.outcome == NEARIC_TURN_OUTCOME_COMPLETED);
    nearic_presence_tick(&sm, 27000, &act);
    assert(!act.follow_up_expired && !act.entered_sleep && sm.state == NEARIC_PRESENCE_SLEEP);

    /* 10. Tap-to-Talk mode: tap starts listen, second tap finishes utterance into work, disconnect -> offline! */
    assert(nearic_presence_set_activation_mode(&sm, NEARIC_VOICE_MODE_TAP_TO_TALK));
    assert(!nearic_presence_on_wake_word(&sm, "ignored-in-tap-mode", 500));
    bool started = false, ended = false, stopped = false;
    nearic_presence_on_tap(&sm, "44444444-4444-4444-8444-444444444444", 200, 30000, &started, &ended, &stopped);
    assert(started && sm.state == NEARIC_PRESENCE_LISTEN && sm.turn.trigger_source == NEARIC_VOICE_TRIGGER_TAP_TO_TALK);
    assert(nearic_presence_cue_listen(&sm, false));
    nearic_presence_on_tap(&sm, NULL, 0, 31500, &started, &ended, &stopped);
    assert(ended && sm.state == NEARIC_PRESENCE_WORK);
    assert(!nearic_presence_cue_listen(&sm, false));

    /* 11. Non-final voice_progress playback (final=false) returns SPEAK -> WORK instead of closing the turn,
     * while system wait cues (playback_is_cue=true) keep hero mode in WORK throughout playback! */
    assert(nearic_presence_set_activation_mode(&sm, NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP));
    assert(nearic_presence_on_playback_audio_start_ex(&sm, 20, false, &stop_wait));
    nearic_presence_set_playback_cue(&sm, true);
    assert(sm.state == NEARIC_PRESENCE_SPEAK && sm.turn.playback_is_cue);
    assert(nearic_presence_to_hero_mode(&sm) == NEARIC_DEMO_MODE_WORK);
    assert(nearic_presence_on_playback_finished(&sm, 20, 400, 31800));
    assert(sm.state == NEARIC_PRESENCE_WORK && !sm.turn.playback_is_cue);
    assert(nearic_presence_on_playback_audio_start_ex(&sm, 21, false, &stop_wait));
    assert(sm.state == NEARIC_PRESENCE_SPEAK && !sm.turn.playback_is_final && !sm.turn.playback_is_cue);
    assert(nearic_presence_to_hero_mode(&sm) == NEARIC_DEMO_MODE_SPEAK);
    nearic_presence_sm_t tap_stop = sm;
    nearic_presence_on_tap(&tap_stop, NULL, 0, 32000, &started, &ended, &stopped);
    assert(stopped && !started && !nearic_presence_cue_listen(&tap_stop, false));
    assert(nearic_presence_on_playback_finished(&sm, 21, 900, 32500));
    assert(sm.state == NEARIC_PRESENCE_WORK && sm.ota_locked);
    assert(sm.turn.outcome == NEARIC_TURN_OUTCOME_IN_PROGRESS);

    /* 12. Mid-work wake word enters LISTEN with BARGE_IN trigger; VoiceBar cancel_turn returns cleanly to SLEEP! */
    assert(nearic_presence_on_midwork_wake(&sm, "55555555-5555-4555-8555-555555555555", 500));
    assert(sm.state == NEARIC_PRESENCE_LISTEN && sm.turn.trigger_source == NEARIC_VOICE_TRIGGER_BARGE_IN);
    assert(nearic_presence_cue_listen(&sm, true));
    assert(nearic_presence_cancel_turn(&sm));
    assert(sm.state == NEARIC_PRESENCE_SLEEP && !sm.ota_locked);

    /* 13. Long dictation is never cut at 45 s; only the emergency fuse ends it, and it delivers the speech
     * (LISTEN -> WORK like a finishing tap) instead of discarding it. */
    assert(nearic_presence_on_wake_word(&sm, "66666666-6666-4666-8666-666666666666", 500));
    nearic_presence_tick(&sm, 40000, &act);
    assert(!act.watchdog_timed_out && !act.listen_cap_reached && sm.state == NEARIC_PRESENCE_LISTEN);
    nearic_presence_tick(&sm, 40000 + 180000, &act);
    assert(!act.watchdog_timed_out && !act.listen_cap_reached && sm.state == NEARIC_PRESENCE_LISTEN);
    nearic_presence_tick(&sm, 40000 + NEARIC_VOICE_LISTEN_WATCHDOG_MS, &act);
    assert(act.listen_cap_reached && !act.watchdog_timed_out && !act.entered_sleep);
    assert(sm.state == NEARIC_PRESENCE_WORK && sm.ota_locked);
    /* The WORK fuse still recovers a turn whose answer never arrives. */
    nearic_presence_tick(&sm, 40000 + NEARIC_VOICE_LISTEN_WATCHDOG_MS + NEARIC_VOICE_WORK_WATCHDOG_MS + 1000, &act);
    assert(act.watchdog_timed_out && act.entered_sleep && sm.state == NEARIC_PRESENCE_SLEEP && !sm.ota_locked);

    /* Start one more turn and verify WSS disconnect transitions to OFFLINE and aborts turn. */
    assert(nearic_presence_on_wake_word(&sm, "77777777-7777-4777-8777-777777777777", 500));
    nearic_presence_set_wss_connected(&sm, false);
    assert(sm.state == NEARIC_PRESENCE_OFFLINE && !sm.ota_locked);
    assert(sm.turn.outcome == NEARIC_TURN_OUTCOME_OFFLINE_ABORTED);

    return 0;
}
