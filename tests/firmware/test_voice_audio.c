#include <assert.h>

#include "voice_audio.h"
#include "voice_tx_stats.h"

static void test_box_dma(void)
{
    unsigned silent_blocks = 0;
    int16_t sw[] = {-201, 0};
    int16_t mr[4];
    for (unsigned block = 1; block <= 6; ++block) {
        int16_t rx[] = {32, 1000, 8000, -1500, -32, -1000, 8000, 1500};
        nearic_signal_energy_t raw[4] = {0};
        nearic_prepare_afe_block(rx, sw, mr, 2, false, &silent_blocks, raw);
        assert(raw[0].peak == 32 && nearic_signal_rms(raw[0], 2) == 32);
        assert(raw[1].peak == 1000 && raw[2].peak == 8000 && raw[3].peak == 1500);
        assert(rx[0] == (block < 5 ? 32 : -201));
        assert(rx[4] == (block < 5 ? -32 : 0));
        assert(rx[2] == 8000 && rx[3] == -1500);
        assert(mr[0] == 1000 && mr[1] == rx[0] && mr[2] == -1000 && mr[3] == rx[4]);
    }
    int16_t rx[] = {0, 40, 0, 10, -33, 11, 0, INT16_MIN};
    nearic_signal_energy_t raw[4] = {0};
    nearic_prepare_afe_block(rx, sw, NULL, 2, false, &silent_blocks, raw);
    assert(silent_blocks == 0 && rx[4] == -33 && raw[3].peak == 32768);
    assert(nearic_signal_rms(raw[0], 0) == 0);
    assert(nearic_signal_rms(raw[0], 2) == 23);

    silent_blocks = 4;
    sw[0] = 200;
    rx[4] = 0;
    nearic_signal_energy_t quiet[4] = {0};
    nearic_prepare_afe_block(rx, sw, NULL, 2, false, &silent_blocks, quiet);
    assert(silent_blocks == 0 && rx[0] == 0);

    /* A short earcon can end before the ordinary five-block missing-MIC3 threshold. */
    sw[0] = -3500;
    nearic_signal_energy_t missing[4] = {0};
    nearic_prepare_afe_block(rx, sw, mr, 2, true, &silent_blocks, missing);
    assert(rx[0] == sw[0] && mr[1] == sw[0] && missing[0].peak == 0);
    assert(mr[0] == 40 && mr[2] == 11);
    rx[0] = 1200;
    nearic_signal_energy_t hardware[4] = {0};
    nearic_prepare_afe_block(rx, sw, mr, 2, true, &silent_blocks, hardware);
    assert(rx[0] == 1200 && mr[1] == 1200 && silent_blocks == 0);
}

static void test_playback(void)
{
    assert(VOICE_STREAM_PREBUFFER_BYTES == 12 * 640);
    assert(nearic_voice_can_resume(false, 640, false));
    assert(!nearic_voice_can_resume(true, 640, false));
    assert(!nearic_voice_can_resume(true, 1919, false));
    assert(nearic_voice_can_resume(true, 1920, false));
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
    test_playback();
    test_followup_echo_holdoff();
    test_tx();
    return 0;
}
