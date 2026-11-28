#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <math.h>
#include "../src/overlay_menu.h"
#include "../src/xnet_hle.h"

#ifndef _WIN32
void xbox_FramebufferWindowLockOverlay(void) {}
void xbox_FramebufferWindowUnlockOverlay(void) {}
#endif

void xbox_InputKeysClear(void) {}
void mkb_apply_live_config(double sens, double sens_x, double sens_y, double dz, int smooth, int invert_y, long full)
{
    (void)sens; (void)sens_x; (void)sens_y; (void)dz; (void)smooth; (void)invert_y; (void)full;
}
void xbox_apu_set_volume(int percent) { (void)percent; }
void xbox_apu_set_muted(int muted) { (void)muted; }
void gpu_world_get_telemetry(double *fps, double *ms, uint32_t *rs, uint32_t *d, uint64_t *tot)
{
    if (fps) *fps = 60.0;
    if (ms) *ms = 16.6;
    if (rs) *rs = 2;
    if (d) *d = 100;
    if (tot) *tot = 1000;
}
void xnet_hle_get_status(XNetHleStatus *out)
{
    if (out) memset(out, 0, sizeof(*out));
}

int main(void)
{
    printf("--- Running Overlay Widgets & Navigation State Machine Unit Tests ---\n");

    /* 1. Initial State & Toggle */
    assert(!overlay_is_open());
    overlay_toggle();
    assert(overlay_is_open());
    printf("  [PASS] overlay_toggle\n");

    /* 2. Tab Navigation (Display -> Controls -> Audio/Sys -> Network -> Display) */
    overlay_next_tab(); // Display -> Controls
    overlay_next_tab(); // Controls -> Telemetry
    overlay_next_tab(); // Telemetry -> Network
    overlay_next_tab(); // Network -> Display
    overlay_prev_tab(); // Display -> Network
    overlay_next_tab(); // Network -> Display
    printf("  [PASS] overlay tab switching\n");

    /* 3. Row Navigation & Value Adjustment */
    OverlayConfig *cfg = overlay_get_config();
    assert(cfg != NULL);

    // In Display Tab, Row 0 is Resolution Scale (1..4)
    cfg->res_scale = 2;
    overlay_adjust_value(1);
    assert(cfg->res_scale == 3);
    overlay_adjust_value(-1);
    assert(cfg->res_scale == 2);
    printf("  [PASS] overlay_adjust_value on Display tab\n");

    // Switch to Controls Tab
    overlay_next_tab();
    // Row 0 is Mouse Sensitivity (0.1..5.0)
    cfg->mouse_sens = 1.5f;
    overlay_adjust_value(1); // +0.1f
    assert(fabsf(cfg->mouse_sens - 1.6f) < 0.01f);
    overlay_adjust_value(-2); // -0.2f
    assert(fabsf(cfg->mouse_sens - 1.4f) < 0.01f);
    printf("  [PASS] overlay_adjust_value on Controls tab\n");

    // Switch to Audio / Sys Tab: Row 0 volume, Row 1 mute
    overlay_next_tab();
    cfg->audio_volume = 80;
    overlay_adjust_value(-1); // -5%
    assert(cfg->audio_volume == 75);
    overlay_navigate(1);
    cfg->audio_mute = 0;
    overlay_adjust_value(1);
    assert(cfg->audio_mute == 1);
    printf("  [PASS] overlay_adjust_value on Audio/Sys tab\n");

    // Switch to Network Tab: Row 0 loopback port offset
    overlay_next_tab();
    cfg->net_port_base = 0;
    overlay_adjust_value(1);
    assert(cfg->net_port_base == 1000);
    printf("  [PASS] overlay_adjust_value on Network tab\n");

    /* 4. Mouse click hit-testing & Reset Defaults button */
    overlay_on_mouse_click(300 + 250, 140 + 440 - 30, true); // Click [ RESET DEFAULTS ]
    overlay_on_mouse_click(300 + 250, 140 + 440 - 30, false);
    assert(cfg->audio_volume == 100 && cfg->net_port_base == 0);
    // Click on Tab 0 (Display) at (mx + 50, my + 45) -> (300 + 50, 140 + 45) = (350, 185)
    overlay_on_mouse_click(350, 185, true);
    overlay_on_mouse_click(350, 185, false);

    // Click [CLOSE (ESC)] button at (mx + mw - 80, my + mh - 30) = (300 + 680 - 80, 140 + 440 - 30) = (900, 550)
    overlay_on_mouse_click(900, 550, true);
    overlay_on_mouse_click(900, 550, false);
    assert(!overlay_is_open());
    printf("  [PASS] overlay_on_mouse_click close\n");

    printf("All Overlay Widgets & Navigation tests passed!\n");
    return 0;
}
