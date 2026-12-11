#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "voice_preroll.h"

static void fill_tagged_frame(uint8_t frame[NEARIC_VOICE_FRAME_BYTES], uint16_t seq_tag)
{
    memset(frame, 0, NEARIC_VOICE_FRAME_BYTES);
    frame[0] = (uint8_t)(seq_tag & 0xFFU);
    frame[1] = (uint8_t)((seq_tag >> 8) & 0xFFU);
    frame[NEARIC_VOICE_FRAME_BYTES - 2] = frame[0];
    frame[NEARIC_VOICE_FRAME_BYTES - 1] = frame[1];
}

static uint16_t read_frame_tag(const uint8_t *frame)
{
    const uint16_t head = (uint16_t)frame[0] | ((uint16_t)frame[1] << 8);
    const uint16_t tail = (uint16_t)frame[NEARIC_VOICE_FRAME_BYTES - 2] |
                          ((uint16_t)frame[NEARIC_VOICE_FRAME_BYTES - 1] << 8);
    assert(head == tail);
    return head;
}

int main(void)
{
    uint8_t storage[NEARIC_VOICE_PREROLL_STORAGE_BYTES];
    uint8_t drained[NEARIC_VOICE_PREROLL_STORAGE_BYTES];
    nearic_voice_preroll_t ring;

    nearic_voice_preroll_init(&ring, storage, NEARIC_VOICE_PREROLL_CAPACITY_FRAMES);
    assert(nearic_voice_preroll_available_ms(&ring) == 0);

    /* Push 120 frames (2.4 s) to wrap the 50-frame (1000 ms) circular buffer twice. */
    for (uint16_t seq = 1; seq <= 120; ++seq) {
        uint8_t frame[NEARIC_VOICE_FRAME_BYTES];
        fill_tagged_frame(frame, seq);
        assert(nearic_voice_preroll_push(&ring, frame));
    }
    assert(nearic_voice_preroll_available_ms(&ring) == 1000);

    /* Drain mandatory 500 ms (25 frames) pre-roll on wake word detection: must yield frames 96..120 in exact order. */
    uint16_t preroll_ms = 0;
    size_t count = nearic_voice_preroll_drain(&ring, 500, drained, 30, &preroll_ms);
    assert(count == NEARIC_VOICE_PREROLL_MIN_FRAMES);
    assert(preroll_ms == 500);
    for (size_t i = 0; i < count; ++i) {
        assert(read_frame_tag(drained + (i * NEARIC_VOICE_FRAME_BYTES)) == (uint16_t)(96 + i));
    }
    /* Ring must be empty after drain so audio is never re-sent. */
    assert(nearic_voice_preroll_available_ms(&ring) == 0);

    /* Push 12 frames (240 ms) for rapid tap-to-talk: partial pre-roll drains cleanly without garbage. */
    for (uint16_t seq = 200; seq < 212; ++seq) {
        uint8_t frame[NEARIC_VOICE_FRAME_BYTES];
        fill_tagged_frame(frame, seq);
        assert(nearic_voice_preroll_push(&ring, frame));
    }
    count = nearic_voice_preroll_drain(&ring, 500, drained, 25, &preroll_ms);
    assert(count == 12);
    assert(preroll_ms == 240);
    for (size_t i = 0; i < count; ++i) {
        assert(read_frame_tag(drained + (i * NEARIC_VOICE_FRAME_BYTES)) == (uint16_t)(200 + i));
    }

    return 0;
}
