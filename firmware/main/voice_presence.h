#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "demo_wire.h"
#include "voice_stream_wire.h"

#define NEARIC_VOICE_FOLLOWUP_MIN_MS 2000U
#define NEARIC_VOICE_FOLLOWUP_DEFAULT_MS 4000U
#define NEARIC_VOICE_FOLLOWUP_MAX_MS 10000U

#define NEARIC_VOICE_WAIT_CUE_MIN_MS 200U
#define NEARIC_VOICE_WAIT_CUE_DEFAULT_MS 300U
#define NEARIC_VOICE_WAIT_CUE_MAX_MS 1500U

/* Emergency fuses only: dictation ends on the speaker's own pause, and the agent may work for long.
 * Reaching the LISTEN fuse sends the captured speech instead of discarding it. */
#define NEARIC_VOICE_LISTEN_WATCHDOG_MS 600000U
#define NEARIC_VOICE_WORK_WATCHDOG_MS 1800000U

#define NEARIC_VOICE_DUCK_GAIN_MIN 200U
#define NEARIC_VOICE_DUCK_GAIN_DEFAULT 280U
#define NEARIC_VOICE_DUCK_GAIN_FULL 1000U

typedef enum {
    NEARIC_PRESENCE_SLEEP = 0,
    NEARIC_PRESENCE_LISTEN = 1,
    NEARIC_PRESENCE_WORK = 2,
    NEARIC_PRESENCE_SPEAK = 3,
    NEARIC_PRESENCE_FOLLOW_UP = 4,
    NEARIC_PRESENCE_OFFLINE = 5,
} nearic_presence_state_t;

typedef enum {
    NEARIC_TURN_OUTCOME_NONE = 0,
    NEARIC_TURN_OUTCOME_IN_PROGRESS = 1,
    NEARIC_TURN_OUTCOME_COMPLETED = 2,
    NEARIC_TURN_OUTCOME_BARGE_IN_INTERRUPTED = 3,
    NEARIC_TURN_OUTCOME_CANCELLED_BY_TAP = 4,
    NEARIC_TURN_OUTCOME_OFFLINE_ABORTED = 5,
} nearic_voice_turn_outcome_t;

/* Canonical VoiceTurnState from specs/003-voice-core/data-model.md */
typedef struct {
    char turn_id[37];
    uint16_t turn_slot;
    nearic_voice_trigger_t trigger_source;
    uint16_t preroll_ms;
    uint32_t tx_seq;
    uint32_t playback_stream_id;
    uint32_t played_ms;
    uint32_t interrupted_stream_id;
    uint32_t interrupted_at_ms;
    bool playback_is_final;
    bool playback_is_cue; /* System wait reaction: keeps hero in WORK and starts work_keys_loop on finish. */
    bool soft_barge; /* Promoted from background capture without an explicit wake. */
    nearic_voice_turn_outcome_t outcome;
} nearic_voice_turn_state_t;

/* Canonical PresenceStateMachine from specs/003-voice-core/data-model.md */
typedef struct {
    nearic_presence_state_t state;
    nearic_voice_activation_mode_t activation_mode;
    uint16_t follow_up_window_ms;
    uint16_t wait_cue_delay_ms;
    uint16_t duck_gain_permille;
    bool wss_connected;
    bool ota_locked;

    nearic_voice_turn_state_t turn;
    uint16_t next_turn_slot;
    uint64_t wait_cue_deadline_ms;
    bool wait_cue_armed;
    bool wait_cue_playing;
    uint64_t duck_restore_deadline_ms;
    uint64_t follow_up_deadline_ms;
    uint32_t detection_epoch;  /* Invalidates queued/in-flight decisions across transitions. */
    uint16_t followup_vad_streak;
    uint8_t followup_gap_frames;
    uint8_t followup_pending;  /* Frames captured inside the window, including one in flight. */
    uint64_t state_entered_ms;
    nearic_presence_state_t tracked_watchdog_state;
} nearic_presence_sm_t;

typedef struct {
    bool trigger_wait_cue;
    bool stop_wait_cue;
    bool entered_sleep;
    bool restore_duck_gain;
    bool watchdog_timed_out;
    bool listen_cap_reached;
    bool follow_up_expired; /* The window after a reply closed without speech. */
} nearic_presence_tick_actions_t;

void nearic_presence_init(nearic_presence_sm_t *sm);
void nearic_presence_enter(nearic_presence_sm_t *sm, nearic_presence_state_t state, uint64_t now_ms);

/* Configure runtime parameters within data-model.md validation bounds. */
bool nearic_presence_set_activation_mode(nearic_presence_sm_t *sm, nearic_voice_activation_mode_t mode);
void nearic_presence_set_follow_up_window(nearic_presence_sm_t *sm, uint16_t window_ms);
void nearic_presence_set_wait_cue_delay(nearic_presence_sm_t *sm, uint16_t delay_ms);

/* WSS link transitions: disconnect immediately moves to offline and clears otaLocked. */
void nearic_presence_set_wss_connected(nearic_presence_sm_t *sm, bool connected);

/* Privacy guard (FR-001): returns true ONLY when mic frames are allowed onto WSS. */
bool nearic_presence_allow_uplink(const nearic_presence_sm_t *sm);

/* Called only on a successful turn start. A follow-up can also be an explicit wake. */
bool nearic_presence_cue_listen(const nearic_presence_sm_t *sm, bool spotter_hit);

/* Wake word spotter hit in sleep -> enters listen with >= 500 ms pre-roll. */
bool nearic_presence_on_wake_word(nearic_presence_sm_t *sm,
                                  const char *turn_id,
                                  uint16_t preroll_ms);

/* Wake word spotter hit during work -> enters listen to steer/queue/interrupt busy agent. */
bool nearic_presence_on_midwork_wake(nearic_presence_sm_t *sm,
                                     const char *new_turn_id,
                                     uint16_t preroll_ms);

/* Voice speech onset during follow_up window (2-10 s, 3 s default) -> enters listen without repeating wake word. */
bool nearic_presence_on_followup_speech(nearic_presence_sm_t *sm,
                                        const char *turn_id,
                                        uint16_t preroll_ms);

/*
 * Tap-to-Talk gesture on the 3D hero screen:
 * - sleep / follow_up -> starts listen (out_started_turn = true)
 * - listen -> finishes user utterance into work (out_ended_audio = true)
 * - speak / work -> stops playback immediately into sleep (out_stopped_playback = true)
 */
void nearic_presence_on_tap(nearic_presence_sm_t *sm,
                            const char *new_turn_id,
                            uint16_t preroll_ms,
                            uint64_t now_ms,
                            bool *out_started_turn,
                            bool *out_ended_audio,
                            bool *out_stopped_playback);

/* Explicit VoiceBar stop button: cancels active listen/work/speak/follow_up turn into sleep. */
bool nearic_presence_cancel_turn(nearic_presence_sm_t *sm);

/* Semantic EOU from Nearic Service -> listen -> work + arms 700 ms WaitingClip timer. */
bool nearic_presence_on_eou(nearic_presence_sm_t *sm, uint16_t custom_wait_ms, uint64_t now_ms);

/* Empty/false-wake cancellation or server turn error -> returns cleanly to sleep. */
void nearic_presence_on_turn_cancelled(nearic_presence_sm_t *sm);

/* First downlink audio frame for playback_stream_id -> cancels WaitingClip and enters speak. */
bool nearic_presence_on_playback_audio_start(nearic_presence_sm_t *sm,
                                             uint32_t playback_stream_id,
                                             bool *out_stop_wait_cue);

bool nearic_presence_on_playback_audio_start_ex(nearic_presence_sm_t *sm,
                                                uint32_t playback_stream_id,
                                                bool is_final_playback,
                                                bool *out_stop_wait_cue);
void nearic_presence_set_playback_cue(nearic_presence_sm_t *sm, bool is_cue);

/* Update exact DAC-counted playedMs and check whether stream_id matches active playback. */
bool nearic_presence_accept_downlink_frame(nearic_presence_sm_t *sm, uint16_t frame_turn_slot);
void nearic_presence_update_played_ms(nearic_presence_sm_t *sm, uint32_t played_ms);

/* Soft audio ducking (e.g. 280 permille for 450 ms) on short backchannel ("угу", "ага"). */
bool nearic_presence_on_duck(nearic_presence_sm_t *sm,
                             uint32_t playback_stream_id,
                             uint16_t gain_permille,
                             uint16_t hold_ms,
                             uint64_t now_ms);

/*
 * Substantive Barge-in during speak (or work): records exact playedMs + interruptedStreamId,
 * restores duckGainPermille = 1000, and enters listen with 500 ms pre-roll.
 */
bool nearic_presence_on_barge_in(nearic_presence_sm_t *sm,
                                 const char *new_turn_id,
                                 uint32_t exact_played_ms,
                                 uint16_t preroll_ms);

/* Playback finished draining through ES8311 -> enters work (if non-final progress) or follow_up/sleep. */
bool nearic_presence_on_playback_finished(nearic_presence_sm_t *sm,
                                          uint32_t playback_stream_id,
                                          uint32_t final_played_ms,
                                          uint64_t now_ms);

/* Advance timers (700 ms wait cue, duck hold expiry, 7-10 s follow-up window, listen/work watchdogs). */
void nearic_presence_tick(nearic_presence_sm_t *sm,
                          uint64_t now_ms,
                          nearic_presence_tick_actions_t *out_actions);

/* Map live voice presence state onto 3D hero animation mode. */
nearic_demo_mode_t nearic_presence_to_hero_mode(const nearic_presence_sm_t *sm);

/* Global runtime hooks queried by service_runtime.c and demo_ui.c (weak/stubbable in host tests). */
typedef struct {
    const char *state;
    const char *stage;
    int32_t err_code;
    uint32_t free_internal_bytes;
} nearic_voice_init_status_t;

bool nearic_voice_core_available(void);
bool nearic_voice_spotter_available(void);
void nearic_voice_get_init_status(nearic_voice_init_status_t *out_status);
bool nearic_voice_presence_ota_locked(void);
