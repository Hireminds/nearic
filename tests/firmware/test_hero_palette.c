/* Packed 32-bit palette expansion of 3D hero frames versus a scalar reference. */
#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "hero_palette.h"

enum { MAX_PIXELS = 184 * 155 };

static uint8_t src_buf[MAX_PIXELS + 8];
static uint16_t dst_buf[MAX_PIXELS + 8], ref_buf[MAX_PIXELS + 8];
static uint16_t palette[256];

int main(void)
{
    uint32_t lcg = 0x1234567U;
    for (size_t i = 0; i < 256U; ++i) {
        lcg = lcg * 1664525U + 1013904223U;
        palette[i] = (uint16_t)(lcg >> 16);
    }
    for (size_t i = 0; i < sizeof(src_buf); ++i) {
        lcg = lcg * 1664525U + 1013904223U;
        src_buf[i] = (uint8_t)(lcg >> 24);
    }
    /* Every source/destination alignment pair, short tails and a full hero frame. */
    static const size_t lengths[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 31, 64, 1001, MAX_PIXELS};
    for (size_t so = 0; so < 4U; ++so) {
        for (size_t d = 0; d < 2U; ++d) {
            for (size_t l = 0; l < sizeof(lengths) / sizeof(lengths[0]); ++l) {
                const size_t n = lengths[l];
                const uint8_t *src = src_buf + so;
                uint16_t *dst = dst_buf + d;
                memset(dst_buf, 0xA5, sizeof(dst_buf));
                memset(ref_buf, 0xA5, sizeof(ref_buf));
                for (size_t i = 0; i < n; ++i) ref_buf[d + i] = palette[src[i]];
                nearic_hero_expand_indices(dst, src, palette, n);
                /* Exact pixels in little-endian order, nothing written outside the frame. */
                assert(!memcmp(dst_buf, ref_buf, sizeof(dst_buf)));
            }
        }
    }
    /* Pixel order inside one packed pair: the earlier pixel is the lower half-word. */
    _Alignas(4) uint8_t idx[4] = {1, 2, 3, 4};
    _Alignas(4) uint16_t out[4];
    palette[1] = 0x1111;
    palette[2] = 0x2222;
    palette[3] = 0x3333;
    palette[4] = 0x4444;
    nearic_hero_expand_indices(out, idx, palette, 4);
    assert(out[0] == 0x1111 && out[1] == 0x2222 && out[2] == 0x3333 && out[3] == 0x4444);
    return 0;
}
