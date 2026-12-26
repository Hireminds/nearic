#include <assert.h>

#include "voice_audio.h"
#include "voice_tx_stats.h"

static void test_box_dma(void)
{
    unsigned silent_blocks = 0;
    bool proven = false;
    int16_t sw[] = {-201, 0};
    int16_t mr[4];
    for (unsigned block = 1; block <= 6; ++block) {
        int16_t rx[] = {32, 1000, 8000, -1500, -32, -1000, 8000, 1500};
        nearic_signal_energy_t raw[4] = {0};
        nearic_prepare_afe_block(rx, sw, mr, 2, false, &proven, &silent_blocks, raw);
        assert(raw[0].peak == 32 && nearic_signal_rms(raw[0], 2) == 32);
        assert(raw[1].peak == 1000 && raw[2].peak == 8000 && raw[3].peak == 1500);
        assert(rx[0] == (block < 5 ? 32 : -201));
        assert(rx[4] == (block < 5 ? -32 : 0));
        assert(rx[2] == 8000 && rx[3] == -1500);
        assert(mr[0] == 1000 && mr[1] == rx[0] && mr[2] == -1000 && mr[3] == rx[4]);
    }
    assert(!proven);
    int16_t rx[] = {0, 40, 0, 10, -33, 11, 0, INT16_MIN};
    nearic_signal_energy_t raw[4] = {0};
    nearic_prepare_afe_block(rx, sw, NULL, 2, false, &proven, &silent_blocks, raw);
    assert(silent_blocks == 0 && rx[4] == -33 && raw[3].peak == 32768);
    assert(proven); /* MIC3 above 32 while the local reference exceeds 200. */
    assert(nearic_signal_rms(raw[0], 0) == 0);
    assert(nearic_signal_rms(raw[0], 2) == 23);

    silent_blocks = 4;
    sw[0] = 200;
    rx[4] = 0;
    nearic_signal_energy_t quiet[4] = {0};
    nearic_prepare_afe_block(rx, sw, NULL, 2, false, &proven, &silent_blocks, quiet);
    assert(silent_blocks == 0 && rx[0] == 0);

    /* A short earcon can end before the ordinary five-block missing-MIC3 threshold. */
    bool fresh = false;
    sw[0] = -3500;
    nearic_signal_energy_t missing[4] = {0};
    nearic_prepare_afe_block(rx, sw, mr, 2, true, &fresh, &silent_blocks, missing);
    assert(rx[0] == sw[0] && mr[1] == sw[0] && missing[0].peak == 0 && !fresh);
    assert(mr[0] == 40 && mr[2] == 11);
    rx[0] = 1200;
    nearic_signal_energy_t hardware[4] = {0};
    nearic_prepare_afe_block(rx, sw, mr, 2, true, &fresh, &silent_blocks, hardware);
    assert(rx[0] == 1200 && mr[1] == 1200 && silent_blocks == 0 && fresh);
    /* Once MIC3 has carried playback, a lagging silent edge block is never swapped. */
    rx[0] = 0;
    nearic_signal_energy_t edge[4] = {0};
    nearic_prepare_afe_block(rx, sw, mr, 2, true, &fresh, &silent_blocks, edge);
    assert(rx[0] == 0 && mr[1] == 0 && silent_blocks == 1);
    /* The delayed onset arrives once, on MIC3, even with a different local sample. */
    rx[0] = -3500;
    sw[0] = 900;
    nearic_signal_energy_t delayed[4] = {0};
    nearic_prepare_afe_block(rx, sw, mr, 2, true, &fresh, &silent_blocks, delayed);
    assert(mr[1] == -3500 && silent_blocks == 0);
    /* A sustained hardware dropout still uses the ordinary five-block fallback. */
    for (unsigned block = 1; block <= 5; ++block) {
        rx[0] = 0;
        nearic_signal_energy_t dropout[4] = {0};
        nearic_prepare_afe_block(rx, sw, NULL, 2, true, &fresh, &silent_blocks, dropout);
        assert(rx[0] == (block < 5 ? 0 : 900));
    }
    /* Dead/occluded primary MIC1 (peak <= 16) fails over cleanly to MIC2 (peak > 64) without averaging. */
    int16_t dead_mic1[] = {100, 4, 0, 720, -100, -12, 0, -680};
    nearic_signal_energy_t failover_raw[4] = {0};
    nearic_prepare_afe_block(dead_mic1, sw, mr, 2, false, &fresh, &silent_blocks, failover_raw);
    assert(failover_raw[1].peak == 12 && failover_raw[3].peak == 720);
    assert(dead_mic1[1] == 720 && dead_mic1[5] == -680 && mr[0] == 720 && mr[2] == -680);
}

static void expect_zero_interval(nearic_mic_recovery_t *state, bool hw_muted, unsigned blocks)
{
    const nearic_signal_energy_t zeros[4] = {0};
    for (unsigned i = 1; i <= blocks; ++i) {
        assert(nearic_mic_recovery_step(state, hw_muted, zeros) == (i == blocks));
    }
}

static void test_mic_recovery(void)
{
    nearic_signal_energy_t raw[4] = {0};
    nearic_mic_recovery_t state = {0};

    /* Steady muted zeros probe gently with exponential backoff up to ~10 s. */
    expect_zero_interval(&state, true, 25);
    expect_zero_interval(&state, true, 32);
    expect_zero_interval(&state, true, 64);
    expect_zero_interval(&state, true, 128);
    expect_zero_interval(&state, true, 312);

    /* Unmute GPIO edge (true -> false) resets backoff and fires after 2 settle blocks. */
    assert(!nearic_mic_recovery_step(&state, false, raw));
    assert(!nearic_mic_recovery_step(&state, false, raw));
    assert(nearic_mic_recovery_step(&state, false, raw));
    expect_zero_interval(&state, false, 25);
    expect_zero_interval(&state, false, 32);
    expect_zero_interval(&state, false, 64);
    expect_zero_interval(&state, false, 128);
    expect_zero_interval(&state, false, 312);
    expect_zero_interval(&state, false, 312);

    /* Opposite GPIO edge (false -> true, inverted-polarity safety) also schedules 2-block settle. */
    assert(!nearic_mic_recovery_step(&state, true, raw));
    assert(!nearic_mic_recovery_step(&state, true, raw));
    assert(nearic_mic_recovery_step(&state, true, raw));

    /* Even one LSB on any raw slot resets both the streak and the retry interval. */
    state = (nearic_mic_recovery_t){0};
    for (unsigned channel = 0; channel < 4; ++channel) {
        for (unsigned i = 0; i < 24; ++i) assert(!nearic_mic_recovery_step(&state, false, raw));
        raw[channel].peak = 1;
        assert(!nearic_mic_recovery_step(&state, false, raw));
        raw[channel].peak = 0;
        expect_zero_interval(&state, false, 25);
        expect_zero_interval(&state, false, 32);
    }

    /* Rapid double toggle restarts the two-block supply settle window. */
    assert(!nearic_mic_recovery_step(&state, true, raw));
    assert(!nearic_mic_recovery_step(&state, true, raw)); /* 1 block left */
    assert(!nearic_mic_recovery_step(&state, false, raw)); /* edge resets settle to 2 */
    raw[1].peak = 10;
    assert(!nearic_mic_recovery_step(&state, false, raw));
    assert(nearic_mic_recovery_step(&state, false, raw));
    assert(!nearic_mic_recovery_step(&state, false, raw));

    /* Deferred boot init triggers recovery after 2 initial settle blocks. */
    raw[1].peak = 0;
    state = (nearic_mic_recovery_t){.settle_blocks = 2};
    assert(!nearic_mic_recovery_step(&state, false, raw));
    assert(nearic_mic_recovery_step(&state, false, raw));
    expect_zero_interval(&state, false, 25);
}

static void test_playback(void)
{
    assert(VOICE_STREAM_PREBUFFER_BYTES == 15 * 640);
    assert(VOICE_STREAM_REBUFFER_BYTES == 20 * 640);
    assert(nearic_voice_can_resume(false, 640, false));
    assert(!nearic_voice_can_resume(true, 640, false));
    assert(!nearic_voice_can_resume(true, 12799, false));
    assert(nearic_voice_can_resume(true, 12800, false));
    assert(nearic_voice_can_resume(true, 640, true));
}

static void test_followup_echo_holdoff(void)
{
    uint16_t streak = 2;
    for (unsigned ms = 0; ms < 500; ms += 20) {
        streak = nearic_voice_followup_vad_streak(streak, true, ms);
        assert(streak == 0);
    }
    assert(nearic_voice_followup_vad_streak(2, true, 499) == 0);
    streak = nearic_voice_followup_vad_streak(streak, true, 500);
    assert(streak == 1);
    streak = nearic_voice_followup_vad_streak(streak, true, 520);
    assert(streak == 2);
    assert(nearic_voice_followup_vad_streak(streak, true, 540) == 3);
    assert(nearic_voice_followup_vad_streak(streak, false, 540) == 0);

    /* 200 ms human-voice gate rejects Mute, echo holdoff, post-playback VAD hangover on quiet air,
     * and 60 ms mouse/key clicks while bridging a single 20 ms consonant dip. */
    int16_t quiet[320] = {0};
    int16_t voiced[320];
    for (size_t i = 0; i < 320U; ++i) voiced[i] = (i & 1U) ? 180 : -180;
    assert(!nearic_pcm320_rms_ge(quiet, VOICE_FOLLOWUP_MIN_PCM_RMS));
    assert(nearic_pcm320_rms_ge(voiced, VOICE_FOLLOWUP_MIN_PCM_RMS));

    uint8_t grace = 0;
    streak = 0;
    /*VAD hangover without voice energy stays at 0 even past 500 ms. */
    for (unsigned ms = 500; ms <= 700; ms += 20) {
        streak = nearic_voice_followup_speech_step(streak, &grace, true, false, false, ms);
        assert(streak == 0);
    }
    /* A brief transient followed by more than 60 ms of silence expires. */
    for (unsigned f = 0; f < 3; ++f) {
        streak = nearic_voice_followup_speech_step(streak, &grace, true, true, false, 600 + f * 20);
    }
    for (unsigned f = 0; f < 3; ++f) {
        streak = nearic_voice_followup_speech_step(streak, &grace, false, false, false, 660 + f * 20);
        assert(streak == 3 && grace == f + 1);
    }
    streak = nearic_voice_followup_speech_step(streak, &grace, false, false, false, 720);
    assert(!streak && !grace);

    /* Each voiced frame resets the gap. Neither missing VAD nor missing energy counts as voice. */
    for (unsigned f = 0; f < VOICE_FOLLOWUP_SPEECH_FRAMES; ++f) {
        if (f == 4 || f == 8) {
            for (unsigned d = 0; d < 3; ++d) {
                streak = nearic_voice_followup_speech_step(streak, &grace, f == 4, f == 8, false, 800);
                assert(streak == f && grace == d + 1);
            }
        }
        streak = nearic_voice_followup_speech_step(streak, &grace, true, true, false, 800 + f * 20);
        assert(streak == f + 1 && !grace);
    }
    /* Hardware Mute immediately zeroes streak. */
    assert(nearic_voice_followup_speech_step(streak, &grace, true, true, true, 950) == 0 && !grace);
}

static void test_ambient_floor(void)
{
    nearic_voice_ambient_floor_t floor;
    nearic_voice_ambient_floor_reset(&floor);

    /* Only quiet-speaker frames build a bucket. A single low sample wins over peaks. */
    for (unsigned i = 0; i < 24; ++i) {
        assert(nearic_voice_ambient_floor_step(&floor, i == 7 ? 60 : 1100, false, false) == 0);
    }
    for (unsigned i = 0; i < 100; ++i) {
        assert(nearic_voice_ambient_floor_step(&floor, 900, true, false) == 0);
    }
    assert(nearic_voice_ambient_floor_step(&floor, 1100, false, false) == 60);
    for (unsigned i = 0; i < 100; ++i) {
        assert(nearic_voice_ambient_floor_step(&floor, 900, true, false) == 60);
    }

    /* The fifth completed bucket evicts the first. A quieter room recovers in 160 ms. */
    for (unsigned i = 1; i <= 100; ++i) {
        assert(nearic_voice_ambient_floor_step(&floor, 1100, false, false) == (i < 100 ? 60 : 1100));
    }
    for (unsigned i = 1; i <= 8; ++i) {
        assert(nearic_voice_ambient_floor_step(&floor, 60, false, false) == (i < 8 ? 1100 : 60));
    }
    assert(nearic_voice_ambient_floor_step(&floor, 40, true, false) == 40);
    assert(nearic_voice_ambient_floor_step(&floor, 900, true, false) == 40);
    for (unsigned i = 0; i < 4; ++i) assert(floor.buckets[i] == 40);

    /* Mute forgets both partial and completed buckets. */
    assert(nearic_voice_ambient_floor_step(&floor, 0, true, true) == 0);
    for (unsigned i = 1; i <= 25; ++i) {
        assert(nearic_voice_ambient_floor_step(&floor, UINT16_MAX, false, false) == (i < 25 ? 0 : 4000));
    }
    assert(nearic_voice_ambient_floor_step(&floor, 0, true, false) == 0);
}

static void expect_barge_threshold(uint16_t ambient, uint16_t ref, uint16_t threshold, unsigned frames)
{
    uint16_t streak = 0;
    bool grace = false;
    for (unsigned i = 0; i < frames; ++i) {
        assert(!nearic_voice_soft_barge_step_ambient(&streak, &grace, true, true, false,
                                                     threshold - 1U, ref, false, ambient));
        assert(streak == 0);
    }
    for (unsigned i = 1; i <= frames; ++i) {
        assert(nearic_voice_soft_barge_step_ambient(&streak, &grace, true, true, false,
                                                    threshold, ref, false, ambient) == (i == frames));
    }
}

static void test_ambient_thresholds(void)
{
    nearic_voice_ambient_floor_t floor = {0};
    uint16_t ambient = 0;
    for (unsigned i = 0; i < 25; ++i) {
        ambient = nearic_voice_ambient_floor_step(&floor, i % 2 ? 40 : 80, false, false);
    }
    assert(ambient == 40 && nearic_voice_followup_min_rms(ambient) == 110);
    expect_barge_threshold(ambient, 219, 220, 8);
    expect_barge_threshold(ambient, 220, 260, 9);

    assert(nearic_voice_followup_min_rms(0) == 110);
    assert(nearic_voice_followup_min_rms(60) == 110);
    assert(nearic_voice_followup_min_rms(67) == 110);
    assert(nearic_voice_followup_min_rms(68) == 112);
    assert(nearic_voice_followup_min_rms(80) == 132);
    assert(nearic_voice_followup_min_rms(1100) == 1815);
    assert(nearic_voice_followup_min_rms(4000) == 4000);
    assert(nearic_voice_followup_min_rms(UINT16_MAX) == 4000);
    expect_barge_threshold(80, 219, 220, 8);
    expect_barge_threshold(80, 220, 260, 9);
    expect_barge_threshold(80, 3600, 360, 9); /* Speaker ratio wins over 260 floor above ref_rms=2600. */
    expect_barge_threshold(1100, 0, 1925, 8);
    expect_barge_threshold(1100, 1500, 1925, 9);
    expect_barge_threshold(1100, 3600, 1925, 9); /* Ambient floor wins over 10% speaker ratio in noisy rooms. */
    expect_barge_threshold(1100, 20000, 2000, 9); /* Speaker ratio wins when 10% ref exceeds ambient floor. */
    expect_barge_threshold(4000, 0, 7000, 8);
}

static void test_soft_barge_double_talk(void)
{
    int16_t frame[320];
    for (size_t i = 0; i < 320U; ++i) frame[i] = (i & 1U) ? 1135 : -1135;
    assert(nearic_pcm320_rms(frame) == 1135);
    assert(nearic_pcm320_rms(NULL) == 0);

    uint16_t streak = 0;
    bool grace = false;

    /* Pure BOX-3B RMNN/SR loudspeaker echo residue during TTS (ref_rms = 3631, clean_rms = 250 -> 6.9% < 10%,
     * or ref_rms = 2200, clean_rms = 259 < 260 floor) never triggers. */
    for (unsigned f = 0; f < 25; ++f) {
        assert(!nearic_voice_soft_barge_step(&streak, &grace, true, true, false, 250, 3631, false));
        assert(!nearic_voice_soft_barge_step(&streak, &grace, true, true, false, 259, 2200, false));
        assert(streak == 0);
    }

    /* Live echo residue at high volume (held ref 7374, clean 720 -> 9.76% < 10%) and 9.97% never trigger. */
    for (unsigned f = 0; f < 25; ++f) {
        assert(!nearic_voice_soft_barge_step(&streak, &grace, true, true, false, 720, 7374, false));
        assert(!nearic_voice_soft_barge_step(&streak, &grace, true, true, false, 359, 3600, false));
        assert(streak == 0);
    }

    /* Real near-end RMNN/SR double-talk (clean_rms = 420 vs ref_rms = 3600 -> 11.7% >= 10%) triggers in 9 frames,
     * bridging one 20 ms stop-consonant dip (even when VAD drops on a voiceless stop) between syllables. */
    for (unsigned f = 0; f < 4; ++f) {
        assert(!nearic_voice_soft_barge_step(&streak, &grace, true, true, false, 420, 3600, false));
    }
    assert(streak == 4 && !grace);
    assert(!nearic_voice_soft_barge_step(&streak, &grace, false, false, false, 120, 3600, false));
    assert(streak == 4 && grace);
    for (unsigned f = 0; f < 2; ++f) {
        assert(!nearic_voice_soft_barge_step(&streak, &grace, true, true, false, 420, 3600, false));
    }
    assert(streak == 6 && !grace);
    /* Second syllable stop-consonant dip also bridges cleanly after voiced frames reset grace. */
    assert(!nearic_voice_soft_barge_step(&streak, &grace, false, false, false, 120, 3600, false));
    assert(streak == 6 && grace);
    for (unsigned f = 0; f < 2; ++f) {
        assert(!nearic_voice_soft_barge_step(&streak, &grace, true, true, false, 420, 3600, false));
    }
    assert(streak == 8 && !grace);
    assert(nearic_voice_soft_barge_step(&streak, &grace, true, true, false, 420, 3600, false));
    assert(streak == VOICE_SOFT_BARGE_ACTIVE_FRAMES);

    /* Cooldown and Hardware Mute both reset and block soft barge-in immediately. */
    assert(!nearic_voice_soft_barge_step(&streak, &grace, true, true, false, 2500, 3000, true) && streak == 0);
    streak = 4;
    assert(!nearic_voice_soft_barge_step(&streak, &grace, true, true, true, 2500, 3000, false) && streak == 0);

    /* Quiet inter-phrase TTS pause (ref_rms = 120 < 220) triggers after 8 frames of clean_rms >= 220. */
    grace = false;
    for (unsigned f = 1; f <= VOICE_SOFT_BARGE_QUIET_FRAMES; ++f) {
        const bool hit = nearic_voice_soft_barge_step(&streak, &grace, true, true, false, 260, 120, false);
        assert(hit == (f == VOICE_SOFT_BARGE_QUIET_FRAMES));
    }
}

static void test_peak_limiter(void)
{
    uint32_t gain = 32768U;
    /* Quiet and normal speech passes untouched. */
    assert(nearic_voice_peak_limit_sample(&gain, 12000) == 12000 && gain == 32768U);
    assert(nearic_voice_peak_limit_sample(&gain, -20000) == -20000);
    /* A full-scale peak is softened to the -3 dBFS threshold at once. */
    const int16_t limited = nearic_voice_peak_limit_sample(&gain, 32767);
    assert(limited <= VOICE_PEAK_LIMIT_THRESHOLD && limited >= VOICE_PEAK_LIMIT_THRESHOLD - 2);
    assert(nearic_voice_peak_limit_sample(&gain, -32768) >= -VOICE_PEAK_LIMIT_THRESHOLD - 1);
    assert(nearic_voice_peak_limit_sample(&gain, 0) == 0);
    /* Oversized initial gain is clamped to unity (32768) before 32-bit unsigned multiplication. */
    uint32_t over_gain = 100000U;
    const int16_t clamped_out = nearic_voice_peak_limit_sample(&over_gain, 32767);
    assert(clamped_out <= VOICE_PEAK_LIMIT_THRESHOLD && clamped_out >= VOICE_PEAK_LIMIT_THRESHOLD - 2);
    assert(over_gain <= 32768U);
    /* Gain recovers within ~0.3 s of ordinary speech. */
    for (unsigned i = 0; i < 6000U; ++i) (void)nearic_voice_peak_limit_sample(&gain, 8000);
    assert(gain > 32000U);
}

static void test_ref_envelope(void)
{
    /* A loud vowel followed by a short inter-word gap keeps the held speaker level high, so the lagging
     * echo tail is still compared against a loud reference instead of the quiet-pause floor. */
    uint32_t env = nearic_voice_ref_envelope_step(0, 7374);
    assert(env == 7374);
    for (unsigned b = 0; b < 4; ++b) env = nearic_voice_ref_envelope_step(env, 0); /* 128 ms gap */
    assert(env >= 2300 && env >= VOICE_SOFT_BARGE_QUIET_REF_RMS);
    /* A genuine pause of about 400 ms decays to the quiet floor. */
    for (unsigned b = 0; b < 9; ++b) env = nearic_voice_ref_envelope_step(env, 0);
    assert(env < VOICE_SOFT_BARGE_QUIET_REF_RMS);
    /* Louder blocks are followed at once. */
    assert(nearic_voice_ref_envelope_step(500, 3000) == 3000);
    /* Upper 16-bit envelope bound stays overflow-free in 32-bit arithmetic. */
    assert(nearic_voice_ref_envelope_step(65535U, 0) == (65535U * 3U) / 4U);
    assert(nearic_voice_ref_envelope_step(100000U, 0) == (65535U * 3U) / 4U);
}

static void test_tx(void)
{
    nearic_voice_tx_stats_t tx = {0};
    nearic_voice_tx_select(&tx, 1);
    nearic_voice_tx_result(&tx, 648, 648);
    nearic_voice_tx_result(&tx, 648, 647);
    nearic_voice_tx_select(&tx, 1);
    nearic_voice_tx_result(&tx, 80, -1);
    assert(tx.sent == 1 && tx.errors == 2 && nearic_voice_tx_dropped(tx, 5) == 2);
    nearic_voice_tx_select(&tx, 2);
    assert(tx.sent == 0 && tx.errors == 0 && nearic_voice_tx_dropped(tx, 1) == 1);
}

int main(void)
{
    test_box_dma();
    test_mic_recovery();
    test_playback();
    test_followup_echo_holdoff();
    test_ambient_floor();
    test_ambient_thresholds();
    test_soft_barge_double_talk();
    test_ref_envelope();
    test_peak_limiter();
    test_tx();
    return 0;
}
