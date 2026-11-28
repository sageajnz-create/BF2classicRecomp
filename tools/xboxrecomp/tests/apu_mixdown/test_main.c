/* mcpx_apu_dsp_frame must mix down every bin the guest routed to, not the
 * first two. See README.md for the measurement that found this.
 *
 * Run with: ctest --test-dir <build>   (two arms; see CMakeLists.txt) */
#include "apu_state.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The runtime links against the title's dispatch; nothing here calls it. */
void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

#if defined(_WIN32)
/* The runtime links the Windows overlay input hooks even in an audio fixture. */
bool overlay_is_open(void) { return false; }
void overlay_set_open(bool open) { (void)open; }
void overlay_toggle(void) {}
void overlay_set_mouse_pos(int x, int y) { (void)x; (void)y; }
void overlay_on_mouse_click(int x, int y, bool down) { (void)x; (void)y; (void)down; }
void overlay_navigate(int delta) { (void)delta; }
void overlay_adjust_value(int delta) { (void)delta; }
void overlay_activate(void) {}
void overlay_next_tab(void) {}
#endif

/* The bins a title's 3D positional voices actually land in:
 * 6 and 8 (FL/BL), 7 and 9 (FR/BR). */
#define EFFECT_BIN_LO 6
#define EFFECT_BIN_HI 9

int main(void)
{
    const char *expect_env = getenv("RECOMP_TEST_MIXDOWN_EXPECT");
    const int expect_heard = expect_env ? atoi(expect_env) : 1;

    /* Zeroed is deliberately enough: ram_ptr NULL makes dsp_ack_frame return
     * before it touches guest memory, and monitor.point 0 is MON_AC97, which
     * is not MON_VP, so the mixdown runs. */
    MCPXAPUState *d = (MCPXAPUState *)calloc(1, sizeof(*d));
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    int i, b, nonzero_left = 0, nonzero_right = 0;

    if (!d) { fprintf(stderr, "out of memory\n"); return 2; }

    /* Signal ONLY in 3D HRTF bins 6..9. Bins 0 and 1 stay silent, so anything
     * that arrives can only have come from the wider mixdown. */
    for (b = EFFECT_BIN_LO; b <= EFFECT_BIN_HI; ++b)
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i)
            mixbins[b][i] = 0.25f;

    mcpx_apu_dsp_frame(d, mixbins);

    for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i) {
        if (d->monitor.frame_buf[i][0]) nonzero_left = 1;
        if (d->monitor.frame_buf[i][1]) nonzero_right = 1;
    }

    if (expect_heard) {
        if (!nonzero_left || !nonzero_right) {
            fprintf(stderr,
                    "FAIL: signal in bins %d..%d did not reach the frame "
                    "buffer (left=%d right=%d). Every 3D voice a title plays "
                    "is being discarded.\n",
                    EFFECT_BIN_LO, EFFECT_BIN_HI, nonzero_left, nonzero_right);
            free(d);
            return 1;
        }
        puts("PASS: bins above 1 reach the output on both channels.");

        /* Reverb (10) and unrouted FX sends (11..31) must NOT leak raw dry
         * into stereo speaker downmix (they carry occluded/wet-only audio). */
        memset(d, 0, sizeof(*d));
        memset(mixbins, 0, sizeof(mixbins));
        for (b = 10; b < NUM_MIXBINS; ++b)
            for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i)
                mixbins[b][i] = 0.75f;
        mcpx_apu_dsp_frame(d, mixbins);
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i) {
            if (d->monitor.frame_buf[i][0] || d->monitor.frame_buf[i][1]) {
                fprintf(stderr, "FAIL: raw aux sends 10..31 leaked into dry stereo\n");
                free(d);
                return 1;
            }
        }
        puts("PASS: I3DL2/aux sends 10..31 are excluded from dry speaker mixdown.");

        /* Subsonic DC on 3D bins (6/7) decays toward zero while 2D bed (0/1)
         * stays untouched and stereo-linked limiting prevents hard clipping and
         * preserves L/R balance during multi-voice overloads. */
        memset(d, 0, sizeof(*d));
        for (int f = 0; f < 1500; ++f) {
            memset(mixbins, 0, sizeof(mixbins));
            for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i) {
                mixbins[6][i] = 0.40f;
                mixbins[7][i] = -0.20f;
            }
            mcpx_apu_dsp_frame(d, mixbins);
        }
        if (abs(d->monitor.frame_buf[31][0]) > 600 ||
            abs(d->monitor.frame_buf[31][1]) > 600) {
            fprintf(stderr, "FAIL: 3D DC offset failed to decay (%d, %d)\n",
                    d->monitor.frame_buf[31][0], d->monitor.frame_buf[31][1]);
            free(d);
            return 1;
        }
        puts("PASS: 3D DC blocker decays subsonic offsets.");

        memset(d, 0, sizeof(*d));
        memset(mixbins, 0, sizeof(mixbins));
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i) {
            float s = sinf(2.0f * 3.14159265f * 1000.0f * (float)i / 48000.0f);
            mixbins[6][i] = 1.60f * s;
            mixbins[7][i] = 0.80f * s;
        }
        mcpx_apu_dsp_frame(d, mixbins);
        int16_t pk_l = 0, pk_r = 0;
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i) {
            int16_t al = (int16_t)abs(d->monitor.frame_buf[i][0]);
            int16_t ar = (int16_t)abs(d->monitor.frame_buf[i][1]);
            if (al > pk_l) pk_l = al;
            if (ar > pk_r) pk_r = ar;
        }
        float ratio = pk_r > 0 ? (float)pk_l / (float)pk_r : 0.0f;
        if (pk_l >= 32767 || pk_l < 15000 || ratio < 1.90f || ratio > 2.10f) {
            fprintf(stderr, "FAIL: limiter/ratio invalid (pk_l=%d pk_r=%d ratio=%.3f)\n",
                    pk_l, pk_r, ratio);
            free(d);
            return 1;
        }
        puts("PASS: stereo-linked limiter bounds overload and preserves 2:1 pan ratio.");
    } else {
        /* The negative control. Without it, a mixdown that ignored its own
         * switch would pass the arm above and silently reintroduce nothing. */
        if (nonzero_left || nonzero_right) {
            fprintf(stderr,
                    "FAIL: RECOMP_APU_MIXDOWN_ALL=0 still mixed bins above 1 "
                    "(left=%d right=%d), so the on arm proves nothing.\n",
                    nonzero_left, nonzero_right);
            free(d);
            return 1;
        }
        puts("PASS: with the switch off the same signal is discarded, "
             "which is the behaviour this change replaces.");
    }

    free(d);
    return 0;
}
