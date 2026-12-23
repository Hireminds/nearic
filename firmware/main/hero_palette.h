#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "RGB565 pair stores assume little-endian pixel order");

/*
 * Expand 8-bit palette indices into RGB565 pixels.
 *
 * The palette is the 512-byte hot table of the active clip and must live in internal SRAM. The
 * aligned middle of the frame reads four indices with one 32-bit load and writes two RGB565 pairs
 * with two 32-bit stores (little-endian: the lower half-word is the earlier pixel). Leading and
 * trailing pixels that are not 4-byte aligned are converted one at a time.
 */
static inline void nearic_hero_expand_indices(uint16_t *dst, const uint8_t *src,
                                              const uint16_t palette[256], size_t pixels)
{
    size_t i = 0;
    while (i < pixels && (((uintptr_t)(src + i)) & 3U) != 0U) {
        dst[i] = palette[src[i]];
        ++i;
    }
    if ((((uintptr_t)(dst + i)) & 3U) == 0U) {
        for (; i + 4U <= pixels; i += 4U) {
            uint32_t idx4;
            memcpy(&idx4, __builtin_assume_aligned(src + i, 4), sizeof(idx4));
            const uint32_t pair0 = (uint32_t)palette[idx4 & 0xFFU] |
                                   ((uint32_t)palette[(idx4 >> 8) & 0xFFU] << 16);
            const uint32_t pair1 = (uint32_t)palette[(idx4 >> 16) & 0xFFU] |
                                   ((uint32_t)palette[idx4 >> 24] << 16);
            uint16_t *out = __builtin_assume_aligned(dst + i, 4);
            memcpy(out, &pair0, sizeof(pair0));
            memcpy(out + 2, &pair1, sizeof(pair1));
        }
    } else {
        /* The destination is only 2-byte aligned here: keep the packed index load, store half-words. */
        for (; i + 4U <= pixels; i += 4U) {
            uint32_t idx4;
            memcpy(&idx4, __builtin_assume_aligned(src + i, 4), sizeof(idx4));
            dst[i] = palette[idx4 & 0xFFU];
            dst[i + 1U] = palette[(idx4 >> 8) & 0xFFU];
            dst[i + 2U] = palette[(idx4 >> 16) & 0xFFU];
            dst[i + 3U] = palette[idx4 >> 24];
        }
    }
    for (; i < pixels; ++i) {
        dst[i] = palette[src[i]];
    }
}
