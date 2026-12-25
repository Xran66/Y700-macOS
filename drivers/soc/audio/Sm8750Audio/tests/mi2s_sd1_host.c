/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Verify Secondary MI2S SD1 AudioReach packet encoding for elden (TB322FC). */
#include "AudioSequence.h"
#include <assert.h>
#include <stdio.h>

static uint32_t words[512];
static uint8_t *data = (uint8_t *)words;

int main(void) {
    ArSpeakerPlan p = {0};
    ar_speaker_defaults(&p);
    assert(p.stream.bits == 16 && p.stream.channels == 4);
    assert(p.slots.channels == 2 && p.slots.bits == 32 && p.slots.rate == 48000);

    unsigned n = ar_open_speaker_device(data, sizeof(words), 1, 1);
    assert(n > 0);
    int i2s_sink = 0;
    for (unsigned i = 0; i < n / 4; ++i) {
        if (words[i] == AR_MOD_I2S_SINK && words[i + 1] == AR_IID_SPK_TDM) ++i2s_sink;
        assert(words[i] != AR_MOD_TDM_SINK);
    }
    assert(i2s_sink == 1);

    n = ar_config_speaker_tdm(data, sizeof(words), 1, 2, &p.tdm, &p.slots);
    assert(n == 128u && words[9] == n - 40u && words[11] == 0x08001019u);
    assert(words[14] == 0u && words[15] == 1u && words[16] == 0x00010002u); /* SD1=2, internal WS=1 */
    assert(words[22] == 48000u && words[23] == 0x00020020u && words[30] == 1u);

    n = ar_config_speaker_mfc(data, sizeof(words), 1, 3, &p.slots);
    assert(n == 68u && words[14] == 48000u && words[15] == 0x00020020u && words[16] == 0x00020001u);

    n = ar_prm_clock(data, sizeof(words), 1, 4, AR_SPK_BIT_CLK_ID, AR_TDM_BIT_CLOCK);
    assert(n == 76u && words[15] == 0x102u && words[16] == 3072000u);

    puts("PASS mi2s_sd1_host: I2S sink 0x0700100a, PARAM_I2S_INTF 0x08001019 SD1, PRM clk 0x102 @ 3.072 MHz");
    return 0;
}
