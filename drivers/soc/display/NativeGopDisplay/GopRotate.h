#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace goprotate {

// Transpose a w x h (1..16 x 1..16) block from logical rows [0..h) x [xLo..xLo+w)
// into 90-deg CW tile[dr][ry] = lineBase[ry * lineStridePixels + xLo + (w - 1 - dr)].
// Pure integer 64-bit GPR path (XNU kernel forbids FP/NEON in kexts).
inline void transposeTileCw90(uint32_t tile[16][16], const uint32_t *lineBase,
                              uint64_t lineStridePixels, int32_t xLo, int32_t w, int32_t h)
{
    if (w == 16 && h == 16) {
        for (int32_t ry = 0; ry < 16; ry += 2) {
            const uint32_t *s0 = lineBase + uint64_t(ry) * lineStridePixels + xLo;
            const uint32_t *s1 = s0 + lineStridePixels;
            for (int32_t rx = 0; rx < 16; rx += 2) {
                uint64_t a, b;
                memcpy(&a, s0 + rx, sizeof(a));
                memcpy(&b, s1 + rx, sizeof(b));
                const uint64_t t0 = (a & 0xffffffffull) | ((b & 0xffffffffull) << 32);
                const uint64_t t1 = (a >> 32) | (b & 0xffffffff00000000ull);
                memcpy(&tile[15 - rx][ry], &t0, sizeof(t0));
                memcpy(&tile[14 - rx][ry], &t1, sizeof(t1));
            }
        }
        return;
    }
    for (int32_t ry = 0; ry < h; ++ry) {
        const uint32_t *src = lineBase + uint64_t(ry) * lineStridePixels + xLo;
        for (int32_t rx = 0; rx < w; ++rx)
            tile[w - 1 - rx][ry] = src[rx];
    }
}

}  // namespace goprotate
