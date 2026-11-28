/**
 * Show the guest framebuffer in a window: the POSIX half of fb_present.c.
 *
 * fb_present.c is Win32 GDI and runs its window on a thread of its own. That
 * cannot work on macOS, where AppKit -- and so SDL's video and event pump --
 * only runs on the process main thread, and the guest would otherwise own
 * that thread for the whole run. So the shape is inverted here:
 *
 *   process main thread   SDL window, the one SDL event loop, the presents
 *   "guest-main" pthread  the boot sequence and the recompiled entry point
 *
 * A title opts in by handing its boot sequence to xbox_HostWindowMain()
 * from main(). With RECOMP_FB_WINDOW set (the same switch as the Win32
 * window) it opens the window, starts the guest on a pthread with at least
 * the main thread's stack and, on macOS, its QoS, and pumps events and
 * presents until the guest returns or the window is closed. Without it, or
 * with RECOMP_HEADLESS=1, no display, or SDL video failing, the guest runs
 * on the calling thread exactly as before.
 *
 * Frames come from the executor's flip (xbox_FramebufferWindowPresent, on
 * the executor's thread). The flip copies the finished surface into a free
 * slot of three and publishes it with an index swap under a mutex held for a
 * few instructions, so the executor never waits for the window and the
 * window never reads guest memory the rasteriser may be writing. The surface
 * format is the GDI window's: 640x480, bpp from pitch / 640, 2 = R5G6B5,
 * 4 = X8R8G8B8. Before the first flip the window reads the AvSetDisplayMode
 * surface directly, as the GDI window does, for a title that never flips.
 *
 * Closing the window ends the process: the window owns the main thread, and
 * lifted code cannot be stopped mid-flight. atexit handlers still run.
 *
 * Knobs: RECOMP_PRESENT_VSYNC=0 presents without waiting for the display;
 * RECOMP_WINDOW_SCALE=<n> sizes the window (default 2);
 * RECOMP_FULLSCREEN=1 starts in borderless desktop fullscreen.
 */
#if !defined(_WIN32)

#include <SDL.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#include "video_player.h"
#include "keyboard.h"
#include "keyboard_sdl.h"     /* src/input: keys into the pad stand-in */
#include "mkb_input.h"
#include "xinput_xbox.h"

extern bool overlay_is_open(void);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) void overlay_set_open(bool open) { (void)open; }
__attribute__((weak)) void overlay_toggle(void) {}
__attribute__((weak)) void overlay_set_mouse_pos(int mouse_x, int mouse_y) { (void)mouse_x; (void)mouse_y; }
__attribute__((weak)) void overlay_on_mouse_click(int mouse_x, int mouse_y, bool down) { (void)mouse_x; (void)mouse_y; (void)down; }
__attribute__((weak)) void overlay_navigate(int delta_row) { (void)delta_row; }
__attribute__((weak)) void overlay_adjust_value(int delta) { (void)delta; }
__attribute__((weak)) void overlay_activate(void) {}
__attribute__((weak)) void overlay_next_tab(void) {}
__attribute__((weak)) void overlay_prev_tab(void) {}
#else
extern void overlay_set_open(bool open);
extern void overlay_toggle(void);
extern void overlay_set_mouse_pos(int mouse_x, int mouse_y);
extern void overlay_on_mouse_click(int mouse_x, int mouse_y, bool down);
extern void overlay_navigate(int delta_row);
extern void overlay_adjust_value(int delta);
extern void overlay_activate(void);
extern void overlay_next_tab(void);
extern void overlay_prev_tab(void);
#endif

extern ptrdiff_t xbox_GetMemoryOffset(void);
extern int xbox_Nv2aAckStop(void);

#define FB_W 640u
#define FB_H 480u

/* ── Handoff: three slots, one each for writer, reader and the ready frame ── */

struct fb_slot {
    uint8_t *px;
    size_t   cap;
    uint32_t bpp;
};

/* What the window takes from SDL, and gives back on every way out. */
#define FBWIN_SDL_SUBSYSTEMS \
    (SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER)

static struct fb_slot  s_slot[3];
static int             s_back = 0, s_ready = 1, s_front = 2;
static uint64_t        s_ready_seq;          /* frames published */
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int    s_running;            /* window up: flips copy */
static Uint32          s_frame_event;        /* wakes the main loop */
static volatile int    s_wake_pending;
static volatile int    s_in_present;         /* executor inside Present */
static volatile uint32_t s_fb_va, s_fb_pitch; /* AvSetDisplayMode surface */

/* Counted at the flip, read once a second for the title bar. */
static uint64_t s_flips;
static uint32_t s_frame_draws;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch)
{
    s_fb_va = fb_va;
    if (pitch)
        s_fb_pitch = pitch;
}

/* ponytail: the SDL window shows the surface unscaled; 2x2 anti-aliased
 * surfaces (#162) come through at twice the height until it honours this. */
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }

/* The window is opened by xbox_HostWindowMain, on the main thread. */
void xbox_FramebufferWindowStart(void) {}

/* The back slot is filled: make it the ready one. An unshown ready frame is
 * overwritten (dropped), never waited for. */
static void publish(uint32_t bpp)
{
    s_slot[s_back].bpp = bpp;          /* only this thread touches s_back */
    pthread_mutex_lock(&s_lock);
    {
        int t = s_ready;
        s_ready = s_back;
        s_back = t;
        s_ready_seq++;
    }
    pthread_mutex_unlock(&s_lock);

    /* Wake the main loop, once per batch of frames it has not looked at. */
    if (!__atomic_exchange_n(&s_wake_pending, 1, __ATOMIC_ACQ_REL)) {
        SDL_Event ev;
        memset(&ev, 0, sizeof ev);
        ev.type = s_frame_event;
        /* Not queued (full, or filtered): clear the latch, or no frame
         * would wake the loop again before its timeout. */
        if (SDL_PushEvent(&ev) <= 0)
            __atomic_store_n(&s_wake_pending, 0, __ATOMIC_RELEASE);
    }
}

static void present_copy(uint32_t fb_va, uint32_t pitch)
{
    struct fb_slot *s = &s_slot[s_back];
    const uint8_t *src;
    uint32_t bpp = pitch / FB_W, y;
    size_t need;

    if (bpp != 2 && bpp != 4)
        return;
    need = (size_t)FB_W * FB_H * bpp;
    if (s->cap < need) {
        uint8_t *n = (uint8_t *)realloc(s->px, need);
        if (!n)
            return;
        s->px = n;
        s->cap = need;
    }
    src = (const uint8_t *)((uintptr_t)fb_va + xbox_GetMemoryOffset());
    for (y = 0; y < FB_H; y++)
        memcpy(s->px + (size_t)y * FB_W * bpp, src + (size_t)y * pitch,
               (size_t)FB_W * bpp);
    publish(bpp);
}

/* Called by the pushbuffer executor when the title flips. */
void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch)
{
    /* Dekker-style handshake with the close path: each side stores its own
     * flag and then loads the other's, all seq_cst, so either the window sees
     * this present in flight or this present sees the window closing. */
    if (!__atomic_load_n(&s_running, __ATOMIC_SEQ_CST) || !fb_va || !pitch)
        return;
    __atomic_add_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_running, __ATOMIC_SEQ_CST))
        present_copy(fb_va, pitch);
    __atomic_sub_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
}

static SDL_Window   *s_sdl_win = NULL;
static SDL_GLContext s_gl_ctx  = NULL;
static volatile int  s_direct_present_active = 0;
static volatile int  s_screenshot_req = 0;
static volatile uint32_t s_win_w = FB_W, s_win_h = FB_H;
static volatile uint32_t s_draw_w = FB_W, s_draw_h = FB_H;
static pthread_mutex_t s_title_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t s_overlay_lock = PTHREAD_MUTEX_INITIALIZER;
static char          s_pending_title[192];
static volatile int  s_title_dirty = 0;

void *xbox_FramebufferWindowGetHwnd(void)
{
    return (void *)s_sdl_win;
}

int xbox_FramebufferWindowGetGL(void **out_win, void **out_ctx)
{
    if (!__atomic_load_n(&s_running, __ATOMIC_SEQ_CST) || !s_sdl_win || !s_gl_ctx)
        return 0;
    if (out_win) *out_win = (void *)s_sdl_win;
    if (out_ctx) *out_ctx = (void *)s_gl_ctx;
    return 1;
}

void xbox_FramebufferWindowGetDrawableSize(uint32_t *w, uint32_t *h)
{
    uint32_t dw = __atomic_load_n(&s_draw_w, __ATOMIC_RELAXED);
    uint32_t dh = __atomic_load_n(&s_draw_h, __ATOMIC_RELAXED);
    if (w) *w = dw ? dw : FB_W;
    if (h) *h = dh ? dh : FB_H;
}

void xbox_FramebufferWindowDirectActive(int active)
{
    __atomic_store_n(&s_direct_present_active, active ? 1 : 0, __ATOMIC_SEQ_CST);
}

void xbox_FramebufferWindowLockOverlay(void)
{
    pthread_mutex_lock(&s_overlay_lock);
}

void xbox_FramebufferWindowUnlockOverlay(void)
{
    pthread_mutex_unlock(&s_overlay_lock);
}

int xbox_FramebufferWindowConsumeScreenshot(void)
{
    return __atomic_exchange_n(&s_screenshot_req, 0, __ATOMIC_SEQ_CST);
}

void xbox_FramebufferWindowSetTitleText(const char *title)
{
    if (!title)
        return;
    pthread_mutex_lock(&s_title_lock);
    snprintf(s_pending_title, sizeof s_pending_title, "%s", title);
    s_title_dirty = 1;
    pthread_mutex_unlock(&s_title_lock);
}

/* Title bar: "<XBE title> | FPS: n | draws: n", as the GDI window shows it.
 * Written by the loader and the flip, read once a second by the main
 * thread; a torn read shows one stale value for a second. */
static char s_title[128] = "Xbox Recomp";

void xbox_FramebufferWindowSetTitle(const uint16_t *name, int max_chars)
{
    char buf[sizeof s_title];
    size_t o = 0;
    int i;

    /* UTF-16 (the certificate's title) to UTF-8 for SDL. BMP only: a lone
     * surrogate becomes '?'. */
    for (i = 0; i < max_chars && name[i]; i++) {
        uint32_t c = name[i];
        if (c >= 0xD800 && c <= 0xDFFF)
            c = '?';
        if (c < 0x80) {
            if (o + 1 >= sizeof buf) break;
            buf[o++] = (char)c;
        } else if (c < 0x800) {
            if (o + 2 >= sizeof buf) break;
            buf[o++] = (char)(0xC0 | (c >> 6));
            buf[o++] = (char)(0x80 | (c & 0x3F));
        } else {
            if (o + 3 >= sizeof buf) break;
            buf[o++] = (char)(0xE0 | (c >> 12));
            buf[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            buf[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    if (o) {
        buf[o] = 0;
        memcpy(s_title, buf, o + 1);
    }
}

void xbox_FramebufferWindowFrameStats(uint32_t draws)
{
    __atomic_add_fetch(&s_flips, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&s_frame_draws, draws, __ATOMIC_RELAXED);
}

/* ── The guest thread ─────────────────────────────────────────────────── */

static int (*s_guest_main)(void);
static volatile int s_guest_rc;
static Uint32 s_guest_done_event;

static void *guest_thread(void *arg)
{
    SDL_Event ev;

    (void)arg;
    s_guest_rc = s_guest_main();
    memset(&ev, 0, sizeof ev);
    ev.type = s_guest_done_event;
    SDL_PushEvent(&ev);
    return NULL;
}

static int start_guest(void)
{
    pthread_attr_t attr;
    pthread_t th;
    struct rlimit rl;
    size_t stack = 64u << 20;
    int rc;

    /* At least the main thread's stack (8 MB by default), and generously
     * more: lifted code recurses on the native stack. */
    if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY
            && rl.rlim_cur > stack)
        stack = (size_t)rl.rlim_cur;

    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack);
#if defined(__APPLE__)
    /* Same scheduling class as the thread it replaces, so moving the guest
     * off the main thread does not move it to the efficiency cores. */
    {
        qos_class_t qos;
        int rel;
        if (pthread_get_qos_class_np(pthread_self(), &qos, &rel) == 0
                && qos != QOS_CLASS_UNSPECIFIED)
            pthread_attr_set_qos_class_np(&attr, qos, rel);
    }
#endif
    rc = pthread_create(&th, &attr, guest_thread, NULL);
    pthread_attr_destroy(&attr);
    if (rc != 0)
        return 0;
    pthread_detach(th);
    return 1;
}

/* ── The window, on the process main thread ───────────────────────────── */

static int env_on(const char *name)
{
    const char *e = getenv(name);
    return e && *e && *e != '0';
}

static double parse_aspect_ratio(void)
{
    const char *a = getenv("RECOMP_ASPECT");
    if (!a || !*a)
        return 0.0;
    if (!strcmp(a, "16:9") || !strcmp(a, "widescreen") || !strcmp(a, "16/9"))
        return 16.0 / 9.0;
    if (!strcmp(a, "16:10") || !strcmp(a, "16/10"))
        return 16.0 / 10.0;
    if (!strcmp(a, "21:9") || !strcmp(a, "21/9") || !strcmp(a, "ultrawide"))
        return 21.0 / 9.0;
    if (!strcmp(a, "32:9") || !strcmp(a, "32/9") || !strcmp(a, "superultrawide"))
        return 32.0 / 9.0;
    if (!strcmp(a, "4:3") || !strcmp(a, "4/3"))
        return 4.0 / 3.0;
    return 0.0;
}

static void update_window_sizes(SDL_Window *win, int use_gl)
{
    int ww = 0, wh = 0, dw = 0, dh = 0;
    SDL_GetWindowSize(win, &ww, &wh);
    if (use_gl)
        SDL_GL_GetDrawableSize(win, &dw, &dh);
    else {
        dw = ww;
        dh = wh;
    }
    if (ww > 0) __atomic_store_n(&s_win_w, (uint32_t)ww, __ATOMIC_RELAXED);
    if (wh > 0) __atomic_store_n(&s_win_h, (uint32_t)wh, __ATOMIC_RELAXED);
    if (dw > 0) __atomic_store_n(&s_draw_w, (uint32_t)dw, __ATOMIC_RELAXED);
    if (dh > 0) __atomic_store_n(&s_draw_h, (uint32_t)dh, __ATOMIC_RELAXED);
}

static void scale_mouse_to_drawable(int mx, int my, int *out_x, int *out_y)
{
    uint32_t ww = __atomic_load_n(&s_win_w, __ATOMIC_RELAXED);
    uint32_t wh = __atomic_load_n(&s_win_h, __ATOMIC_RELAXED);
    uint32_t dw = __atomic_load_n(&s_draw_w, __ATOMIC_RELAXED);
    uint32_t dh = __atomic_load_n(&s_draw_h, __ATOMIC_RELAXED);
    if (ww > 0 && wh > 0 && dw > 0 && dh > 0 && (ww != dw || wh != dh)) {
        *out_x = (int)((double)mx * (double)dw / (double)ww + 0.5);
        *out_y = (int)((double)my * (double)dh / (double)wh + 0.5);
    } else {
        *out_x = mx;
        *out_y = my;
    }
}

static void toggle_sdl_fullscreen(SDL_Window *win)
{
    Uint32 flags = SDL_GetWindowFlags(win);
    int is_fs = (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) != 0;
    SDL_SetWindowFullscreen(win, is_fs ? 0u : SDL_WINDOW_FULLSCREEN_DESKTOP);
}

int xbox_HostWindowMain(int (*guest_main)(void))
{
    SDL_Window *win = NULL;
    SDL_Renderer *ren = NULL;
    SDL_GLContext gl_ctx = NULL;
    SDL_Texture *tex = NULL;
    uint32_t tex_bpp = 0;
    uint64_t shown_seq = 0, t_title = 0, flips_title = 0;
    const char *e;
    int vsync, scale, quit = 0, guest_done = 0, dirty = 1;
    int want_direct_gl = 0, rel_mouse_active = 0;
    double aspect;

    /* Ctrl-C and SIGTERM keep their default meaning; SDL would turn them
     * into an SDL_QUIT that a headless run never reads. Set before the
     * headless return: audio and input start SDL subsystems there too. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!env_on("RECOMP_FB_WINDOW") || env_on("RECOMP_HEADLESS"))
        return guest_main();

    e = getenv("RECOMP_WINDOW_TITLE");
    if (e && *e)
        snprintf(s_title, sizeof s_title, "%s", e);

    e = getenv("RECOMP_PRESENT_VSYNC");
    vsync = e ? env_on("RECOMP_PRESENT_VSYNC") : 0;
    e = getenv("RECOMP_WINDOW_SCALE");
    scale = e ? atoi(e) : 2;
    if (scale < 1 || scale > 8)
        scale = 2;
    aspect = parse_aspect_ratio();

#ifdef BF2_ENABLE_OPENGL
    {
        const char *gw = getenv("RECOMP_GPU_WORLD");
        const char *dp = getenv("RECOMP_DIRECT_PRESENT");
        int gpu_world_ok = (!gw || !*gw || gw[0] != '0');
        int direct_ok    = (!dp || !*dp || dp[0] != '0');
        want_direct_gl = gpu_world_ok && direct_ok;
    }
#endif

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "nearest");
    if (SDL_Init(FBWIN_SDL_SUBSYSTEMS) != 0) {
        fprintf(stderr, "  [FBWIN] SDL video unavailable (%s); running headless\n",
                SDL_GetError());
        return guest_main();
    }

    int init_w = (int)FB_W * scale;
    int init_h = aspect > 0.0 ? (int)((double)init_w / aspect + 0.5) : (int)FB_H * scale;
    {
        SDL_Rect bounds;
        if (SDL_GetDisplayUsableBounds(0, &bounds) == 0 && bounds.w > 0 && bounds.h > 0) {
            while (scale > 1 && (init_w > bounds.w || init_h > bounds.h)) {
                scale--;
                init_w = (int)FB_W * scale;
                init_h = aspect > 0.0 ? (int)((double)init_w / aspect + 0.5) : (int)FB_H * scale;
            }
        }
    }

    /* Honor the same fullscreen environment setting as the Windows presenter. */
    Uint32 window_flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
    if (env_on("RECOMP_FULLSCREEN"))
        window_flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;

    if (want_direct_gl) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
        SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
        win = SDL_CreateWindow(s_title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                               init_w, init_h, window_flags | SDL_WINDOW_OPENGL);
        if (win) {
            gl_ctx = SDL_GL_CreateContext(win);
            if (gl_ctx) {
                /* Detach from main thread so the NV2A render thread can bind cleanly */
                SDL_GL_MakeCurrent(win, NULL);
                s_gl_ctx = gl_ctx;
                fprintf(stderr, "  [FBWIN] framebuffer window open (%dx%d, SDL OpenGL direct,"
                        " vsync %s); guest runs on a pthread\n",
                        init_w, init_h, vsync ? "on" : "off");
            } else {
                fprintf(stderr, "  [FBWIN] OpenGL 4.3 unavailable (%s); using SDL renderer\n",
                        SDL_GetError());
                SDL_DestroyWindow(win);
                win = NULL;
            }
        }
    }

    if (!win) {
        win = SDL_CreateWindow(s_title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                               init_w, init_h, window_flags);
        ren = win ? SDL_CreateRenderer(win, -1,
                                       vsync ? SDL_RENDERER_PRESENTVSYNC : 0)
                  : NULL;
        if (!ren) {
            fprintf(stderr, "  [FBWIN] SDL window/renderer failed (%s); running headless\n",
                    SDL_GetError());
            if (win)
                SDL_DestroyWindow(win);
            SDL_QuitSubSystem(FBWIN_SDL_SUBSYSTEMS);
            return guest_main();
        }
        SDL_RenderSetLogicalSize(ren, (int)FB_W, (int)FB_H);
        {
            SDL_RendererInfo ri;
            if (SDL_GetRendererInfo(ren, &ri) == 0)
                fprintf(stderr, "  [FBWIN] framebuffer window open (%ux%u, SDL %s renderer,"
                        " vsync %s); guest runs on a pthread\n",
                        FB_W, FB_H, ri.name, vsync ? "on" : "off");
        }
    }

    s_sdl_win = win;
    update_window_sizes(win, s_gl_ctx != NULL);

    s_guest_done_event = SDL_RegisterEvents(2);
    if (s_guest_done_event == (Uint32)-1) {
        fprintf(stderr, "  [FBWIN] SDL_RegisterEvents failed; running headless\n");
        s_sdl_win = NULL;
        s_gl_ctx = NULL;
        if (gl_ctx) SDL_GL_DeleteContext(gl_ctx);
        if (ren)    SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        SDL_QuitSubSystem(FBWIN_SDL_SUBSYSTEMS);
        return guest_main();
    }
    s_frame_event = s_guest_done_event + 1;
    s_guest_main = guest_main;
    /* This thread pumps SDL events from here on, which also updates the
     * game controllers; the input layer then only reads them. */
    xbox_InputSetMainPump(1);
    xbox_InputSdlInit();
    mkb_feed_focus(1);
    s_running = 1;
    if (!start_guest()) {
        fprintf(stderr, "  [FBWIN] cannot start the guest thread; running headless\n");
        s_running = 0;
        s_sdl_win = NULL;
        s_gl_ctx = NULL;
        xbox_InputSetMainPump(0);
        if (gl_ctx) SDL_GL_DeleteContext(gl_ctx);
        if (ren)    SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        SDL_QuitSubSystem(FBWIN_SDL_SUBSYSTEMS);
        return guest_main();
    }

    while (!quit && !guest_done) {
        SDL_Event ev;
        uint64_t seq, now;
        const uint8_t *px = NULL;
        uint32_t bpp = 0, pitch = 0;
        int direct_active = __atomic_load_n(&s_direct_present_active, __ATOMIC_RELAXED);

        /* Before the first flip, poll at the display rate: the window then
         * reads the display surface itself. After, the flip's event wakes
         * the loop. */
        if (SDL_WaitEventTimeout(&ev, direct_active ? 8 : (shown_seq ? 100 : 16))) {
            xbox_FramebufferWindowLockOverlay();
            do {
                if (ev.type == SDL_QUIT) {
                    quit = 1;
                } else if (ev.type == s_guest_done_event) {
                    guest_done = 1;
                } else if (ev.type == s_frame_event) {
                    __atomic_store_n(&s_wake_pending, 0, __ATOMIC_RELEASE);
                } else if (ev.type == SDL_WINDOWEVENT) {
                    if (ev.window.event == SDL_WINDOWEVENT_EXPOSED ||
                        ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
                        ev.window.event == SDL_WINDOWEVENT_RESIZED) {
                        update_window_sizes(win, s_gl_ctx != NULL);
                        dirty = 1;
                    } else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
                        mkb_feed_focus(1);
                    } else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                        mkb_feed_focus(0);
                    }
                    xbox_InputSdlEvent(&ev);
                } else if (ev.type == SDL_KEYDOWN) {
                    SDL_Keycode sym = ev.key.keysym.sym;
                    Uint16 mod = ev.key.keysym.mod;
                    int rep = ev.key.repeat != 0;

                    if (direct_active && !rep && (sym == SDLK_F1 || sym == SDLK_HOME)) {
                        bool was_open = overlay_is_open();
                        overlay_toggle();
                        if (!was_open && overlay_is_open()) {
                            xbox_InputKeysClear();
                            mkb_keys_clear();
                        }
                        continue;
                    }
                    if (!rep && (sym == SDLK_F11 || (sym == SDLK_RETURN && (mod & KMOD_ALT)))) {
                        toggle_sdl_fullscreen(win);
                        continue;
                    }
                    if (!rep && sym == SDLK_F12) {
                        __atomic_store_n(&s_screenshot_req, 1, __ATOMIC_SEQ_CST);
                        continue;
                    }

                    if (overlay_is_open()) {
                        if (sym == SDLK_UP)          overlay_navigate(-1);
                        else if (sym == SDLK_DOWN)   overlay_navigate(1);
                        else if (sym == SDLK_LEFT)   overlay_adjust_value(-1);
                        else if (sym == SDLK_RIGHT)  overlay_adjust_value(1);
                        else if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER || sym == SDLK_SPACE)
                            overlay_activate();
                        else if (sym == SDLK_TAB) {
                            if (mod & KMOD_SHIFT) overlay_prev_tab();
                            else                  overlay_next_tab();
                        } else if (sym == SDLK_ESCAPE) {
                            overlay_set_open(false);
                        }
                        continue;
                    }

                    xbox_InputSdlEvent(&ev);
                    {
                        int vk = xbox_InputSdlKeyToVk((int)sym);
                        int svk = xbox_InputSdlKeyToSideVk((int)sym);
                        if (vk)  mkb_feed_key(vk, 1);
                        if (svk) mkb_feed_key(svk, 1);
                    }
                } else if (ev.type == SDL_KEYUP) {
                    SDL_Keycode sym = ev.key.keysym.sym;
                    xbox_InputSdlEvent(&ev);
                    if (!overlay_is_open()) {
                        int vk = xbox_InputSdlKeyToVk((int)sym);
                        int svk = xbox_InputSdlKeyToSideVk((int)sym);
                        if (vk)  mkb_feed_key(vk, 0);
                        if (svk) mkb_feed_key(svk, 0);
                    }
                } else if (ev.type == SDL_MOUSEMOTION) {
                    if (overlay_is_open()) {
                        int sx, sy;
                        scale_mouse_to_drawable(ev.motion.x, ev.motion.y, &sx, &sy);
                        overlay_set_mouse_pos(sx, sy);
                    } else if (rel_mouse_active || (ev.motion.state != 0)) {
                        mkb_feed_mouse_delta(ev.motion.xrel, ev.motion.yrel);
                    }
                } else if (ev.type == SDL_MOUSEBUTTONDOWN || ev.type == SDL_MOUSEBUTTONUP) {
                    int down = (ev.type == SDL_MOUSEBUTTONDOWN);
                    if (overlay_is_open()) {
                        if (ev.button.button == SDL_BUTTON_LEFT) {
                            int sx, sy;
                            scale_mouse_to_drawable(ev.button.x, ev.button.y, &sx, &sy);
                            overlay_on_mouse_click(sx, sy, down != 0);
                        }
                    } else {
                        xbox_InputSdlEvent(&ev);
                        int mask = 0;
                        if (ev.button.button == SDL_BUTTON_LEFT)        mask = 1;
                        else if (ev.button.button == SDL_BUTTON_RIGHT)  mask = 2;
                        else if (ev.button.button == SDL_BUTTON_MIDDLE) mask = 4;
                        else if (ev.button.button == SDL_BUTTON_X1)     mask = 8;
                        else if (ev.button.button == SDL_BUTTON_X2)     mask = 16;
                        if (mask) mkb_feed_mouse_button(mask, down);
                    }
                } else if (ev.type == SDL_MOUSEWHEEL) {
                    if (!overlay_is_open() && ev.wheel.y != 0)
                        mkb_feed_wheel(ev.wheel.y);
                } else {
                    xbox_InputSdlEvent(&ev);
                }
            } while (SDL_PollEvent(&ev));
            xbox_FramebufferWindowUnlockOverlay();
        }

        /* Sync relative mouse lock on the owning SDL main thread. */
        {
            int want_rel = mkb_wants_relative_mouse();
            if (want_rel != rel_mouse_active) {
                if (SDL_SetRelativeMouseMode(want_rel ? SDL_TRUE : SDL_FALSE) == 0)
                    rel_mouse_active = want_rel;
            }
        }

        /* Apply any pending title change from the render thread cleanly on main thread. */
        if (__atomic_load_n(&s_title_dirty, __ATOMIC_RELAXED)) {
            char tb[192];
            pthread_mutex_lock(&s_title_lock);
            snprintf(tb, sizeof tb, "%s", s_pending_title);
            s_title_dirty = 0;
            pthread_mutex_unlock(&s_title_lock);
            SDL_SetWindowTitle(win, tb);
        }

        direct_active = __atomic_load_n(&s_direct_present_active, __ATOMIC_RELAXED);
        if (!direct_active && ren) {
            pthread_mutex_lock(&s_lock);
            seq = s_ready_seq;
            if (seq != shown_seq) {
                int t = s_front;
                s_front = s_ready;
                s_ready = t;
            }
            pthread_mutex_unlock(&s_lock);

            if (seq != shown_seq) {
                shown_seq = seq;
                px = s_slot[s_front].px;
                bpp = s_slot[s_front].bpp;
                pitch = FB_W * bpp;
            } else if (!shown_seq && s_fb_va && s_fb_pitch) {
                /* No flip yet: the display surface, as the GDI window reads it. */
                bpp = s_fb_pitch / FB_W;
                pitch = s_fb_pitch;
                if (bpp == 2 || bpp == 4)
                    px = (const uint8_t *)((uintptr_t)s_fb_va + xbox_GetMemoryOffset());
            }
            if (px) {
                if (!tex || bpp != tex_bpp) {
                    if (tex)
                        SDL_DestroyTexture(tex);
                    tex = SDL_CreateTexture(ren, bpp == 4 ? SDL_PIXELFORMAT_RGB888
                                                          : SDL_PIXELFORMAT_RGB565,
                                            SDL_TEXTUREACCESS_STREAMING,
                                            (int)FB_W, (int)FB_H);
                    tex_bpp = bpp;
                }
                if (tex)
                    SDL_UpdateTexture(tex, NULL, px, (int)pitch);
                dirty = 1;
            }
            if (dirty) {
                dirty = 0;
                SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
                SDL_RenderClear(ren);
                if (tex)
                    SDL_RenderCopy(ren, tex, NULL, NULL);
                SDL_RenderPresent(ren);
            }

            now = now_ms();
            if (now - t_title >= 1000) {
                uint64_t f = __atomic_load_n(&s_flips, __ATOMIC_RELAXED);
                char tb[192];
                snprintf(tb, sizeof tb, "%s | FPS: %.1f | draws: %u", s_title,
                         t_title ? (double)(f - flips_title) * 1000.0 / (double)(now - t_title)
                                 : 0.0,
                         (unsigned)__atomic_load_n(&s_frame_draws, __ATOMIC_RELAXED));
                SDL_SetWindowTitle(win, tb);
                t_title = now;
                flips_title = f;
            }
        }
    }

    /* No present may be mid-publish (it pushes an SDL event) once SDL goes. */
    __atomic_store_n(&s_running, 0, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&s_in_present, __ATOMIC_SEQ_CST))
        sched_yield();
    if (rel_mouse_active)
        SDL_SetRelativeMouseMode(SDL_FALSE);
    fprintf(stderr, "  [FBWIN] %s\n", quit ? "window closed" : "guest returned");
    fflush(stdout);
    fflush(stderr);

    /* The NV2A thread owns the GL context. Wait until it stops submitting
     * before destroying the context and window. If the driver is stuck,
     * leave both resources to process teardown. */
    if (quit && gl_ctx && !guest_done && !xbox_Nv2aAckStop()) {
        fprintf(stderr, "  [FBWIN] NV2A worker did not stop before window teardown\n");
        exit(0);
    }

    s_sdl_win = NULL;
    s_gl_ctx = NULL;
    /* Destroy the window on its owning thread. On window close the guest
     * threads can still use SDL audio and controllers until the process exits. */
    if (tex)
        SDL_DestroyTexture(tex);
    if (ren)
        SDL_DestroyRenderer(ren);
    if (gl_ctx)
        SDL_GL_DeleteContext(gl_ctx);
    SDL_DestroyWindow(win);
    if (quit)
        exit(0);
    SDL_QuitSubSystem(FBWIN_SDL_SUBSYSTEMS);
    return s_guest_rc;
}

#endif /* !_WIN32 */
