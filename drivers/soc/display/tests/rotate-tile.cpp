#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../NativeGopDisplay/GopRotate.h"

namespace {

uint32_t pixelPattern(int32_t x, int32_t y)
{
    return 0xff000000u | (uint32_t(x & 0xfff) << 12) | uint32_t(y & 0xfff);
}

void verifyRect(uint32_t logW, uint32_t logH, int32_t rx, int32_t ry, int32_t rw, int32_t rh)
{
    const uint32_t physW = logH;
    const uint32_t physH = logW;
    const uint64_t physStride = uint64_t(physW) * 4;
    const uint32_t physH1 = physH - 1;

    std::vector<uint32_t> logical(uint64_t(logW) * logH);
    for (uint32_t y = 0; y < logH; ++y)
        for (uint32_t x = 0; x < logW; ++x)
            logical[uint64_t(y) * logW + x] = pixelPattern(int32_t(x), int32_t(y));

    std::vector<uint8_t> refFb(uint64_t(physH) * physStride, 0x5au);
    std::vector<uint8_t> optFb(uint64_t(physH) * physStride, 0x5au);

    // Reference scalar mapping: (lx, ly) -> (px = ly, py = physH - 1 - lx)
    for (int32_t ly = ry; ly < ry + rh; ++ly) {
        for (int32_t lx = rx; lx < rx + rw; ++lx) {
            const uint32_t px = uint32_t(ly);
            const uint32_t py = physH1 - uint32_t(lx);
            const uint32_t val = logical[uint64_t(ly) * logW + uint32_t(lx)];
            memcpy(refFb.data() + uint64_t(py) * physStride + uint64_t(px) * 4, &val, 4);
        }
    }

    // Optimized tiled path identical to NativeGopDisplay::composeBand
    alignas(64) uint32_t tile[16][16];
    const int32_t rBottom = ry + rh;
    const int32_t rRight = rx + rw;
    for (int32_t y0 = ry; y0 < rBottom; ) {
        int32_t y1 = (y0 + 16) & ~15;
        if (y1 > rBottom) y1 = rBottom;
        const int32_t h = y1 - y0;
        const uint32_t *lineBase = logical.data() + uint64_t(y0) * logW;
        for (int32_t xHi = rRight; xHi > rx; ) {
            const int32_t xLo = (xHi - 16 > rx) ? (xHi - 16) : rx;
            const int32_t w = xHi - xLo;
            goprotate::transposeTileCw90(tile, lineBase, logW, xLo, w, h);
            const uint32_t py0 = physH1 - static_cast<uint32_t>(xHi - 1);
            const size_t copyBytes = static_cast<size_t>(h) * 4;
            for (int32_t dr = 0; dr < w; ++dr)
                memcpy(optFb.data() + uint64_t(py0 + dr) * physStride + uint64_t(y0) * 4, tile[dr], copyBytes);
            xHi = xLo;
        }
        y0 = y1;
    }

    if (refFb != optFb) {
        std::fprintf(stderr, "MISMATCH on %ux%u rect=(%d,%d %dx%d)\n", logW, logH, rx, ry, rw, rh);
        std::exit(1);
    }
}

}  // namespace

int main()
{
    // Full TB322FC landscape frame (3040x1904)
    verifyRect(3040, 1904, 0, 0, 3040, 1904);
    // Multi-band sub-rects mimicking 6 workers & unaligned cursor dirty rects
    verifyRect(3040, 1904, 0, 0, 3040, 320);
    verifyRect(3040, 1904, 17, 33, 61, 79);
    verifyRect(3040, 1904, 3023, 1887, 17, 17);
    verifyRect(3040, 1904, 0, 0, 3040, 1);
    verifyRect(3040, 1904, 0, 0, 1, 1904);
    verifyRect(3040, 1904, 3039, 1903, 1, 1);
    // Odd panel sizes & small corner cases
    verifyRect(15, 17, 0, 0, 15, 17);
    verifyRect(17, 15, 1, 1, 16, 14);
    verifyRect(33, 31, 3, 5, 29, 25);
    std::printf("rotate-tile: ok (10 full & edge-case bit-exact checks passed)\n");
    return 0;
}
