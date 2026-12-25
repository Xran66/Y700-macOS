// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <vector>
#include "DpuDpOut.h"

int main() {
    using namespace sm8750dpu::dpout;

    assert(kDpWindowBase == 0x30000000u);
    assert(dpSlotIova(0) == 0x30000000u);
    assert(dpSlotIova(3) == 0x36000000u);
    assert(dpSlotIova(4) == 0x38000000u);
    assert(kPipeArrIdx == 4u);
    assert(kLmIdx == 4u);
    assert(kCtlIdx == 1u);
    assert(kIntfIdx == 0u);
    assert(kPipeActiveBit == 1u);
    assert(kPipeFlushBit == (1u << 11));
    assert(kLmFlushBitMask == (1u << 10));
    assert(kLmSrcDma0 == 0xc000u);

    Sm8750DpuDpTiming q2k{};
    q2k.hdisplay = 2560; q2k.hfp = 48; q2k.hsync = 32; q2k.hbp = 80;
    q2k.vdisplay = 1440; q2k.vfp = 3;  q2k.vsync = 5;  q2k.vbp = 33;
    q2k.hsyncNeg = 0; q2k.vsyncNeg = 1; q2k.wideBus = 0;
    const IntfTimingRegs t2k = computeIntfTiming(q2k);
    assert(t2k.hsync == ((2720u << 16) | 32u));
    assert(t2k.vper == 1481u * 2720u);
    assert(t2k.vpw == 5u * 2720u);
    assert(t2k.dhctl == (((112u + 2560u - 1u) << 16) | 112u));
    assert(t2k.dvs == 38u * 2720u + 112u);
    assert(t2k.dve == 1478u * 2720u - 1u - 48u);
    assert(t2k.pol == 2u);
    assert(t2k.cfg2 == 0x10u);
    assert(t2k.fetch == 0u);

    Sm8750DpuDpTiming shortBlank = q2k;
    shortBlank.vbp = 10; shortBlank.vsync = 5; shortBlank.vfp = 12;
    const IntfTimingRegs tsb = computeIntfTiming(shortBlank);
    assert(tsb.fetch != 0u);

    std::vector<uint32_t> fb(640u * 360u, 0u);
    fillColorBarsBgra(fb.data(), 640u, 360u);
    assert(fb[0] == 0xffffffffu);
    assert(fb[359u * 640u + 639u] == 0xffffffffu);
    assert(fb[180u * 640u + 320u] == 0xff00ff66u);
    assert(fb[20u * 640u + 10u] == 0xffffffffu);
    assert(fb[20u * 640u + 100u] == 0xffffff00u);
    assert(fb[20u * 640u + 420u] == 0xffff0000u);
    assert(fb[20u * 640u + 600u] == 0xff181820u);

    printf("dpu_dpout_host: ALL PASSED\n");
    return 0;
}
