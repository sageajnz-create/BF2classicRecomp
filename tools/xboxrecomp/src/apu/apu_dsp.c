/*
 * MCPX APU DSP (GP/EP) - Stub implementation
 *
 * The DSP Global Processor (GP) and Encode Processor (EP) handle effects
 * processing (reverb, chorus, etc.) and final output encoding. The full
 * DSP is ~3000 lines of DSP56300 emulation code.
 *
 * For initial audio, we bypass the DSP entirely:
 * - VP mixbins are passed directly to the EP output
 * - GP effects processing is skipped
 * - The EP just copies mixbin 0/1 (front L/R) to the monitor buffer
 *
 * This gives us basic voice playback without effects. The DSP can be
 * connected later for reverb, EQ, and other processing.
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2019-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "apu_state.h"
#include "apu.h"
#include "fpconv.h"
#include "../kernel/xbox_memory_layout.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── DSP command doorbell acknowledgement ────────────────────────────────
 *
 * DirectSound does not stop at creating the device. It hands the audio DSP a
 * command block in guest RAM, writes a command word, and spins until the DSP
 * writes zero back. On real hardware the GP runs a DSP56300 program that does
 * that. Here the DSP is a passthrough stub, so the word never changes and the
 * title hangs inside DirectSound initialisation -- which on Wreckless gates the
 * entire engine, not just audio.
 *
 * RECOMP_APU_DSP_ACK=<addr>[,<addr>...] clears those guest dwords once per APU
 * frame, which is what "the command completed" looks like to the title.
 *
 * RECOMP_APU_DSP_ACK=auto, the default when the variable is unset, finds the
 * doorbell from what the title programs; "0" or "off" turns the ack off.
 * The XDK DSOUND GP program takes its commands through the first page of
 * the GP's scratch space: a 2 KB command FIFO, then a header whose dword at
 * +0x810 is the doorbell the host writes and the DSP program clears (the
 * DSOUND submit of every XDK title seen spins on <block>+0x810). The
 * scratch pages are what NV_PAPU_GPSADDR's scatter-gather table maps -- 8
 * bytes an entry, the physical page in the first dword, as xemu's apu.c
 * scratch_rw walks it -- so the doorbell is SGE[0] + 0x810 wherever the
 * contiguous allocator put the block. A fixed address moves with allocation
 * order (reserving physical page 0 moved one title's by a page); this does
 * not. Wreckless fits too: its doorbell 0x014F8810 is the first page of the
 * scratch its GPSADDR table (0x01504000) maps, not the table itself, which
 * is where the earlier note here looked.
 *
 * ponytail: this is a handshake acknowledgement, not a DSP. It says every
 * command succeeded instantly and computes nothing, so anything whose *result*
 * the title reads back will still be wrong. The real fix is DSP56300 emulation
 * in the GP/EP; this exists so audio init stops blocking everything behind it.
 */
#define APU_DSP_ACK_MAX 8
#define GP_DOORBELL_OFFSET 0x810u
#define EP_APERTURE_OFFSET 0x50000u
#define EP_PRAM_BOOT_BYTES 0x1000u
static uint32_t s_dsp_ack[APU_DSP_ACK_MAX];
static int s_dsp_ack_count = -1;
static int s_dsp_ack_auto;                /* =auto: derive from GPSADDR */
static uint32_t s_dsp_ack_auto_page;      /* the page last reported */
static uint32_t s_ep_loaded_page;         /* EP scratch page copied to EPPMEM */
static volatile int s_gp_in_reset;        /* last GPRST write held the GP */

static void dsp_ack_init(void)
{
    const char *spec = getenv("RECOMP_APU_DSP_ACK");
    char buf[256], *p, *end;

    s_dsp_ack_count = 0;
    if (!spec || !*spec)
        spec = "auto";                    /* default: derive it */
    if (!strcmp(spec, "0") || !strcmp(spec, "off"))
        return;
    if (!strcmp(spec, "auto")) {
        s_dsp_ack_auto = 1;
        fprintf(stderr, "[APU] DSP doorbell ack: auto (GP scratch page 0"
                        " + 0x%X, from GPSADDR)\n", GP_DOORBELL_OFFSET);
        return;
    }
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (p = buf; *p && s_dsp_ack_count < APU_DSP_ACK_MAX; ) {
        unsigned long v = strtoul(p, &end, 0);
        if (end == p)
            break;
        if (v)
            s_dsp_ack[s_dsp_ack_count++] = (uint32_t)v;
        p = (*end == ',') ? end + 1 : end;
    }
    if (s_dsp_ack_count)
        fprintf(stderr, "[APU] DSP doorbell ack: %d address(es), first 0x%08X\n",
                s_dsp_ack_count, s_dsp_ack[0]);
}

/* SUM EVERY MIXBIN THE GUEST ROUTED TO, NOT JUST THE FIRST TWO.
 *
 * Default ON. RECOMP_APU_MIXDOWN_ALL=0 restores the previous two-bin read,
 * because this changes audible output for every title and an escape hatch
 * costs one branch. */
static int mcpx_apu_mixdown_all(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_MIXDOWN_ALL");
        on = (e && *e) ? (atoi(e) != 0) : 1;
    }
    return on;
}

/* The speaker bins (0..9) as an ITU stereo downmix rather than even/odd fold.
 * Default ON; RECOMP_APU_MIXDOWN=legacy keeps the even/odd fold. */
static int mcpx_apu_mixdown_speakers(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_MIXDOWN");
        on = !(e && !strcmp(e, "legacy"));
    }
    return on;
}

/* GPRST (GP region + 0xFFFC): the GP runs only with both reset bits set, as
 * in xemu's gp_write. Nothing else models the GP, so this is kept for the
 * =auto ack alone. Before the first write the GP counts as running: a title
 * that never touches GPRST keeps its ack. */
void mcpx_apu_dsp_gprst_write(uint32_t val)
{
    const uint32_t run = NV_PAPU_GPRST_GPRST | NV_PAPU_GPRST_GPDSPRST;
    int held = (val & run) != run;

    if (held != s_gp_in_reset && s_dsp_ack_auto)
        fprintf(stderr, "[APU] GPRST 0x%X: GP %s; DSP doorbell ack %s\n",
                val, held ? "held in reset" : "running",
                held ? "paused" : "resumed");
    s_gp_in_reset = held;
}

/* The doorbell for =auto: SGE[0] of the GP scratch table + 0x810, re-read on
 * every poll, so the slot always lies in the page the table names now. NULL
 * while GPSADDR is unset, the table's first entry names no page, or the GP
 * is held in reset: a title that tears DirectSound down frees the scratch,
 * and a dword cleared there after that would land in whatever reuses the
 * page. */
static uint32_t *dsp_ack_auto_slot(MCPXAPUState *d)
{
    uint32_t sge = qatomic_read(&d->regs[NV_PAPU_GPSADDR]), page;

    if (!sge || s_gp_in_reset)
        return NULL;
    page = *(const uint32_t *)mcpx_apu_phys(sge);
    if (!page || (page & 0xFFF))
        return NULL;                       /* table not filled in yet */
    if (page != s_dsp_ack_auto_page) {
        s_dsp_ack_auto_page = page;
        fprintf(stderr, "[APU] DSP doorbell: GP scratch SGE table 0x%08X maps"
                        " page 0x%08X (%s); doorbell at physical 0x%08X\n",
                sge, page, mcpx_apu_phys_class(page),
                page + GP_DOORBELL_OFFSET);
    }
    return (uint32_t *)(mcpx_apu_phys(page) + GP_DOORBELL_OFFSET);
}

/* Synchronize EP program RAM (0xFE85A000 = EP aperture + NV_PAPU_EPPMEM) from
 * NV_PAPU_EPSADDR's first scratch page once EP reset (NV_PAPU_EPRST) is
 * released. XDK DirectSound writes the resident EP DSP image into EP scratch
 * offset 0 (whose word 6 at +0x18 is the 0x00CCCCCC readiness canary) and
 * checks *(uint32_t *)0xFE85A018 == 0x00CCCCCC every DirectSoundDoWork(); when
 * EPPMEM stayed zeroed, DoWork executed CMcpxAPU::Reset (SECTL off + 10 ms
 * stall + SECTL on) every single frame. */
static void dsp_ep_program_sync(MCPXAPUState *d)
{
    uint8_t *mcpx = d->mcpx_ptr ? d->mcpx_ptr : (uint8_t *)xbox_GetMcpxMemory();
    const uint32_t run = NV_PAPU_EPRST_EPRST | NV_PAPU_EPRST_EPDSPRST;
    uint32_t eprst, sge, page;
    const uint8_t *src;
    uint8_t *dst;
    int non_zero = 0;

    if (!mcpx)
        return;

    eprst = *(const volatile uint32_t *)(mcpx + EP_APERTURE_OFFSET + NV_PAPU_EPRST);
    if ((eprst & run) != run) {
        s_ep_loaded_page = 0;
        return;
    }

    sge = qatomic_read(&d->regs[NV_PAPU_EPSADDR]);
    if (!sge)
        return;
    page = *(const uint32_t *)mcpx_apu_phys(sge);
    if (!page || (page & 0xFFFu))
        return;

    src = mcpx_apu_phys(page);
    for (int i = 0; i < 8; i++) {
        if (((const uint32_t *)src)[i] != 0) {
            non_zero = 1;
            break;
        }
    }
    if (!non_zero)
        return;

    dst = mcpx + EP_APERTURE_OFFSET + NV_PAPU_EPPMEM;
    if (page == s_ep_loaded_page &&
        *(const volatile uint32_t *)(dst + 0x18u) == *(const uint32_t *)(src + 0x18u)) {
        return;
    }

    memcpy(dst, src, EP_PRAM_BOOT_BYTES);
    if (page != s_ep_loaded_page) {
        fprintf(stderr, "[APU] EP DSP P-RAM synced from EPSADDR 0x%08X page 0x%08X (%s) -> 0xFE85A000 (word6=0x%08X)\n",
                sge, page, mcpx_apu_phys_class(page),
                *(const uint32_t *)(dst + 0x18u));
    }
    s_ep_loaded_page = page;
}

void mcpx_apu_dsp_ack_poll(MCPXAPUState *d)
{
    int i;

    if (s_dsp_ack_count < 0)
        dsp_ack_init();
    if (!d->ram_ptr)
        return;
    if (s_dsp_ack_auto) {
        uint32_t *slot = dsp_ack_auto_slot(d);
        if (slot && *slot) {
            static int shown;
            if (shown++ < 3)
                fprintf(stderr, "[APU] DSP doorbell (auto): command 0x%08X"
                                " acknowledged\n", *slot);
            *slot = 0;
        }
        dsp_ep_program_sync(d);
    }
    for (i = 0; i < s_dsp_ack_count; i++) {
        uint32_t *slot = (uint32_t *)(d->ram_ptr + s_dsp_ack[i]);
        if (*slot) {
            static int shown[APU_DSP_ACK_MAX];
            if (shown[i]++ < 3)
                fprintf(stderr, "[APU] DSP doorbell 0x%08X: command 0x%08X"
                                " acknowledged\n", s_dsp_ack[i], *slot);
            *slot = 0;
        }
    }
}

static void dsp_reset_mixdown_state(MCPXAPUState *d)
{
    memset(d->dsp_3d_dc_in, 0, sizeof(d->dsp_3d_dc_in));
    memset(d->dsp_3d_dc_out, 0, sizeof(d->dsp_3d_dc_out));
    d->dsp_3d_env = 0.0f;
    d->dsp_master_env = 0.0f;
}

void mcpx_apu_dsp_init(MCPXAPUState *d)
{
    /* The doorbell ack's state is file-static, so it outlives an instance:
     * a GP the last instance held in reset would leave this one's ack
     * paused, and the RECOMP_APU_DSP_ACK setting would never be read again.
     * Start from what a fresh process has. */
    s_dsp_ack_count = -1;                  /* re-read on the first poll */
    s_dsp_ack_auto = 0;
    s_dsp_ack_auto_page = 0;
    s_ep_loaded_page = 0;
    s_gp_in_reset = 0;

    /* Allocate minimal DSP state for GP and EP.
     * We need these to exist so reset doesn't crash,
     * but they won't actually run DSP programs. */
    d->gp.dsp = (DSPState *)calloc(1, sizeof(DSPState));
    d->ep.dsp = (DSPState *)calloc(1, sizeof(DSPState));

    if (d->gp.dsp) d->gp.dsp->is_gp = true;
    if (d->ep.dsp) d->ep.dsp->is_gp = false;

    d->gp.realtime = false;
    d->ep.realtime = false;

    dsp_reset_mixdown_state(d);

    fprintf(stderr, "[APU] DSP GP/EP initialized (STUBBED - passthrough mode)\n");
}

/* Called after the frame thread is joined. Only mcpx_apu_reset_locked
 * (currently uncalled) reads this state, and it would run on that thread.
 * Safe to call twice. */
void mcpx_apu_dsp_finalize(MCPXAPUState *d)
{
    free(d->gp.dsp);
    free(d->ep.dsp);
    d->gp.dsp = NULL;
    d->ep.dsp = NULL;
}

void mcpx_apu_update_dsp_preference(MCPXAPUState *d)
{
    /* In the real xemu, this reads settings to decide whether
     * GP/EP should run in realtime or cached mode. We ignore it. */
    (void)d;
}

void mcpx_apu_dsp_frame(MCPXAPUState *d,
                         float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    /* Bypass DSP: take mixbin 0 (front-left) and mixbin 1 (front-right)
     * and write them directly to the monitor frame buffer as the final
     * EP output.
     *
     * The Xbox DirectSound typically routes:
     *   Mixbin 0 = Front Left
     *   Mixbin 1 = Front Right
     *   Mixbin 2 = Center (often unused in stereo)
     *   Mixbin 3 = LFE
     *   Mixbin 4-5 = Rear L/R
     *
     * For stereo output, bins 0 and 1 are what we want.
     */

    int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;

    if (d->monitor.point != MCPX_APU_DEBUG_MON_VP) {
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            /* Bins 2..31 used to be computed and then dropped on the floor.
             * On hardware the GP and EP mix the submixes down; here they are
             * stubs, so thirty of thirty-two bins were discarded every frame
             * with no counter anywhere to say so.
             *
             * Measured on Jet Set Radio Future, one 200 s gameplay run, with
             * a positive control moving beside it:
             *
             *     [APU-BIN] 2D heard=557466 lost=0
             *               3D heard=0      lost=377768
             *               lost by bin: 6,7,8,9,10
             *
             * 557,466 music voice-frames heard and none lost; 377,768 effect
             * voice-frames produced correctly and thrown away. The title's 3D
             * positional voices -- its sound effects -- are routed to bins 6
             * to 10 by the guest's own V0BIN..V3BIN, and music on 2D voices
             * lands in bins 0 and 1, which is why the music was always
             * audible and no effect ever was. Every instrument upstream of
             * this line read healthy.
             *
             * Gating the HRTF submix override was tried first and did not fix
             * it, so the defect is the width of this mixdown and nothing else.
             *
             * Even bins left, odd bins right, which preserves the stereo
             * pairing the guest set up -- bins 6/7 and 8/9 arrive with matched
             * counts. This is not what a real EP does; it is the cheapest
             * mixdown that stops discarding audio. */
            float left, right;
            if (mcpx_apu_mixdown_all() && mcpx_apu_mixdown_speakers()) {
                /* Speaker-role stereo downmix without GP DSP emulation:
                 *   0..5 : 2D speaker bed (FL/FR unity, C and BL/BR at -3 dB).
                 *   6..9 : 3D HRTF bed (FL/FR unity, BL/BR at -3 dB), DC-blocked
                 *          (~12 Hz HPF) and soft-compressed as a stereo-linked bus
                 *          so stacked explosions/thrusters stay bounded without
                 *          ducking the 2D soundtrack or emitting subsonic offsets.
                 *   10..31: I3DL2 reverb and aux FX sends are excluded from dry
                 *          speaker summing (they carry occluded/wet-only voices
                 *          that hardware diffuses in the GP DSP).
                 * Finally, a stereo-linked peak limiter prevents digital hard
                 * clipping while keeping L/R balance intact. */
                const float g = 0.70710678f;
                const float bed_l = mixbins[0][i] + g * (mixbins[2][i] + mixbins[4][i]);
                const float bed_r = mixbins[1][i] + g * (mixbins[2][i] + mixbins[5][i]);
                float sfx_l = mixbins[6][i] + g * mixbins[8][i];
                float sfx_r = mixbins[7][i] + g * mixbins[9][i];

                /* 12 Hz 1st-order DC blocker on 3D bus only (keeps 2D bins linear). */
                const float dc_r = 0.9984f;
                float hp_l = sfx_l - d->dsp_3d_dc_in[0] + dc_r * d->dsp_3d_dc_out[0];
                float hp_r = sfx_r - d->dsp_3d_dc_in[1] + dc_r * d->dsp_3d_dc_out[1];
                if (fabsf(hp_l) < 1e-18f) hp_l = 0.0f;
                if (fabsf(hp_r) < 1e-18f) hp_r = 0.0f;
                d->dsp_3d_dc_in[0] = sfx_l; d->dsp_3d_dc_out[0] = hp_l;
                d->dsp_3d_dc_in[1] = sfx_r; d->dsp_3d_dc_out[1] = hp_r;
                sfx_l = hp_l;
                sfx_r = hp_r;

                /* Stereo-linked 3D bus soft compressor/limiter (~120 ms release). */
                float p3 = fmaxf(fabsf(sfx_l), fabsf(sfx_r));
                d->dsp_3d_env = (p3 > d->dsp_3d_env)
                    ? p3
                    : d->dsp_3d_env * 0.9998264f;
                if (d->dsp_3d_env < 1e-12f) d->dsp_3d_env = 0.0f;
                if (d->dsp_3d_env > 0.45f) {
                    float target = 0.45f + (d->dsp_3d_env - 0.45f) * 0.22f;
                    if (target > 0.68f) target = 0.68f;
                    float g3 = target / d->dsp_3d_env;
                    sfx_l *= g3;
                    sfx_r *= g3;
                }

                left  = bed_l + sfx_l;
                right = bed_r + sfx_r;

                /* Stereo-linked master peak limiter (~100 ms release at 48 kHz). */
                float mp = fmaxf(fabsf(left), fabsf(right));
                d->dsp_master_env = (mp > d->dsp_master_env)
                    ? mp
                    : d->dsp_master_env * 0.9997917f;
                if (d->dsp_master_env < 1e-12f) d->dsp_master_env = 0.0f;
                if (d->dsp_master_env > 0.95f) {
                    float gm = 0.95f / d->dsp_master_env;
                    left  *= gm;
                    right *= gm;
                }
            } else if (mcpx_apu_mixdown_all()) {
                dsp_reset_mixdown_state(d);
                left = 0.0f;
                right = 0.0f;
                for (int b = 0; b < NUM_MIXBINS; ++b) {
                    if (b & 1) right += mixbins[b][i];
                    else       left  += mixbins[b][i];
                }
            } else {
                dsp_reset_mixdown_state(d);
                left = mixbins[0][i];
                right = mixbins[1][i];
            }
            /* Clamp to [-1, 1] range */
            if (left > 1.0f) left = 1.0f;
            if (left < -1.0f) left = -1.0f;
            if (right > 1.0f) right = 1.0f;
            if (right < -1.0f) right = -1.0f;

            /* Convert to 16-bit and write (not accumulate) into frame buffer.
             * Each of the 8 sub-frames writes its own 32-sample slice. */
            d->monitor.frame_buf[off + i][0] = (int16_t)(left * 32767.0f);
            d->monitor.frame_buf[off + i][1] = (int16_t)(right * 32767.0f);
        }
    } else {
        dsp_reset_mixdown_state(d);
    }

    g_dbg.gp.cycles = 0;
    g_dbg.ep.cycles = 0;
}
