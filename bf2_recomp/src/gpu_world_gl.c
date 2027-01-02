/*
 * gpu_world_gl.c - OpenGL 4.3+ Core Hardware NV2A Backend (Linux / POSIX)
 *
 * OpenGL implementation of the NV2A world backend:
 *   - 1x..4x internal HD resolution (RECOMP_RES_SCALE=1..4)
 *   - GLSL JIT vertex programs + register combiners (gpu_shader_jit_gl.c)
 *     plus generic interpreter fallbacks
 *   - Direct S3TC DXT1/3/5 upload, Texture2DArray cubemaps, resident RT reuse
 *     and snapshot feedback copies, 16x anisotropic filtering
 *   - Early-Z SSBO atomic visibility counting + GL_SAMPLES_PASSED fallback
 *   - AMD FidelityFX CAS upscaler + linear present path
 *   - Widescreen aspect ratio viewports (16:9, 16:10, 21:9, 32:9, 4:3, stretch)
 *   - Settings overlay, VSync and FPS limiter
 *   - F12 / RECOMP_SCREENSHOT_DIR BMP captures and live FPS window title
 */
#if !defined(_WIN32)

#if !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include "gpu_world.h"
#include "gpu_shader_jit_gl.h"
#include "overlay_menu.h"
#include "nv2a_world_backend.h"
#include "nv2a_backend.h"
#include "nv2a_vsh_interp.h"
#include "nv2a_combiner.h"

#include <SDL.h>
#include <epoxy/gl.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

extern int  xbox_FramebufferWindowGetGL(void **out_win, void **out_ctx);
extern void xbox_FramebufferWindowGetDrawableSize(uint32_t *w, uint32_t *h);
extern void xbox_FramebufferWindowDirectActive(int active);
extern int  xbox_FramebufferWindowConsumeScreenshot(void);
extern void xbox_FramebufferWindowSetTitleText(const char *title);
extern ptrdiff_t xbox_GetMemoryOffset(void);

enum {
    WIDTH             = NV2A_WORLD_WIDTH,
    HEIGHT            = NV2A_WORLD_HEIGHT,
    MAX_VERTICES      = 262144,
    COLOR_SLOTS       = 4,
    DEPTH_SLOTS       = 2,
    TEXTURE_SLOTS     = 1024,
    SAMPLER_SLOTS     = 64,
    QUERY_SLOTS       = 2048,
    REPORT_EVENTS     = 4096,
    VISIBILITY_SLOTS  = 4096
};

/* Guest samplers occupy units 0–7. Allocation and upload must not disturb them. */
static const GLenum texture_upload_unit = GL_TEXTURE8;

typedef struct {
    float depth;
    uint32_t stencil;
} DepthPixel;

typedef struct {
    uint32_t *host;
    uint32_t width, height;
    uint32_t tex_w, tex_h;
    uint32_t pitch;
    GLuint tex;
    GLuint fbo;
    GLuint depth_attachment;
    bool color_attached;
    int dirty;
    uint32_t rgb_draws;
} ColorSurface;

typedef struct {
    float *host;
    uint8_t *stencil;
    uint32_t stride;
    uint32_t width, height;
    uint32_t tex_w, tex_h;
    GLuint tex;
    GLuint fbo;
    int dirty;
} DepthSurface;

typedef struct {
    uint32_t offset, width, height, pitch, color;
    uint32_t byte_count;
    uint32_t cube, face_stride;
    uint64_t used;
    uint64_t sig0, sig1, sig2, sig3, sig4;
    uint8_t *source;
    size_t capacity;
    GLuint tex;
    int is_cube;
} TextureEntry;

typedef struct {
    uint32_t u, v, border;
    int linear;
    GLuint sampler;
} SamplerEntry;

typedef struct {
    uint32_t ins_count;
    uint32_t vertex_count;
    uint32_t ins_base;
    uint32_t const_base;
    uint32_t vertex_bytes;
    uint32_t stream_mask;
    uint32_t index_count;
    uint32_t words_base;
    float    aa_scale[2];
    float    fog_param[2];
    uint32_t fog_mode;
    float    half_dim[2];
    uint32_t transform_reserved;
} GlVshParams;

typedef struct {
    float    texture_scale[4][4];
    float    fog_color[4];
    uint32_t alpha[4];
    float    half_dim[2];
    uint32_t visibility_slot;
    uint32_t clip_plane_mode;
} GlDrawInfo;

typedef struct {
    GLuint   buf;
    uint32_t capacity;
    uint32_t stride;
    uint32_t write_pos;
    uint32_t last_base;
    uint32_t last_bytes;
    uint8_t *shadow;
    size_t   shadow_size;
} RingSsbo;

enum {
    VISIBILITY_CLEAR       = 0,
    VISIBILITY_SAMPLES     = 1,
    VISIBILITY_VALUE       = 2,
    VISIBILITY_REPORT      = 3,
    VISIBILITY_UAV_SAMPLES = 4
};

typedef struct {
    int kind;
    GLuint query;
    uint32_t value;
    unsigned slot;
    uint8_t *destination;
    uint64_t stamp;
    uint32_t cpu_pixels;
} VisibilityEvent;

static uint8_t s_shadow_vsh_ins[8192];
static uint8_t s_shadow_vsh_const[4096];
static uint8_t s_shadow_vsh_attrs[256];
static uint8_t s_shadow_vsh_defaults[256];

static struct {
    SDL_Window *win;
    SDL_GLContext ctx;
    int inited;
    int failed;
    int has_clip_control;
    int has_s3tc;
    int has_aniso;
    int has_copy_image;

    /* Standalone shader IDs / programs */
    GLuint vs_prexform;      /* id = 1 */
    GLuint vs_vsh_gather;    /* id = 2 */
    GLuint ps_generic;       /* id = 1 */
    GLuint ps_uav;           /* id = 2 */
    GLuint ps_empty;         /* id = 3 */

    GLuint clear_prog;
    GLint  clear_loc_color;
    GLuint blit_prog;
    GLuint present_prog_linear;
    GLuint present_prog_cas;
    GLint  present_loc_tex;

    GLuint world_vao;
    GLuint world_vbo;
    uint32_t world_vbo_cap;
    uint32_t world_vbo_pos;

    GLuint empty_vao;
    GLuint vsh_ibo;
    uint32_t vsh_ibo_cap;
    uint32_t vsh_ibo_pos;

    GLuint ubo_vsh;
    GLuint ubo_combiner;
    GLuint ubo_drawinfo;
    RingSsbo ssbo_ins;
    RingSsbo ssbo_const;
    RingSsbo ssbo_words;
    RingSsbo ssbo_attrs;
    RingSsbo ssbo_defaults;

    GLuint vis_ssbo;
    unsigned vis_next;
    uint32_t vis_counts[VISIBILITY_SLOTS];

    ColorSurface color[COLOR_SLOTS];
    DepthSurface depth[DEPTH_SLOTS];
    GLuint resolve_tex;
    GLuint resolve_fbo;
    GLuint snapshot_tex;
    GLuint snapshot_fbo;
    uint32_t snapshot_w, snapshot_h;
    GLuint upload_tex;
    uint32_t *readback_scratch;
    size_t readback_scratch_cap;
    DepthPixel *depth_scratch;
    size_t depth_scratch_cap;
    uint32_t *decoded;
    size_t decoded_cap;

    TextureEntry textures[TEXTURE_SLOTS];
    SamplerEntry samplers[SAMPLER_SLOTS];
    uint32_t sampler_next;
    GLuint dummy_tex2d;
    GLuint dummy_cube;
    GLuint present_sampler_linear;
    GLuint present_sampler_point;

    GLuint queries[QUERY_SLOTS];
    unsigned query_count;
    VisibilityEvent visibility[REPORT_EVENTS];
    unsigned event_count;
    uint32_t query_pixels;
    int span_active;
    GLuint span_query;

    /* Cached pipeline state */
    GLuint bound_prog;
    GLuint bound_fbo;
    uint32_t bound_vp_w, bound_vp_h;
    uint32_t bound_sc_w, bound_sc_h;
    GLuint bound_tex2d[4];
    GLuint bound_cube[4];
    GLuint bound_samp[4];
    int last_vsync;
    uint32_t last_const_rev;
    int have_combiner;
    GlCombinerConstants last_combiner;
    int have_drawinfo;
    GlDrawInfo last_drawinfo;
    int have_vsh_params;
    GlVshParams last_vsh_params;

    uint64_t draws;
    uint64_t clears;
    uint64_t syncs;
    uint64_t uploads;
    uint64_t reports;
    uint32_t draws_in_frame;
} world;

static double   s_live_fps = 0.0;
static double   s_live_frame_ms = 0.0;
static uint32_t s_last_draws_in_frame = 0;

static int64_t world_ticks_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

enum {
    ASPECT_MODE_AUTO    = 0,
    ASPECT_MODE_16_9    = 1,
    ASPECT_MODE_4_3     = 2,
    ASPECT_MODE_16_10   = 3,
    ASPECT_MODE_21_9    = 4,
    ASPECT_MODE_32_9    = 5,
    ASPECT_MODE_STRETCH = 6
};

static struct {
    int inited;
    int aspect_mode;
    int cas;
    int vsync;
    int show_fps;
    int fps_limit;
    char base_title[128];
} s_present_cfg;

static int parse_aspect_mode(const char *s)
{
    if (!s || !*s)
        return ASPECT_MODE_AUTO;
    if (!strcmp(s, "16:9") || !strcmp(s, "widescreen") || !strcmp(s, "16/9"))
        return ASPECT_MODE_16_9;
    if (!strcmp(s, "4:3") || !strcmp(s, "4/3"))
        return ASPECT_MODE_4_3;
    if (!strcmp(s, "16:10") || !strcmp(s, "16/10"))
        return ASPECT_MODE_16_10;
    if (!strcmp(s, "21:9") || !strcmp(s, "21/9") || !strcmp(s, "ultrawide"))
        return ASPECT_MODE_21_9;
    if (!strcmp(s, "32:9") || !strcmp(s, "32/9") || !strcmp(s, "superultrawide"))
        return ASPECT_MODE_32_9;
    if (!strcmp(s, "stretch") || !strcmp(s, "fill") || !strcmp(s, "full"))
        return ASPECT_MODE_STRETCH;
    return ASPECT_MODE_AUTO;
}

static void present_cfg_ensure_init(void)
{
    if (__atomic_load_n(&s_present_cfg.inited, __ATOMIC_ACQUIRE))
        return;
    const char *e;
    int am = parse_aspect_mode(getenv("RECOMP_ASPECT"));
    e = getenv("RECOMP_CAS");
    int cas = (e && *e) ? (e[0] != '0') : 1;
    e = getenv("RECOMP_PRESENT_VSYNC");
    int vsync = (e && *e && e[0] != '0') ? 1 : 0;
    e = getenv("RECOMP_SHOW_FPS");
    int show_fps = (e && *e && e[0] == '0') ? 0 : 1;
    e = getenv("RECOMP_FPS_LIMIT");
    int fps_lim = (e && *e) ? atoi(e) : 0;
    e = getenv("RECOMP_WINDOW_TITLE");
    snprintf(s_present_cfg.base_title, sizeof s_present_cfg.base_title,
             "%s", (e && *e) ? e : "Star Wars: Battlefront II - Native PC Recomp");
    __atomic_store_n(&s_present_cfg.aspect_mode, am, __ATOMIC_RELAXED);
    __atomic_store_n(&s_present_cfg.cas, cas, __ATOMIC_RELAXED);
    __atomic_store_n(&s_present_cfg.vsync, vsync, __ATOMIC_RELAXED);
    __atomic_store_n(&s_present_cfg.show_fps, show_fps, __ATOMIC_RELAXED);
    __atomic_store_n(&s_present_cfg.fps_limit, fps_lim > 0 ? fps_lim : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_present_cfg.inited, 1, __ATOMIC_RELEASE);
}

static int world_aspect_is_16_9(void)
{
    static int s_169 = -1;
    if (s_169 < 0) {
        const char *e = getenv("RECOMP_ASPECT");
        s_169 = (e && (!strcmp(e, "16:9") || !strcmp(e, "widescreen") || !strcmp(e, "16/9"))) ? 1 : 0;
    }
    return s_169;
}

static uint32_t world_res_scale(void)
{
    static int s_scale = -1;
    if (s_scale < 0) {
        const char *e = getenv("RECOMP_RES_SCALE");
        int s = (e && *e) ? atoi(e) : 2;
        if (s < 1) s = 1;
        if (s > 4) s = 4;
        s_scale = s;
    }
    return (uint32_t)s_scale;
}

static uint32_t surface_scale(uint32_t width, uint32_t height)
{
    return (width == WIDTH && height == HEIGHT) ? world_res_scale() : 1u;
}

static void surface_dims(uint32_t width, uint32_t height, uint32_t *out_w, uint32_t *out_h)
{
    uint32_t s = surface_scale(width, height);
    uint32_t w = width * s;
    uint32_t h = height * s;
    if (s >= 2u && width == WIDTH && height == HEIGHT && world_aspect_is_16_9())
        h = (w * 9u) / 16u;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

static uint32_t scale_dim_to_surface(uint32_t dim, uint32_t surf_dim, uint32_t tex_dim)
{
    if (!surf_dim || surf_dim == tex_dim)
        return dim;
    return (uint32_t)(((uint64_t)dim * tex_dim + surf_dim / 2u) / surf_dim);
}

static uint32_t normalize_vis_pixels(uint32_t pixels)
{
    uint32_t sc = world_res_scale();
    if (sc <= 1u || !pixels)
        return pixels;
    uint32_t tw, th;
    surface_dims(WIDTH, HEIGHT, &tw, &th);
    uint64_t div = (uint64_t)tw * th;
    uint64_t base = (uint64_t)WIDTH * HEIGHT;
    uint32_t out = (uint32_t)(((uint64_t)pixels * base + div / 2u) / div);
    return out ? out : 1u;
}

static int program_has_clip_plane(const Nv2aCombinerProgram *prog)
{
    if (!prog)
        return 0;
    uint32_t sp = prog->registers.stage_program;
    for (int i = 0; i < 4; i++) {
        if (((sp >> (i * 5)) & 31u) == 5u)
            return 1;
    }
    return 0;
}

void gpu_world_get_telemetry(double *out_fps, double *out_frame_ms,
                             uint32_t *out_res_scale, uint32_t *out_draws_in_frame,
                             uint64_t *out_total_draws)
{
    if (out_fps) *out_fps = s_live_fps;
    if (out_frame_ms) *out_frame_ms = s_live_frame_ms;
    if (out_res_scale) *out_res_scale = world_res_scale();
    if (out_draws_in_frame) *out_draws_in_frame = s_last_draws_in_frame;
    if (out_total_draws) *out_total_draws = world.draws;
}

void gpu_world_get_frame_history(float *out_ms, int max_count, int *out_count)
{
    if (out_count) *out_count = 0;
    if (!out_ms || max_count <= 0) return;
    out_ms[0] = (float)(s_live_frame_ms > 0.0 ? s_live_frame_ms : 0.0);
    if (out_count) *out_count = s_live_frame_ms > 0.0 ? 1 : 0;
}

void gpu_world_get_adapter_name(char *out, size_t cap)
{
    if (!out || cap == 0) return;
    strncpy(out, "OpenGL 4.3 Renderer", cap - 1);
    out[cap - 1] = '\0';
}

static int visibility_uav_enabled(void)
{
    static int s_en = -1;
    if (s_en < 0) {
        const char *e = getenv("RECOMP_VISIBILITY_UAV");
        s_en = (!e || (strcmp(e, "0") != 0 && strcmp(e, "cpu") != 0)) ? 1 : 0;
    }
    return s_en;
}

static int visibility_uav_can_handle(const Nv2aRenderState *s)
{
    if (!visibility_uav_enabled())
        return 0;
    if (s->color_mask & 0x01010101u)
        return 0;
    if (s->alpha_test_enable)
        return 0;
    return 1;
}

static volatile int s_occ_mode = -1;

void gpu_world_set_occlusion_conservative(int enabled)
{
    s_occ_mode = enabled ? 1 : 0;
}

void gpu_world_apply_present_config(const char *aspect, int cas, int vsync, int show_fps, int fps_limit)
{
    present_cfg_ensure_init();
    __atomic_store_n(&s_present_cfg.aspect_mode, parse_aspect_mode(aspect), __ATOMIC_RELAXED);
    __atomic_store_n(&s_present_cfg.cas, cas ? 1 : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_present_cfg.vsync, vsync ? 1 : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_present_cfg.show_fps, show_fps ? 1 : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_present_cfg.fps_limit, fps_limit > 0 ? fps_limit : 0, __ATOMIC_RELAXED);
}

static int occlusion_conservative(void)
{
    if (s_occ_mode < 0) {
        const char *e = getenv("RECOMP_OCCLUSION_MODE");
        s_occ_mode = (e && strcmp(e, "conservative") == 0) ? 1 : 0;
    }
    return s_occ_mode;
}

static int regions_overlap(const void *a, size_t a_size, const void *b, size_t b_size)
{
    uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
    if (!a_size || !b_size)
        return 0;
    return x < y ? y - x < a_size : x - y < b_size;
}

static void unpack_argb_rgba_f(uint32_t argb, float out[4])
{
    out[0] = (float)((argb >> 16) & 0xFFu) / 255.0f;
    out[1] = (float)((argb >>  8) & 0xFFu) / 255.0f;
    out[2] = (float)((argb >>  0) & 0xFFu) / 255.0f;
    out[3] = (float)((argb >> 24) & 0xFFu) / 255.0f;
}

/* ============================================================================
 * Built-in GLSL Shaders (Prexform VS, Generic VSH, Generic PS, UAV, Present)
 * ============================================================================ */

static const char *SRC_PREXFORM_VS =
"#version 430 core\n"
"layout(location = 0) in vec4 a_pos;\n"
"layout(location = 1) in vec4 a_diffuse;\n"
"layout(location = 2) in vec4 a_specular;\n"
"layout(location = 3) in vec4 a_tc0;\n"
"layout(location = 4) in vec4 a_tc1;\n"
"layout(location = 5) in vec4 a_tc2;\n"
"layout(location = 6) in vec4 a_tc3;\n"
"layout(location = 7) in float a_fog;\n"
"layout(std140, binding = 2) uniform DrawInfo {\n"
"    vec4 texture_scale[4];\n"
"    vec4 fog_color;\n"
"    uvec4 alpha_state;\n"
"    vec2 half_dim;\n"
"    uint visibility_slot;\n"
"    uint clip_plane_mode;\n"
"};\n"
"layout(location = 0) noperspective out vec4 v_diffuse;\n"
"layout(location = 1) noperspective out vec4 v_specular;\n"
"layout(location = 2) noperspective out vec4 v_tc0;\n"
"layout(location = 3) noperspective out vec4 v_tc1;\n"
"layout(location = 4) noperspective out vec4 v_tc2;\n"
"layout(location = 5) noperspective out vec4 v_tc3;\n"
"layout(location = 6) noperspective out float v_fog;\n"
"void main() {\n"
"    float rhw = (a_pos.w != 0.0) ? a_pos.w : 1.0;\n"
"    float w = 1.0 / rhw;\n"
"    vec2 hd = (half_dim.x > 0.0) ? half_dim : vec2(320.0, 240.0);\n"
"    gl_Position = vec4((a_pos.x / hd.x - 1.0) * w,\n"
"                       (a_pos.y / hd.y - 1.0) * w,\n"
"                       (a_pos.z / 33554432.0) * w, w);\n"
"    v_diffuse = a_diffuse;\n"
"    v_specular = a_specular;\n"
"    v_tc0 = a_tc0 * rhw;\n"
"    v_tc1 = a_tc1 * rhw;\n"
"    v_tc2 = a_tc2 * rhw;\n"
"    v_tc3 = a_tc3 * rhw;\n"
"    v_fog = a_fog;\n"
"}\n";

static const char *SRC_VSH_GATHER_VS =
"#version 430 core\n"
"layout(std140, binding = 0) uniform VshParams {\n"
"    uint g_ins_count;\n"
"    uint g_vertex_count;\n"
"    uint g_ins_base;\n"
"    uint g_const_base;\n"
"    uint g_vertex_bytes;\n"
"    uint g_stream_mask;\n"
"    uint g_index_count;\n"
"    uint g_words_base;\n"
"    vec2 g_aa_scale;\n"
"    vec2 g_fog_param;\n"
"    uint g_fog_mode;\n"
"    float g_half_dim_x;\n"
"    float g_half_dim_y;\n"
"    uint g_transform_reserved;\n"
"};\n"
"layout(std430, binding = 0) readonly buffer InsBuf   { uint g_instructions[]; };\n"
"layout(std430, binding = 1) readonly buffer ConstBuf { vec4 g_const[]; };\n"
"layout(std430, binding = 2) readonly buffer WordBuf  { uint g_vertex_words[]; };\n"
"layout(std430, binding = 3) readonly buffer AttrBuf  { uvec4 g_attributes[]; };\n"
"layout(std430, binding = 4) readonly buffer DefBuf   { vec4 g_attribute_defaults[]; };\n"
"layout(location = 0) noperspective out vec4 v_diffuse;\n"
"layout(location = 1) noperspective out vec4 v_specular;\n"
"layout(location = 2) noperspective out vec4 v_tc0;\n"
"layout(location = 3) noperspective out vec4 v_tc1;\n"
"layout(location = 4) noperspective out vec4 v_tc2;\n"
"layout(location = 5) noperspective out vec4 v_tc3;\n"
"layout(location = 6) noperspective out float v_fog;\n"
"uint load_vertex_word(uint word_off) {\n"
"    if ((word_off * 4u) >= g_vertex_bytes) return 0u;\n"
"    return g_vertex_words[g_words_base + word_off];\n"
"}\n"
"uint load_unaligned_u32(uint byte_off) {\n"
"    uint w = byte_off >> 2u;\n"
"    uint s = (byte_off & 3u) * 8u;\n"
"    uint a = load_vertex_word(w);\n"
"    if (s == 0u) return a;\n"
"    return (a >> s) | (load_vertex_word(w + 1u) << (32u - s));\n"
"}\n"
"vec4 gather_stream_attr(uint k, uint vindex, uint attr_base) {\n"
"    uvec4 desc = g_attributes[attr_base + k];\n"
"    uint base = desc.x + vindex * desc.y;\n"
"    uint type = desc.z; uint size = desc.w;\n"
"    vec4 r = vec4(0.0, 0.0, 0.0, 1.0);\n"
"    if (type == 2u) {\n"
"        if (size > 0u) r.x = uintBitsToFloat(load_unaligned_u32(base));\n"
"        if (size > 1u) r.y = uintBitsToFloat(load_unaligned_u32(base + 4u));\n"
"        if (size > 2u) r.z = uintBitsToFloat(load_unaligned_u32(base + 8u));\n"
"        if (size > 3u) r.w = uintBitsToFloat(load_unaligned_u32(base + 12u));\n"
"    } else if (type == 0u) {\n"
"        uint p = load_unaligned_u32(base);\n"
"        r = vec4(float((p>>16u)&255u), float((p>>8u)&255u), float(p&255u), float((p>>24u)&255u)) / 255.0;\n"
"    } else if (type == 4u) {\n"
"        uint p = load_unaligned_u32(base);\n"
"        r = vec4(float(p&255u), float((p>>8u)&255u), float((p>>16u)&255u), float((p>>24u)&255u)) / 255.0;\n"
"    } else if (type == 1u || type == 5u) {\n"
"        uint w0 = load_unaligned_u32(base); uint w1 = (size > 2u) ? load_unaligned_u32(base + 4u) : 0u;\n"
"        int s0 = int((w0 & 0xFFFFu) << 16) >> 16; int s1 = int(w0) >> 16;\n"
"        int s2 = int((w1 & 0xFFFFu) << 16) >> 16; int s3 = int(w1) >> 16;\n"
"        if (size > 0u) r.x = (type == 1u) ? float(s0)/32767.0 : float(s0);\n"
"        if (size > 1u) r.y = (type == 1u) ? float(s1)/32767.0 : float(s1);\n"
"        if (size > 2u) r.z = (type == 1u) ? float(s2)/32767.0 : float(s2);\n"
"        if (size > 3u) r.w = (type == 1u) ? float(s3)/32767.0 : float(s3);\n"
"    } else if (type == 6u) {\n"
"        uint p = load_unaligned_u32(base);\n"
"        r = vec4(float(int(p<<21)>>21)/1023.0, float(int((p>>11u)<<21)>>21)/1023.0, float(int((p>>22u)<<22)>>22)/511.0, 1.0);\n"
"    }\n"
"    return r;\n"
"}\n"
"float comp(vec4 v, uint c) {\n"
"    if (c == 0u) return v.x; if (c == 1u) return v.y; if (c == 2u) return v.z; return v.w;\n"
"}\n"
"vec4 mask_write(vec4 oldv, vec4 val, uint m) {\n"
"    return vec4((m&8u)!=0u?val.x:oldv.x, (m&4u)!=0u?val.y:oldv.y, (m&2u)!=0u?val.z:oldv.z, (m&1u)!=0u?val.w:oldv.w);\n"
"}\n"
"void main() {\n"
"    uint index = uint(gl_VertexID);\n"
"    uint attr_base = (g_transform_reserved & 0xFFFFu) * 16u;\n"
"    uint def_base = (g_transform_reserved >> 16) * 16u;\n"
"    vec4 inp[16], r[13];\n"
"    for (uint k = 0u; k < 16u; k++)\n"
"        inp[k] = ((g_stream_mask & (1u << k)) != 0u) ? gather_stream_attr(k, index, attr_base) : g_attribute_defaults[def_base + k];\n"
"    for (int i = 0; i < 13; i++) r[i] = vec4(0.0);\n"
"    vec4 o_d0 = vec4(0,0,0,1), o_d1 = vec4(0,0,0,1), o_fog = vec4(0.0);\n"
"    vec4 o_tex0 = vec4(0,0,0,1), o_tex1 = vec4(0,0,0,1), o_tex2 = vec4(0,0,0,1), o_tex3 = vec4(0,0,0,1);\n"
"    int a0 = 0;\n"
"    for (uint ip = 0u; ip < g_ins_count; ip++) {\n"
"        uint ib = g_ins_base + ip * 44u;\n"
"        uint mac = g_instructions[ib + 0u]; uint ilu = g_instructions[ib + 1u];\n"
"        uint mmask = g_instructions[ib + 2u]; uint imask = g_instructions[ib + 3u];\n"
"        uint mdst = g_instructions[ib + 4u]; uint idst = g_instructions[ib + 5u];\n"
"        uint omask = g_instructions[ib + 6u]; uint oaddr = g_instructions[ib + 7u];\n"
"        uint to_o = g_instructions[ib + 8u]; uint from_ilu = g_instructions[ib + 9u];\n"
"        uint fin = g_instructions[ib + 10u]; uint reads = g_instructions[ib + 11u];\n"
"        vec4 s[3];\n"
"        for (uint k = 0u; k < 3u; k++) {\n"
"            if ((reads & (1u << k)) == 0u) { s[k] = vec4(0.0); continue; }\n"
"            uint sb = ib + 12u + k * 10u;\n"
"            uint mux = g_instructions[sb + 0u]; uint idx = g_instructions[sb + 1u];\n"
"            uint neg = g_instructions[sb + 2u]; uint relative = g_instructions[sb + 3u];\n"
"            int address = int(g_instructions[sb + 9u]) + (relative != 0u ? a0 : 0);\n"
"            uint ci = uint(address >= 0 && address < 192 ? address : 0);\n"
"            vec4 v = (mux == 1u) ? r[min(idx, 12u)] : (mux == 2u) ? inp[idx & 15u]\n"
"                   : g_const[g_const_base + ci];\n"
"            if (g_instructions[sb + 4u] == 0u)\n"
"                v = vec4(comp(v, g_instructions[sb+5u]), comp(v, g_instructions[sb+6u]),\n"
"                         comp(v, g_instructions[sb+7u]), comp(v, g_instructions[sb+8u]));\n"
"            s[k] = (neg != 0u) ? -v : v;\n"
"        }\n"
"        vec4 m = vec4(0.0), il = vec4(0.0);\n"
"        if (mac == 1u) m = s[0];\n"
"        else if (mac == 2u) m = s[0] * s[1];\n"
"        else if (mac == 3u) m = s[0] + s[2];\n"
"        else if (mac == 4u) m = s[0] * s[1] + s[2];\n"
"        else if (mac == 5u) m = vec4(dot(s[0].xyz, s[1].xyz));\n"
"        else if (mac == 6u) m = vec4(dot(s[0].xyz, s[1].xyz) + s[1].w);\n"
"        else if (mac == 7u) m = vec4(dot(s[0], s[1]));\n"
"        else if (mac == 8u) m = vec4(1.0, s[0].y * s[1].y, s[0].z, s[1].w);\n"
"        else if (mac == 9u) m = min(s[0], s[1]);\n"
"        else if (mac == 10u) m = max(s[0], s[1]);\n"
"        else if (mac == 11u) m = mix(vec4(1.0), vec4(0.0), greaterThanEqual(s[0], s[1]));\n"
"        else if (mac == 12u) m = mix(vec4(0.0), vec4(1.0), greaterThanEqual(s[0], s[1]));\n"
"        else if (mac == 13u) { a0 = int(floor(s[0].x + 0.001)); m = s[0]; }\n"
"        else m = s[0];\n"
"        if (ilu == 1u) il = s[2];\n"
"        else if (ilu == 2u) il = vec4(1.0 / s[2].x);\n"
"        else if (ilu == 3u) { float cx = s[2].x; if (abs(cx) < 1e-20) cx = (cx<0.0)?-1e-20:1e-20; il = vec4(clamp(1.0/cx, -3.4e38, 3.4e38)); }\n"
"        else if (ilu == 4u) il = vec4(inversesqrt(abs(s[2].x)));\n"
"        else if (ilu == 5u) il = vec4(pow(2.0, floor(s[2].x)), s[2].x - floor(s[2].x), pow(2.0, s[2].x), 1.0);\n"
"        else if (ilu == 6u) { float ax = abs(s[2].x); if (ax < 1e-30) il = vec4(-3.4e38,1,-3.4e38,1); else { float e=floor(log2(ax)); il = vec4(e, ax/exp2(e), log2(ax), 1.0); } }\n"
"        else if (ilu == 7u) { float e = clamp(s[2].w, -128.0, 128.0); il = vec4(1.0, max(s[2].x,0.0), (s[2].x>0.0&&s[2].y>0.0)?pow(s[2].y,e):0.0, 1.0); }\n"
"        if (mmask != 0u && mdst <= 12u) r[mdst] = mask_write(r[mdst], m, mmask);\n"
"        if (imask != 0u && idst <= 12u) r[idst] = mask_write(r[idst], il, imask);\n"
"        if (omask != 0u && to_o != 0u) {\n"
"            vec4 ov = (from_ilu != 0u) ? il : m;\n"
"            if (oaddr == 0u) r[12] = mask_write(r[12], ov, omask);\n"
"            else if (oaddr == 3u) o_d0 = mask_write(o_d0, ov, omask);\n"
"            else if (oaddr == 4u) o_d1 = mask_write(o_d1, ov, omask);\n"
"            else if (oaddr == 5u) o_fog = mask_write(o_fog, ov, omask);\n"
"            else if (oaddr == 9u) o_tex0 = mask_write(o_tex0, ov, omask);\n"
"            else if (oaddr == 10u) o_tex1 = mask_write(o_tex1, ov, omask);\n"
"            else if (oaddr == 11u) o_tex2 = mask_write(o_tex2, ov, omask);\n"
"            else if (oaddr == 12u) o_tex3 = mask_write(o_tex3, ov, omask);\n"
"        }\n"
"        if (fin != 0u) break;\n"
"    }\n"
"    float w = r[12].w;\n"
"    if (w == 0.0 && floatBitsToUint(w) == 0u) w = 1.0;\n"
"    vec2 pos_xy = r[12].xy * g_aa_scale;\n"
"    vec2 hd = g_half_dim_x > 0.0 ? vec2(g_half_dim_x, g_half_dim_y) : vec2(320.0, 240.0);\n"
"    gl_Position = vec4((pos_xy.x / hd.x - 1.0) * w, (pos_xy.y / hd.y - 1.0) * w, (r[12].z / 33554432.0) * w, w);\n"
"    v_diffuse = clamp(o_d0, 0.0, 1.0); v_specular = clamp(o_d1, 0.0, 1.0);\n"
"    float inv_w = 1.0 / w;\n"
"    v_tc0 = o_tex0 * inv_w; v_tc1 = o_tex1 * inv_w; v_tc2 = o_tex2 * inv_w; v_tc3 = o_tex3 * inv_w;\n"
"    float f = 1.0;\n"
"    if (g_fog_mode == 0x2601u) { float d = g_fog_param.y - g_fog_param.x; f = abs(d)>1e-6 ? (g_fog_param.y - o_fog.x)/d : 1.0; }\n"
"    else if (g_fog_mode == 0x0800u || g_fog_mode == 0x0802u) f = exp(-g_fog_param.x * abs(o_fog.x));\n"
"    else if (g_fog_mode == 0x0801u || g_fog_mode == 0x0803u) { float d = g_fog_param.x * o_fog.x; f = exp(-(d*d)); }\n"
"    v_fog = clamp(f, 0.0, 1.0);\n"
"}\n";

static const char *SRC_GENERIC_PS =
"#version 430 core\n"
"layout(binding = 0) uniform sampler2D tex0;\n"
"layout(binding = 1) uniform sampler2D tex1;\n"
"layout(binding = 2) uniform sampler2D tex2;\n"
"layout(binding = 3) uniform sampler2D tex3;\n"
"layout(binding = 4) uniform sampler2DArray cube0;\n"
"layout(binding = 5) uniform sampler2DArray cube1;\n"
"layout(binding = 6) uniform sampler2DArray cube2;\n"
"layout(binding = 7) uniform sampler2DArray cube3;\n"
"layout(std140, binding = 1) uniform Program {\n"
"    uvec4 color_icw[2];\n"
"    uvec4 alpha_icw[2];\n"
"    uvec4 color_ocw[2];\n"
"    uvec4 alpha_ocw[2];\n"
"    vec4 c0[8];\n"
"    vec4 c1[8];\n"
"    vec4 final_c0;\n"
"    vec4 final_c1;\n"
"    uvec4 config;\n"
"};\n"
"layout(std140, binding = 2) uniform DrawInfo {\n"
"    vec4 texture_scale[4];\n"
"    vec4 fog_color;\n"
"    uvec4 alpha_state;\n"
"    vec2 half_dim;\n"
"    uint visibility_slot;\n"
"    uint clip_plane_mode;\n"
"};\n"
"layout(location = 0) noperspective in vec4 v_diffuse;\n"
"layout(location = 1) noperspective in vec4 v_specular;\n"
"layout(location = 2) noperspective in vec4 v_tc0;\n"
"layout(location = 3) noperspective in vec4 v_tc1;\n"
"layout(location = 4) noperspective in vec4 v_tc2;\n"
"layout(location = 5) noperspective in vec4 v_tc3;\n"
"layout(location = 6) noperspective in float v_fog;\n"
"layout(location = 0) out vec4 frag_color;\n"
"vec3 cube_uv_face(vec3 dir) {\n"
"    float x = dir.x, y = dir.y, z = dir.z;\n"
"    float ax = abs(x), ay = abs(y), az = abs(z);\n"
"    float ma, sc, tc, face;\n"
"    if (ax >= ay && ax >= az) { face = x>0.0?0.0:1.0; ma=ax; sc=x>0.0?-z:z; tc=-y; }\n"
"    else if (ay >= az) { face = y>0.0?2.0:3.0; ma=ay; sc=x; tc=y>0.0?z:-z; }\n"
"    else { face = z>0.0?4.0:5.0; ma=az; sc=z>0.0?x:-x; tc=-y; }\n"
"    if (ma == 0.0) ma = 1.0;\n"
"    return vec3((sc / ma + 1.0) * 0.5, (tc / ma + 1.0) * 0.5, face);\n"
"}\n"
"vec4 reg_read(vec4 regs[16], uint idx) { return (idx < 16u) ? regs[idx] : vec4(0.0); }\n"
"vec3 read_rgb(vec4 regs[16], uint ib) {\n"
"    uint reg = ib & 15u, map = (ib >> 5u) & 7u;\n"
"    vec4 rv = reg_read(regs, reg);\n"
"    vec3 src = ((ib & 16u) != 0u) ? rv.aaa : rv.rgb;\n"
"    if (reg == 0u) {\n"
"        if (map == 1u || map == 3u) return vec3(1.0);\n"
"        if (map == 2u) return vec3(-1.0); if (map == 4u) return vec3(-0.5); if (map == 5u) return vec3(0.5);\n"
"        return vec3(0.0);\n"
"    }\n"
"    vec3 cl = max(src, 0.0);\n"
"    if (map == 0u) return cl;\n"
"    if (map == 1u) return 1.0 - clamp(src, 0.0, 1.0);\n"
"    if (map == 2u) return 2.0 * cl - 1.0;\n"
"    if (map == 3u) return 1.0 - 2.0 * cl;\n"
"    if (map == 4u) return cl - 0.5;\n"
"    if (map == 5u) return 0.5 - cl;\n"
"    if (map == 6u) return src;\n"
"    return -src;\n"
"}\n"
"float read_a(vec4 regs[16], uint ib) {\n"
"    uint reg = ib & 15u, map = (ib >> 5u) & 7u;\n"
"    vec4 rv = reg_read(regs, reg);\n"
"    float src = ((ib & 16u) != 0u) ? rv.a : rv.b;\n"
"    if (reg == 0u) {\n"
"        if (map == 1u || map == 3u) return 1.0;\n"
"        if (map == 2u) return -1.0; if (map == 4u) return -0.5; if (map == 5u) return 0.5;\n"
"        return 0.0;\n"
"    }\n"
"    float cl = max(src, 0.0);\n"
"    if (map == 0u) return cl;\n"
"    if (map == 1u) return 1.0 - clamp(src, 0.0, 1.0);\n"
"    if (map == 2u) return 2.0 * cl - 1.0;\n"
"    if (map == 3u) return 1.0 - 2.0 * cl;\n"
"    if (map == 4u) return cl - 0.5;\n"
"    if (map == 5u) return 0.5 - cl;\n"
"    if (map == 6u) return src;\n"
"    return -src;\n"
"}\n"
"vec3 map_out(vec3 v, uint f) {\n"
"    uint op = f & 0x38u;\n"
"    if (op == 0x08u) return clamp(v - 0.5, -1.0, 1.0);\n"
"    if (op == 0x10u) return clamp(v * 2.0, -1.0, 1.0);\n"
"    if (op == 0x18u) return clamp((v - 0.5) * 2.0, -1.0, 1.0);\n"
"    if (op == 0x20u) return clamp(v * 4.0, -1.0, 1.0);\n"
"    if (op == 0x30u) return clamp(v * 0.5, -1.0, 1.0);\n"
"    return clamp(v, -1.0, 1.0);\n"
"}\n"
"void main() {\n"
"    vec4 regs[16];\n"
"    for (int i = 0; i < 16; i++) regs[i] = vec4(0.0);\n"
"    regs[3] = vec4(fog_color.rgb, v_fog);\n"
"    regs[4] = v_diffuse; regs[5] = v_specular;\n"
"    vec4 tcs[4] = vec4[4](v_tc0, v_tc1, v_tc2, v_tc3);\n"
"    for (uint s = 0u; s < 4u; s++) {\n"
"        uint mode = (config.y >> (5u * s)) & 31u;\n"
"        if (mode == 0u) { regs[8u+s] = vec4(0,0,0,1); }\n"
"        else if (mode == 3u) {\n"
"            if (texture_scale[s].z == 0.0) regs[8u+s] = vec4(1.0);\n"
"            else if (s==0u) regs[8] = textureLod(cube0, cube_uv_face(tcs[0].xyz), 0.0);\n"
"            else if (s==1u) regs[9] = textureLod(cube1, cube_uv_face(tcs[1].xyz), 0.0);\n"
"            else if (s==2u) regs[10] = textureLod(cube2, cube_uv_face(tcs[2].xyz), 0.0);\n"
"            else regs[11] = textureLod(cube3, cube_uv_face(tcs[3].xyz), 0.0);\n"
"        } else if (mode == 4u) { regs[8u+s] = clamp(tcs[s], 0.0, 1.0); }\n"
"        else if (mode == 5u) {\n"
"            uint cpm = (clip_plane_mode >> (s * 4u)) & 15u;\n"
"            if (((cpm & 1u) != 0u ? (tcs[s].x >= 0.0) : (tcs[s].x < 0.0)) ||\n"
"                ((cpm & 2u) != 0u ? (tcs[s].y >= 0.0) : (tcs[s].y < 0.0)) ||\n"
"                ((cpm & 4u) != 0u ? (tcs[s].z >= 0.0) : (tcs[s].z < 0.0)) ||\n"
"                ((cpm & 8u) != 0u ? (tcs[s].w >= 0.0) : (tcs[s].w < 0.0)))\n"
"                discard;\n"
"            regs[8u+s] = vec4(0.0);\n"
"        }\n"
"        else if (mode >= 6u) { regs[8u+s] = vec4(0.0); }\n"
"        else if (texture_scale[s].z == 0.0) { regs[8u+s] = vec4(1.0); }\n"
"        else {\n"
"            vec2 uv = tcs[s].xy * texture_scale[s].xy / (tcs[s].w != 0.0 ? tcs[s].w : 1.0);\n"
"            vec2 dx = dFdx(uv), dy = dFdy(uv);\n"
"            if (s==0u) regs[8] = textureGrad(tex0, uv, dx, dy);\n"
"            else if (s==1u) regs[9] = textureGrad(tex1, uv, dx, dy);\n"
"            else if (s==2u) regs[10] = textureGrad(tex2, uv, dx, dy);\n"
"            else regs[11] = textureGrad(tex3, uv, dx, dy);\n"
"        }\n"
"    }\n"
"    regs[12] = vec4(0.0, 0.0, 0.0, ((config.y & 31u) != 0u) ? regs[8].a : 1.0);\n"
"    uint num = min(config.x & 255u, 8u);\n"
"    bool mux_mode = ((config.x >> 8u) & 1u) != 0u;\n"
"    for (uint st = 0u; st < num; st++) {\n"
"        uint vi = st >> 2u, wi = st & 3u;\n"
"        uint ocw = color_ocw[vi][wi], aocw = alpha_ocw[vi][wi];\n"
"        if (((ocw | aocw) & 0xfffu) == 0u) continue;\n"
"        uint icw = color_icw[vi][wi], aicw = alpha_icw[vi][wi];\n"
"        regs[1] = c0[st]; regs[2] = c1[st];\n"
"        bool mx = mux_mode ? (regs[12].a >= 0.5) : ((int(regs[12].a * 255.0) & 1) != 0);\n"
"        uint af = aocw >> 12u, rf = ocw >> 12u;\n"
"        vec3 aout = vec3(0.0);\n"
"        if ((aocw & 0xfffu) != 0u) {\n"
"            float aab = read_a(regs, aicw>>24u) * read_a(regs, aicw>>16u);\n"
"            float acd = read_a(regs, aicw>>8u) * read_a(regs, aicw);\n"
"            float asum = ((af & 4u) != 0u) ? (mx ? acd : aab) : (aab + acd);\n"
"            aout = map_out(vec3(aab, acd, asum), af);\n"
"        }\n"
"        if ((ocw & 0xfffu) != 0u) {\n"
"            vec3 ab = read_rgb(regs, icw>>24u) * read_rgb(regs, icw>>16u);\n"
"            vec3 cd = read_rgb(regs, icw>>8u) * read_rgb(regs, icw);\n"
"            if ((rf & 2u) != 0u) ab = vec3(ab.r + ab.g + ab.b);\n"
"            if ((rf & 1u) != 0u) cd = vec3(cd.r + cd.g + cd.b);\n"
"            vec3 sum = ((rf & 4u) != 0u) ? (mx ? cd : ab) : (ab + cd);\n"
"            uint rdx = (ocw>>4u)&15u, rdy = ocw&15u, rdz = (ocw>>8u)&15u;\n"
"            if (rdx != 0u) { vec3 m = map_out(ab, rf); regs[rdx].rgb = m; if ((rf&0x80u)!=0u) regs[rdx].a = m.b; }\n"
"            if (rdy != 0u) { vec3 m = map_out(cd, rf); regs[rdy].rgb = m; if ((rf&0x40u)!=0u) regs[rdy].a = m.b; }\n"
"            if (rdz != 0u) regs[rdz].rgb = map_out(sum, rf);\n"
"        }\n"
"        if ((aocw & 0xfffu) != 0u) {\n"
"            uint adx = (aocw>>4u)&15u, ady = aocw&15u, adz = (aocw>>8u)&15u;\n"
"            if (adx != 0u) regs[adx].a = aout.x; if (ady != 0u) regs[ady].a = aout.y; if (adz != 0u) regs[adz].a = aout.z;\n"
"        }\n"
"    }\n"
"    vec4 res = regs[12];\n"
"    if ((config.z | config.w) != 0u) {\n"
"        uint f0 = config.z, f1 = config.w;\n"
"        regs[1] = final_c0; regs[2] = final_c1;\n"
"        vec3 va = ((f1 & 0x40u) != 0u) ? (1.0 - regs[5].rgb) : regs[5].rgb;\n"
"        vec3 ra = ((f1 & 0x20u) != 0u) ? (1.0 - regs[12].rgb) : regs[12].rgb;\n"
"        vec3 fs = va + ra;\n"
"        regs[14] = vec4(((f1 & 0x80u) != 0u) ? clamp(fs, 0.0, 1.0) : fs, 0.0);\n"
"        regs[15] = vec4(read_rgb(regs, f1>>24u) * read_rgb(regs, f1>>16u), 0.0);\n"
"        vec3 fa = read_rgb(regs, f0>>24u), fb = read_rgb(regs, f0>>16u);\n"
"        vec3 fc = read_rgb(regs, f0>>8u), fd = read_rgb(regs, f0);\n"
"        res = vec4((fd + fc * (1.0 - fa)) + fb * fa, read_a(regs, f1 >> 8u));\n"
"    }\n"
"    vec4 bytes = floor(clamp(res, 0.0, 1.0) * 255.0 + 0.5);\n"
"    if (alpha_state.z != 0u) {\n"
"        uint a = uint(bytes.a), r = alpha_state.x, fn = alpha_state.y;\n"
"        bool pass = true;\n"
"        if (fn == 0x200u) pass = false;\n"
"        else if (fn == 0x201u) pass = a < r; else if (fn == 0x202u) pass = a == r;\n"
"        else if (fn == 0x203u) pass = a <= r; else if (fn == 0x204u) pass = a > r;\n"
"        else if (fn == 0x205u) pass = a != r; else if (fn == 0x206u) pass = a >= r;\n"
"        if (!pass) discard;\n"
"    }\n"
"    frag_color = bytes / 255.0;\n"
"}\n";

static const char *SRC_UAV_VIS_PS =
"#version 430 core\n"
"layout(early_fragment_tests) in;\n"
"layout(std140, binding = 2) uniform DrawInfo {\n"
"    vec4 texture_scale[4];\n"
"    vec4 fog_color;\n"
"    uvec4 alpha_state;\n"
"    vec2 half_dim;\n"
"    uint visibility_slot;\n"
"    uint clip_plane_mode;\n"
"};\n"
"layout(std430, binding = 5) buffer VisBuf { uint g_vis_counts[]; };\n"
"layout(location = 0) out vec4 frag_color;\n"
"void main() {\n"
"    atomicAdd(g_vis_counts[visibility_slot], 1u);\n"
"    frag_color = vec4(0.0);\n"
"}\n";

static const char *SRC_EMPTY_PS =
"#version 430 core\n"
"layout(location = 0) out vec4 frag_color;\n"
"void main() { frag_color = vec4(0.0); }\n";

static const char *SRC_FULLSCREEN_VS =
"#version 430 core\n"
"layout(location = 0) out vec2 v_uv;\n"
"void main() {\n"
"    vec2 p = vec2((gl_VertexID & 1) * 4 - 1, ((gl_VertexID >> 1) & 1) * 4 - 1);\n"
"    gl_Position = vec4(p, 0.0, 1.0);\n"
"    v_uv = p * 0.5 + 0.5;\n"
"}\n";

static const char *SRC_CLEAR_PS =
"#version 430 core\n"
"uniform vec4 u_clear_color;\n"
"layout(location = 0) out vec4 frag_color;\n"
"void main() { frag_color = u_clear_color; }\n";

static const char *SRC_BLIT_PS =
"#version 430 core\n"
"layout(binding = 0) uniform sampler2D u_tex;\n"
"layout(location = 0) in vec2 v_uv;\n"
"layout(location = 0) out vec4 frag_color;\n"
"void main() { frag_color = texture(u_tex, v_uv); }\n";

static const char *SRC_PRESENT_LINEAR_PS =
"#version 430 core\n"
"layout(binding = 0) uniform sampler2D u_tex;\n"
"layout(location = 0) in vec2 v_uv;\n"
"layout(location = 0) out vec4 frag_color;\n"
"void main() { frag_color = vec4(texture(u_tex, vec2(v_uv.x, 1.0 - v_uv.y)).rgb, 1.0); }\n";

static const char *SRC_PRESENT_CAS_PS =
"#version 430 core\n"
"layout(binding = 0) uniform sampler2D u_tex;\n"
"layout(location = 0) in vec2 v_uv;\n"
"layout(location = 0) out vec4 frag_color;\n"
"void main() {\n"
"    vec2 uv = vec2(v_uv.x, 1.0 - v_uv.y);\n"
"    ivec2 sz = textureSize(u_tex, 0);\n"
"    vec2 inv = 1.0 / vec2(max(sz, ivec2(1)));\n"
"    vec3 b = texture(u_tex, uv + vec2(0.0, -inv.y)).rgb;\n"
"    vec3 d = texture(u_tex, uv + vec2(-inv.x, 0.0)).rgb;\n"
"    vec3 e = texture(u_tex, uv).rgb;\n"
"    vec3 f = texture(u_tex, uv + vec2(inv.x, 0.0)).rgb;\n"
"    vec3 h = texture(u_tex, uv + vec2(0.0, inv.y)).rgb;\n"
"    float lb = dot(b, vec3(0.5, 1.0, 0.5));\n"
"    float ld = dot(d, vec3(0.5, 1.0, 0.5));\n"
"    float le = dot(e, vec3(0.5, 1.0, 0.5));\n"
"    float lf = dot(f, vec3(0.5, 1.0, 0.5));\n"
"    float lh = dot(h, vec3(0.5, 1.0, 0.5));\n"
"    float mn = min(le, min(min(lb, ld), min(lf, lh)));\n"
"    float mx = max(le, max(max(lb, ld), max(lf, lh)));\n"
"    float dmax = max(mx, 1e-5);\n"
"    float amp = clamp(min(mn, 2.0 - mx) / dmax, 0.0, 1.0);\n"
"    float w = sqrt(amp) * -0.18;\n"
"    vec3 outc = (e + (b + d + f + h) * w) / (1.0 + 4.0 * w);\n"
"    frag_color = vec4(clamp(outc, 0.0, 1.0), 1.0);\n"
"}\n";

/* ============================================================================
 * Ring-buffer / State / Surface Helpers
 * ============================================================================ */

static int update_ssbo_ring(RingSsbo *rb, GLuint binding, uint32_t count, uint32_t stride,
                            const void *data, uint32_t *out_base)
{
    uint32_t alloc_count = count ? count : 1u;
    if (out_base) *out_base = 0;

    if (!rb->buf || rb->capacity < alloc_count || rb->stride != stride) {
        if (rb->buf) glDeleteBuffers(1, &rb->buf);
        uint32_t cap = rb->capacity ? rb->capacity * 2u : 1024u;
        if (cap < alloc_count) cap = alloc_count;
        glGenBuffers(1, &rb->buf);
        /* Indexed Base bindings follow the buffer through later storage changes. */
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, binding, rb->buf);
        glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)cap * stride, NULL, GL_STREAM_DRAW);
        rb->capacity = cap;
        rb->stride = stride;
        rb->write_pos = 0;
        rb->last_base = 0;
        rb->last_bytes = 0;
    }

    if (data && count > 0) {
        uint32_t bytes = count * stride;
        if (rb->shadow && bytes <= rb->shadow_size &&
            rb->last_bytes == bytes && memcmp(rb->shadow, data, bytes) == 0) {
            if (out_base) *out_base = rb->last_base;
            return 1;
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, rb->buf);
        uint32_t base = 0;
        if (rb->write_pos > 0 && rb->write_pos + count <= rb->capacity) {
            base = rb->write_pos;
        } else {
            glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)rb->capacity * stride, NULL, GL_STREAM_DRAW);
            rb->write_pos = 0;
            rb->last_bytes = 0;
            base = 0;
        }
        void *ptr = glMapBufferRange(GL_SHADER_STORAGE_BUFFER,
                                     (GLintptr)((size_t)base * stride),
                                     (GLsizeiptr)bytes,
                                     GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
        if (!ptr)
            return 0;
        memcpy(ptr, data, bytes);
        glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
        rb->write_pos = base + count;
        if (rb->shadow && bytes <= rb->shadow_size) {
            memcpy(rb->shadow, data, bytes);
            rb->last_bytes = bytes;
            rb->last_base = base;
        }
        if (out_base) *out_base = base;
    }
    return 1;
}

static int upload_indices(uint32_t count, const uint32_t *indices, uint32_t *out_start)
{
    uint32_t alloc_count = count ? count : 1u;
    if (out_start) *out_start = 0;
    if (!world.vsh_ibo || world.vsh_ibo_cap < alloc_count) {
        if (world.vsh_ibo) glDeleteBuffers(1, &world.vsh_ibo);
        uint32_t cap = world.vsh_ibo_cap ? world.vsh_ibo_cap * 2u : 65536u;
        if (cap < alloc_count) cap = alloc_count;
        glGenBuffers(1, &world.vsh_ibo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, world.vsh_ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)cap * 4, NULL, GL_STREAM_DRAW);
        world.vsh_ibo_cap = cap;
        world.vsh_ibo_pos = 0;
    }
    if (indices && count > 0) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, world.vsh_ibo);
        uint32_t start = 0;
        if (world.vsh_ibo_pos > 0 && world.vsh_ibo_pos + count <= world.vsh_ibo_cap) {
            start = world.vsh_ibo_pos;
        } else {
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)world.vsh_ibo_cap * 4, NULL, GL_STREAM_DRAW);
            start = 0;
        }
        void *ptr = glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER,
                                     (GLintptr)((size_t)start * 4),
                                     (GLsizeiptr)((size_t)count * 4),
                                     GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
        if (!ptr) return 0;
        memcpy(ptr, indices, (size_t)count * 4);
        glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
        world.vsh_ibo_pos = start + count;
        if (out_start) *out_start = start;
    }
    return 1;
}

static uint32_t upload_world_vertices(const Nv2aWorldVertex *verts, uint32_t count)
{
    if (!world.world_vbo || world.world_vbo_cap < count) {
        if (world.world_vbo) glDeleteBuffers(1, &world.world_vbo);
        world.world_vbo_cap = MAX_VERTICES;
        if (world.world_vbo_cap < count) world.world_vbo_cap = count;
        glGenBuffers(1, &world.world_vbo);
        glBindBuffer(GL_ARRAY_BUFFER, world.world_vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)world.world_vbo_cap * sizeof(Nv2aWorldVertex),
                     NULL, GL_STREAM_DRAW);
        world.world_vbo_pos = 0;
    }
    glBindBuffer(GL_ARRAY_BUFFER, world.world_vbo);
    uint32_t base = 0;
    if (world.world_vbo_pos > 0 && world.world_vbo_pos + count <= world.world_vbo_cap) {
        base = world.world_vbo_pos;
    } else {
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)world.world_vbo_cap * sizeof(Nv2aWorldVertex),
                     NULL, GL_STREAM_DRAW);
        base = 0;
    }
    void *ptr = glMapBufferRange(GL_ARRAY_BUFFER,
                                 (GLintptr)((size_t)base * sizeof(Nv2aWorldVertex)),
                                 (GLsizeiptr)((size_t)count * sizeof(Nv2aWorldVertex)),
                                 GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
    if (ptr) {
        memcpy(ptr, verts, (size_t)count * sizeof(Nv2aWorldVertex));
        glUnmapBuffer(GL_ARRAY_BUFFER);
    }
    world.world_vbo_pos = base + count;
    return base;
}

static GLuint make_gl_tex2d_rgba8(uint32_t w, uint32_t h, const void *bgra)
{
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glActiveTexture(texture_upload_unit);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)w, (GLsizei)h, 0,
                 GL_BGRA, GL_UNSIGNED_BYTE, bgra);
    return tex;
}

static void delete_texture(GLuint tex)
{
    if (!tex)
        return;
    for (unsigned stage = 0; stage < 4; stage++) {
        if (world.bound_tex2d[stage] == tex)
            world.bound_tex2d[stage] = 0;
        if (world.bound_cube[stage] == tex)
            world.bound_cube[stage] = 0;
    }
    glDeleteTextures(1, &tex);
}

static void delete_framebuffer(GLuint fbo)
{
    if (world.bound_fbo == fbo)
        world.bound_fbo = (GLuint)-1;
    if (fbo)
        glDeleteFramebuffers(1, &fbo);
}

static void reset_gl_caches(void)
{
    world.bound_prog = 0;
    world.bound_fbo = (GLuint)-1;
    world.bound_vp_w = world.bound_vp_h = 0;
    world.bound_sc_w = world.bound_sc_h = 0;
    memset(world.bound_tex2d, 0, sizeof world.bound_tex2d);
    memset(world.bound_cube, 0, sizeof world.bound_cube);
    memset(world.bound_samp, 0, sizeof world.bound_samp);
}

static void bind_program(GLuint prog)
{
    if (world.bound_prog != prog) {
        glUseProgram(prog);
        world.bound_prog = prog;
    }
}

static void set_viewport_scissor(uint32_t w, uint32_t h)
{
    if (world.bound_vp_w != w || world.bound_vp_h != h) {
        glViewport(0, 0, (GLsizei)w, (GLsizei)h);
        world.bound_vp_w = w;
        world.bound_vp_h = h;
    }
    if (world.bound_sc_w != w || world.bound_sc_h != h) {
        glScissor(0, 0, (GLsizei)w, (GLsizei)h);
        world.bound_sc_w = w;
        world.bound_sc_h = h;
    }
}

static int init_world(void)
{
    if (world.inited)
        return !world.failed;
    world.inited = 1;

    void *win = NULL, *ctx = NULL;
    if (!xbox_FramebufferWindowGetGL(&win, &ctx) || !win || !ctx) {
        fprintf(stderr, "[GL-WORLD] No SDL OpenGL window/context available; software fallback active\n");
        world.failed = 1;
        return 0;
    }
    world.win = (SDL_Window *)win;
    world.ctx = (SDL_GLContext)ctx;
    if (SDL_GL_MakeCurrent(world.win, world.ctx) != 0) {
        fprintf(stderr, "[GL-WORLD] SDL_GL_MakeCurrent failed: %s\n", SDL_GetError());
        world.failed = 1;
        return 0;
    }

    present_cfg_ensure_init();
    int vsync = __atomic_load_n(&s_present_cfg.vsync, __ATOMIC_RELAXED);
    SDL_GL_SetSwapInterval(vsync);
    world.last_vsync = vsync;

    world.has_clip_control = epoxy_has_gl_extension("GL_ARB_clip_control") || epoxy_gl_version() >= 45;
    world.has_s3tc = epoxy_has_gl_extension("GL_EXT_texture_compression_s3tc");
    world.has_aniso = epoxy_has_gl_extension("GL_EXT_texture_filter_anisotropic");
    world.has_copy_image = epoxy_has_gl_extension("GL_ARB_copy_image") || epoxy_gl_version() >= 43;

    if (world.has_clip_control)
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glDisable(GL_FRAMEBUFFER_SRGB);
    glEnable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);

    world.vs_prexform = gpu_gl_compile_shader(GL_VERTEX_SHADER, SRC_PREXFORM_VS, "prexform_vs");
    world.vs_vsh_gather = gpu_gl_compile_shader(GL_VERTEX_SHADER, SRC_VSH_GATHER_VS, "vsh_gather_vs");
    world.ps_generic = gpu_gl_compile_shader(GL_FRAGMENT_SHADER, SRC_GENERIC_PS, "generic_ps");
    world.ps_uav = gpu_gl_compile_shader(GL_FRAGMENT_SHADER, SRC_UAV_VIS_PS, "uav_vis_ps");
    world.ps_empty = gpu_gl_compile_shader(GL_FRAGMENT_SHADER, SRC_EMPTY_PS, "empty_ps");

    GLuint fs_vs = gpu_gl_compile_shader(GL_VERTEX_SHADER, SRC_FULLSCREEN_VS, "fullscreen_vs");
    GLuint cl_ps = gpu_gl_compile_shader(GL_FRAGMENT_SHADER, SRC_CLEAR_PS, "clear_ps");
    GLuint bl_ps = gpu_gl_compile_shader(GL_FRAGMENT_SHADER, SRC_BLIT_PS, "blit_ps");
    GLuint pr_lin = gpu_gl_compile_shader(GL_FRAGMENT_SHADER, SRC_PRESENT_LINEAR_PS, "present_lin_ps");
    GLuint pr_cas = gpu_gl_compile_shader(GL_FRAGMENT_SHADER, SRC_PRESENT_CAS_PS, "present_cas_ps");

    world.clear_prog = gpu_gl_link_shaders(fs_vs, cl_ps, "clear_prog");
    world.blit_prog = gpu_gl_link_shaders(fs_vs, bl_ps, "blit_prog");
    world.present_prog_linear = gpu_gl_link_shaders(fs_vs, pr_lin, "present_linear");
    world.present_prog_cas = gpu_gl_link_shaders(fs_vs, pr_cas, "present_cas");
    if (fs_vs) glDeleteShader(fs_vs);
    if (cl_ps) glDeleteShader(cl_ps);
    if (bl_ps) glDeleteShader(bl_ps);
    if (pr_lin) glDeleteShader(pr_lin);
    if (pr_cas) glDeleteShader(pr_cas);

    if (!world.vs_prexform || !world.vs_vsh_gather || !world.ps_generic ||
        !world.ps_uav || !world.ps_empty || !world.clear_prog ||
        !world.blit_prog || !world.present_prog_linear || !world.present_prog_cas) {
        fprintf(stderr, "[GL-WORLD] Shader initialization failed\n");
        world.failed = 1;
        return 0;
    }

    world.clear_loc_color = glGetUniformLocation(world.clear_prog, "u_clear_color");

    /* VAO for pretransformed world vertices */
    glGenVertexArrays(1, &world.world_vao);
    glGenBuffers(1, &world.world_vbo);
    glBindVertexArray(world.world_vao);
    glBindBuffer(GL_ARRAY_BUFFER, world.world_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)MAX_VERTICES * sizeof(Nv2aWorldVertex), NULL, GL_STREAM_DRAW);
    world.world_vbo_cap = MAX_VERTICES;
    {
        GLsizei stride = (GLsizei)sizeof(Nv2aWorldVertex);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, stride, (const void *)0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, stride, (const void *)16);
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, (const void *)32);
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, stride, (const void *)48);
        glEnableVertexAttribArray(4);
        glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, stride, (const void *)64);
        glEnableVertexAttribArray(5);
        glVertexAttribPointer(5, 4, GL_FLOAT, GL_FALSE, stride, (const void *)80);
        glEnableVertexAttribArray(6);
        glVertexAttribPointer(6, 4, GL_FLOAT, GL_FALSE, stride, (const void *)96);
        glEnableVertexAttribArray(7);
        glVertexAttribPointer(7, 1, GL_FLOAT, GL_FALSE, stride, (const void *)112);
    }

    /* Empty VAO for attribute-less SSBO/gl_VertexID draws */
    glGenVertexArrays(1, &world.empty_vao);

    glGenBuffers(1, &world.ubo_vsh);
    glBindBuffer(GL_UNIFORM_BUFFER, world.ubo_vsh);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(GlVshParams), NULL, GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, world.ubo_vsh);

    glGenBuffers(1, &world.ubo_combiner);
    glBindBuffer(GL_UNIFORM_BUFFER, world.ubo_combiner);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(GlCombinerConstants), NULL, GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 1, world.ubo_combiner);

    glGenBuffers(1, &world.ubo_drawinfo);
    glBindBuffer(GL_UNIFORM_BUFFER, world.ubo_drawinfo);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(GlDrawInfo), NULL, GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 2, world.ubo_drawinfo);

    world.ssbo_ins.shadow = s_shadow_vsh_ins;
    world.ssbo_ins.shadow_size = sizeof s_shadow_vsh_ins;
    world.ssbo_const.shadow = s_shadow_vsh_const;
    world.ssbo_const.shadow_size = sizeof s_shadow_vsh_const;
    world.ssbo_attrs.shadow = s_shadow_vsh_attrs;
    world.ssbo_attrs.shadow_size = sizeof s_shadow_vsh_attrs;
    world.ssbo_defaults.shadow = s_shadow_vsh_defaults;
    world.ssbo_defaults.shadow_size = sizeof s_shadow_vsh_defaults;

    update_ssbo_ring(&world.ssbo_ins, 0, 262144, 4, NULL, NULL);
    update_ssbo_ring(&world.ssbo_const, 1, 65536, 16, NULL, NULL);
    update_ssbo_ring(&world.ssbo_words, 2, 4194304, 4, NULL, NULL);
    update_ssbo_ring(&world.ssbo_attrs, 3, 16384, 16, NULL, NULL);
    update_ssbo_ring(&world.ssbo_defaults, 4, 16384, 16, NULL, NULL);
    upload_indices(65536, NULL, NULL);

    glGenBuffers(1, &world.vis_ssbo);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, world.vis_ssbo);
    glBufferData(GL_SHADER_STORAGE_BUFFER, VISIBILITY_SLOTS * sizeof(uint32_t), NULL, GL_DYNAMIC_READ);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, world.vis_ssbo);
    {
        uint32_t zero = 0;
        glClearBufferData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, &zero);
    }

    /* 1x1 white dummy textures for unbound stage slots */
    {
        const uint32_t white = 0xFFFFFFFFu;
        world.dummy_tex2d = make_gl_tex2d_rgba8(1, 1, &white);

        glGenTextures(1, &world.dummy_cube);
        glBindTexture(GL_TEXTURE_2D_ARRAY, world.dummy_cube);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        uint32_t whites[6] = {white, white, white, white, white, white};
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 1, 1, 6, 0, GL_BGRA, GL_UNSIGNED_BYTE, whites);
    }

    glGenSamplers(1, &world.present_sampler_linear);
    glSamplerParameteri(world.present_sampler_linear, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glSamplerParameteri(world.present_sampler_linear, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glSamplerParameteri(world.present_sampler_linear, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(world.present_sampler_linear, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenSamplers(1, &world.present_sampler_point);
    glSamplerParameteri(world.present_sampler_point, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glSamplerParameteri(world.present_sampler_point, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glSamplerParameteri(world.present_sampler_point, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(world.present_sampler_point, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    world.resolve_tex = make_gl_tex2d_rgba8(WIDTH, HEIGHT, NULL);
    glGenFramebuffers(1, &world.resolve_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, world.resolve_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, world.resolve_tex, 0);

    world.upload_tex = make_gl_tex2d_rgba8(WIDTH, HEIGHT, NULL);

    if (!overlay_init_gl())
        fprintf(stderr, "[GL-WORLD] Could not initialize the settings overlay\n");
    xbox_FramebufferWindowDirectActive(1);
    reset_gl_caches();

    uint32_t sc = world_res_scale();
    uint32_t tw, th;
    surface_dims(WIDTH, HEIGHT, &tw, &th);
    fprintf(stderr, "[GL-WORLD] Initialized OpenGL %d.%d (%s), HD %ux (%ux%u), clip_ctrl=%d s3tc=%d aniso=%d\n",
            epoxy_gl_version() / 10, epoxy_gl_version() % 10,
            (const char *)glGetString(GL_RENDERER),
            sc, tw, th,
            world.has_clip_control, world.has_s3tc, world.has_aniso);
    return 1;
}

static void sync_world(const Nv2aWorldRegion *regions, unsigned count, const float *depth, int all_depth);
static void bind_targets(ColorSurface *color, DepthSurface *depth);

static ColorSurface *bind_color(uint32_t *host, uint32_t width, uint32_t height)
{
    if (!width) width = WIDTH;
    if (!height) height = HEIGHT;
    int free_slot = -1, same_host = -1;
    for (int i = 0; i < COLOR_SLOTS; i++) {
        if (world.color[i].host == host) {
            if (world.color[i].width == width && world.color[i].height == height)
                return &world.color[i];
            if (same_host < 0) same_host = i;
        }
        if (!world.color[i].host && free_slot < 0)
            free_slot = i;
    }
    if (free_slot < 0 && same_host >= 0) {
        delete_framebuffer(world.color[same_host].fbo);
        world.color[same_host].fbo = 0;
        delete_texture(world.color[same_host].tex);
        world.color[same_host].tex = 0;
        world.color[same_host].host = NULL;
        free_slot = same_host;
    }
    if (free_slot < 0) {
        sync_world(NULL, 0, NULL, 0);
        free_slot = 0;
    }
    ColorSurface *s = &world.color[free_slot];
    uint32_t tex_w, tex_h;
    surface_dims(width, height, &tex_w, &tex_h);
    if (!s->tex || s->tex_w != tex_w || s->tex_h != tex_h) {
        delete_framebuffer(s->fbo);
        delete_texture(s->tex);
        s->tex = make_gl_tex2d_rgba8(tex_w, tex_h, NULL);
        glGenFramebuffers(1, &s->fbo);
        s->depth_attachment = 0;
        s->color_attached = false;
        s->tex_w = tex_w;
        s->tex_h = tex_h;
    }
    s->width = width;
    s->height = height;
    s->pitch = width * 4u;
    glActiveTexture(texture_upload_unit);
    if (tex_w == width && tex_h == height) {
        glBindTexture(GL_TEXTURE_2D, s->tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)width, (GLsizei)height,
                        GL_BGRA, GL_UNSIGNED_BYTE, host);
    } else {
        glBindTexture(GL_TEXTURE_2D, world.upload_tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)width, (GLsizei)height,
                        GL_BGRA, GL_UNSIGNED_BYTE, host);
        bind_targets(s, NULL);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        bind_program(world.blit_prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, world.upload_tex);
        glBindSampler(0, world.present_sampler_linear);
        glBindVertexArray(world.empty_vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        memset(world.bound_tex2d, 0, sizeof world.bound_tex2d);
        memset(world.bound_samp, 0, sizeof world.bound_samp);
    }
    s->host = host;
    s->dirty = 0;
    s->rgb_draws = 0;
    return s;
}

static DepthSurface *bind_depth(float *host, uint8_t *stencil, uint32_t stride,
                                uint32_t width, uint32_t height)
{
    if (!width) width = WIDTH;
    if (!height) height = HEIGHT;
    int free_slot = -1, same_host = -1;
    for (int i = 0; i < DEPTH_SLOTS; i++) {
        if (world.depth[i].host == host) {
            if (world.depth[i].width == width && world.depth[i].height == height)
                return &world.depth[i];
            if (same_host < 0) same_host = i;
        }
        if (!world.depth[i].host && free_slot < 0)
            free_slot = i;
    }
    DepthSurface *s = NULL;
    if (free_slot >= 0) s = &world.depth[free_slot];
    else if (same_host >= 0) s = &world.depth[same_host];
    else {
        sync_world(NULL, 0, NULL, 1);
        s = &world.depth[0];
    }

    uint32_t tex_w, tex_h;
    surface_dims(width, height, &tex_w, &tex_h);
    if (!s->tex || s->tex_w != tex_w || s->tex_h != tex_h) {
        delete_framebuffer(s->fbo);
        if (s->tex) {
            /* A recycled texture name may still be attached to an unbound FBO. */
            for (unsigned i = 0; i < COLOR_SLOTS; i++) {
                if (world.color[i].depth_attachment == s->tex)
                    world.color[i].depth_attachment = (GLuint)-1;
            }
            glDeleteTextures(1, &s->tex);
        }
        glGenTextures(1, &s->tex);
        glActiveTexture(texture_upload_unit);
        glBindTexture(GL_TEXTURE_2D, s->tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH32F_STENCIL8, (GLsizei)tex_w, (GLsizei)tex_h, 0,
                     GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, NULL);
        glGenFramebuffers(1, &s->fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, s->tex, 0);
        world.bound_fbo = s->fbo;
        s->tex_w = tex_w;
        s->tex_h = tex_h;
    }
    s->width = width;
    s->height = height;

    int scaled = (tex_w != width || tex_h != height);
    int all_clear = scaled;
    if (all_clear) {
        for (uint32_t y = 0; y < height && all_clear; y++) {
            for (uint32_t x = 0; x < width; x++) {
                const unsigned cell = y * stride + x;
                if (host[cell] < 33554432.0f || (stencil && stencil[cell] != 0)) {
                    all_clear = 0;
                    break;
                }
            }
        }
    }
    if (all_clear) {
        glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
        world.bound_fbo = s->fbo;
        set_viewport_scissor(tex_w, tex_h);
        glDepthMask(GL_TRUE);
        glStencilMask(0xFFu);
        glClearBufferfi(GL_DEPTH_STENCIL, 0, 1.0f, 0);
    } else {
        size_t need = (size_t)tex_w * tex_h;
        if (need > world.depth_scratch_cap) {
            DepthPixel *p = (DepthPixel *)realloc(world.depth_scratch, need * sizeof *p);
            if (!p) return NULL;
            world.depth_scratch = p;
            world.depth_scratch_cap = need;
        }
        if (!scaled) {
            for (uint32_t y = 0; y < height; y++) {
                for (uint32_t x = 0; x < width; x++) {
                    const unsigned cell = y * stride + x;
                    float z = host[cell] * (1.0f / 33554432.0f);
                    DepthPixel px = {z >= 1.0f ? 1.0f : z, stencil ? stencil[cell] : 0u};
                    world.depth_scratch[(size_t)y * width + x] = px;
                }
            }
        } else {
            for (uint32_t dy = 0; dy < tex_h; dy++) {
                uint32_t y = (uint32_t)((uint64_t)dy * height / tex_h);
                DepthPixel *row = world.depth_scratch + (size_t)dy * tex_w;
                for (uint32_t dx = 0; dx < tex_w; dx++) {
                    uint32_t x = (uint32_t)((uint64_t)dx * width / tex_w);
                    const unsigned cell = y * stride + x;
                    float z = host[cell] * (1.0f / 33554432.0f);
                    DepthPixel px = {z >= 1.0f ? 1.0f : z, stencil ? stencil[cell] : 0u};
                    row[dx] = px;
                }
            }
        }
        glActiveTexture(texture_upload_unit);
        glBindTexture(GL_TEXTURE_2D, s->tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)tex_w, (GLsizei)tex_h,
                        GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, world.depth_scratch);
    }
    s->host = host;
    s->stencil = stencil;
    s->stride = stride;
    s->dirty = 0;
    return s;
}

static void bind_targets(ColorSurface *color, DepthSurface *depth)
{
    if (!color)
        return;
    if (world.bound_fbo != color->fbo) {
        glBindFramebuffer(GL_FRAMEBUFFER, color->fbo);
        world.bound_fbo = color->fbo;
    }
    if (!color->color_attached) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color->tex, 0);
        color->color_attached = true;
    }
    GLuint depth_tex = depth ? depth->tex : 0;
    if (color->depth_attachment != depth_tex) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, depth_tex, 0);
        color->depth_attachment = depth_tex;
    }
    uint32_t w = color->tex_w ? color->tex_w : WIDTH;
    uint32_t h = color->tex_h ? color->tex_h : HEIGHT;
    set_viewport_scissor(w, h);
}

static void sync_world(const Nv2aWorldRegion *regions, unsigned count,
                       const float *depth, int all_depth)
{
    int did_sync = 0;
    for (int i = 0; i < COLOR_SLOTS; i++) {
        ColorSurface *s = &world.color[i];
        int include = (regions == NULL);
        if (!s->host)
            continue;
        uint32_t sw = s->width ? s->width : WIDTH;
        uint32_t sh = s->height ? s->height : HEIGHT;
        size_t surf_size = (size_t)sw * sh * 4u;
        for (unsigned j = 0; j < count && !include; j++) {
            if ((const uint8_t *)s->host == regions[j].bytes ||
                (regions[j].size >= surf_size && regions_overlap(s->host, surf_size, regions[j].bytes, regions[j].size))) {
                include = 1;
                break;
            }
        }
        if (!include)
            continue;
        if (s->dirty) {
            did_sync = 1;
            GLuint read_fbo = s->fbo;
            if ((s->tex_w != sw || s->tex_h != sh) && sw == WIDTH && sh == HEIGHT) {
                glBindFramebuffer(GL_READ_FRAMEBUFFER, s->fbo);
                glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->tex, 0);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, world.resolve_fbo);
                glBlitFramebuffer(0, 0, (GLint)s->tex_w, (GLint)s->tex_h,
                                  0, 0, (GLint)WIDTH, (GLint)HEIGHT,
                                  GL_COLOR_BUFFER_BIT, GL_LINEAR);
                read_fbo = world.resolve_fbo;
            }
            glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
            if (read_fbo == s->fbo)
                glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->tex, 0);
            glPixelStorei(GL_PACK_ALIGNMENT, 4);
            glReadPixels(0, 0, (GLsizei)sw, (GLsizei)sh, GL_BGRA, GL_UNSIGNED_BYTE, s->host);
            world.bound_fbo = (GLuint)-1;
        }
        s->host = NULL;
        s->dirty = 0;
    }

    for (int i = 0; i < DEPTH_SLOTS; i++) {
        DepthSurface *s = &world.depth[i];
        if (!s->host || (!all_depth && s->host != depth))
            continue;
        uint32_t sw = s->width ? s->width : WIDTH;
        uint32_t sh = s->height ? s->height : HEIGHT;
        if (s->dirty) {
            did_sync = 1;
            size_t need = (size_t)s->tex_w * s->tex_h;
            if (need > world.depth_scratch_cap) {
                DepthPixel *p = (DepthPixel *)realloc(world.depth_scratch, need * sizeof *p);
                if (p) { world.depth_scratch = p; world.depth_scratch_cap = need; }
            }
            if (world.depth_scratch && world.depth_scratch_cap >= need) {
                glBindFramebuffer(GL_READ_FRAMEBUFFER, s->fbo);
                glPixelStorei(GL_PACK_ALIGNMENT, 4);
                glReadPixels(0, 0, (GLsizei)s->tex_w, (GLsizei)s->tex_h,
                             GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV,
                             world.depth_scratch);
                for (uint32_t y = 0; y < sh; y++) {
                    uint32_t sy_i = (uint32_t)((uint64_t)y * s->tex_h / sh);
                    const DepthPixel *row = world.depth_scratch + (size_t)sy_i * s->tex_w;
                    for (uint32_t x = 0; x < sw; x++) {
                        uint32_t sx_i = (uint32_t)((uint64_t)x * s->tex_w / sw);
                        unsigned cell = y * s->stride + x;
                        const DepthPixel *px = &row[sx_i];
                        s->host[cell] = px->depth >= 1.0f ? 3.4e38f : px->depth * 33554432.0f;
                        if (s->stencil)
                            s->stencil[cell] = (uint8_t)(px->stencil & 0xFFu);
                    }
                }
                world.bound_fbo = (GLuint)-1;
            }
        }
        s->host = NULL;
        s->stencil = NULL;
        s->dirty = 0;
    }
    if (did_sync)
        world.syncs++;
}

static GLuint texture_for(const Nv2aWorldTexture *t, ColorSurface *target, int *snapshot,
                          int stage, int *out_is_cube)
{
    const Nv2aTexture *d = &t->desc;
    *out_is_cube = d->cube ? 1 : 0;

    int is_rt_640 = (d->color == 0x12 && d->pitch == WIDTH * 4u &&
                     d->width > 0 && d->width <= WIDTH && d->height > 0 && d->height <= HEIGHT);
    int is_rt_64 = (d->color == 0x12 && d->width == 64 && d->height == 64 && d->pitch == 256);
    if ((is_rt_640 || is_rt_64) && !d->cube) {
        for (int i = 0; i < COLOR_SLOTS; i++) {
            ColorSurface *s = &world.color[i];
            if ((const uint8_t *)s->host != t->bytes)
                continue;
            if (is_rt_640 && (s->width != WIDTH || s->height != HEIGHT))
                continue;
            if (is_rt_64 && (s->width != 64 || s->height != 64))
                continue;
            if (s != target)
                return s->tex;
            if (*snapshot)
                return world.snapshot_tex;
            uint32_t snap_w = s->tex_w ? s->tex_w : d->width;
            uint32_t snap_h = s->tex_h ? s->tex_h : d->height;
            if (!world.snapshot_tex || world.snapshot_w != snap_w || world.snapshot_h != snap_h) {
                delete_texture(world.snapshot_tex);
                delete_framebuffer(world.snapshot_fbo);
                world.snapshot_tex = make_gl_tex2d_rgba8(snap_w, snap_h, NULL);
                glGenFramebuffers(1, &world.snapshot_fbo);
                glBindFramebuffer(GL_FRAMEBUFFER, world.snapshot_fbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, world.snapshot_tex, 0);
                world.snapshot_w = snap_w;
                world.snapshot_h = snap_h;
                world.bound_fbo = (GLuint)-1;
            }
            if (world.has_copy_image) {
                glCopyImageSubData(s->tex, GL_TEXTURE_2D, 0, 0, 0, 0,
                                   world.snapshot_tex, GL_TEXTURE_2D, 0, 0, 0, 0,
                                   (GLsizei)snap_w, (GLsizei)snap_h, 1);
            } else {
                glBindFramebuffer(GL_READ_FRAMEBUFFER, s->fbo);
                glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->tex, 0);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, world.snapshot_fbo);
                glBlitFramebuffer(0, 0, (GLint)snap_w, (GLint)snap_h,
                                  0, 0, (GLint)snap_w, (GLint)snap_h,
                                  GL_COLOR_BUFFER_BIT, GL_NEAREST);
                world.bound_fbo = (GLuint)-1;
            }
            *snapshot = 1;
            return world.snapshot_tex;
        }
    }

    uint64_t sig0 = 0, sig1 = 0, sig2 = 0, sig3 = 0, sig4 = 0;
    if (t->byte_count >= 32) {
        memcpy(&sig0, t->bytes, 8);
        memcpy(&sig1, t->bytes + (t->byte_count >> 2), 8);
        memcpy(&sig2, t->bytes + (t->byte_count >> 1), 8);
        memcpy(&sig3, t->bytes + ((t->byte_count * 3) >> 2), 8);
        memcpy(&sig4, t->bytes + t->byte_count - 8, 8);
    } else if (t->byte_count >= 16) {
        memcpy(&sig0, t->bytes, 8);
        memcpy(&sig1, t->bytes + (t->byte_count >> 1), 8);
        memcpy(&sig2, t->bytes + t->byte_count - 8, 8);
    } else if (t->byte_count > 0) {
        size_t first = t->byte_count < 8 ? t->byte_count : 8;
        memcpy(&sig0, t->bytes, first);
        if (t->byte_count > 8)
            memcpy(&sig1, t->bytes + 8, t->byte_count - 8);
    }

    static TextureEntry *s_last_stage[4];
    if ((unsigned)stage < 4u) {
        TextureEntry *mru = s_last_stage[stage];
        if (mru && mru->tex && mru->offset == d->offset && mru->width == d->width &&
            mru->height == d->height && mru->pitch == d->pitch &&
            mru->color == d->color && mru->byte_count == t->byte_count &&
            mru->cube == d->cube && mru->face_stride == d->face_stride &&
            mru->sig0 == sig0 && mru->sig1 == sig1 && mru->sig2 == sig2 &&
            mru->sig3 == sig3 && mru->sig4 == sig4 &&
            !memcmp(mru->source, t->bytes, t->byte_count)) {
            mru->used = world.draws + 1;
            return mru->tex;
        }
    }

    TextureEntry *entry = &world.textures[0];
    for (int i = 0; i < TEXTURE_SLOTS; i++) {
        TextureEntry *c = &world.textures[i];
        if (c->tex && c->offset == d->offset && c->width == d->width &&
            c->height == d->height && c->pitch == d->pitch &&
            c->color == d->color && c->byte_count == t->byte_count &&
            c->cube == d->cube && c->face_stride == d->face_stride &&
            c->sig0 == sig0 && c->sig1 == sig1 && c->sig2 == sig2 &&
            c->sig3 == sig3 && c->sig4 == sig4 &&
            !memcmp(c->source, t->bytes, t->byte_count)) {
            c->used = world.draws + 1;
            if ((unsigned)stage < 4u)
                s_last_stage[stage] = c;
            return c->tex;
        }
        if (!c->tex || c->used < entry->used)
            entry = c;
    }

    if (entry->capacity < t->byte_count) {
        uint8_t *cp = (uint8_t *)realloc(entry->source, t->byte_count);
        if (!cp) return 0;
        entry->source = cp;
        entry->capacity = t->byte_count;
    }
    if (entry->tex) {
        delete_texture(entry->tex);
        entry->tex = 0;
    }

    GLuint tex = 0;
    glGenTextures(1, &tex);
    glActiveTexture(texture_upload_unit);
    if (d->cube) {
        size_t pixels = (size_t)d->width * d->height;
        if (pixels * 6 > world.decoded_cap) {
            uint32_t *dec = (uint32_t *)realloc(world.decoded, pixels * 6 * sizeof *dec);
            if (!dec) { glDeleteTextures(1, &tex); return 0; }
            world.decoded = dec;
            world.decoded_cap = pixels * 6;
        }
        for (unsigned f = 0; f < 6; f++) {
            Nv2aTexture face = *d;
            face.offset = d->offset + f * d->face_stride;
            face.cube = 0;
            if (!nv2a_backend_decode_texture(&face, world.decoded + f * pixels)) {
                glDeleteTextures(1, &tex);
                return 0;
            }
        }
        glBindTexture(GL_TEXTURE_2D_ARRAY, tex);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 0);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, (GLsizei)d->width, (GLsizei)d->height, 6,
                     0, GL_BGRA, GL_UNSIGNED_BYTE, world.decoded);
    } else {
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        int is_dxt = (d->color == 0x0c || d->color == 0x0e || d->color == 0x0f);
        if (is_dxt && world.has_s3tc && !(d->width % 4) && !(d->height % 4)) {
            GLenum fmt = (d->color == 0x0c) ? GL_COMPRESSED_RGBA_S3TC_DXT1_EXT :
                         (d->color == 0x0e) ? GL_COMPRESSED_RGBA_S3TC_DXT3_EXT :
                                              GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
            GLsizei block_bytes = (d->color == 0x0c) ? 8 : 16;
            GLsizei data_size = ((GLsizei)d->width / 4) * ((GLsizei)d->height / 4) * block_bytes;
            glCompressedTexImage2D(GL_TEXTURE_2D, 0, fmt, (GLsizei)d->width, (GLsizei)d->height,
                                   0, data_size, t->bytes);
        } else if (d->color == 0x12) {
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(d->pitch / 4u));
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)d->width, (GLsizei)d->height,
                         0, GL_BGRA, GL_UNSIGNED_BYTE, t->bytes);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        } else {
            size_t pixels = (size_t)d->width * d->height;
            if (pixels > world.decoded_cap) {
                uint32_t *dec = (uint32_t *)realloc(world.decoded, pixels * sizeof *dec);
                if (!dec) { glDeleteTextures(1, &tex); return 0; }
                world.decoded = dec;
                world.decoded_cap = pixels;
            }
            if (!nv2a_backend_decode_texture(d, world.decoded)) {
                glDeleteTextures(1, &tex);
                return 0;
            }
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)d->width, (GLsizei)d->height,
                         0, GL_BGRA, GL_UNSIGNED_BYTE, world.decoded);
        }
    }

    memcpy(entry->source, t->bytes, t->byte_count);
    entry->offset = d->offset;
    entry->width = d->width;
    entry->height = d->height;
    entry->pitch = d->pitch;
    entry->color = d->color;
    entry->byte_count = t->byte_count;
    entry->cube = d->cube;
    entry->face_stride = d->face_stride;
    entry->used = world.draws + 1;
    entry->sig0 = sig0;
    entry->sig1 = sig1;
    entry->sig2 = sig2;
    entry->sig3 = sig3;
    entry->sig4 = sig4;
    entry->tex = tex;
    entry->is_cube = d->cube ? 1 : 0;
    if ((unsigned)stage < 4u)
        s_last_stage[stage] = entry;
    world.uploads++;
    return tex;
}

static GLenum gl_wrap_mode(uint32_t value, int border)
{
    switch (value) {
    case 1: return GL_REPEAT;
    case 2: return GL_MIRRORED_REPEAT;
    case 4: return border ? GL_CLAMP_TO_BORDER : GL_CLAMP_TO_EDGE;
    default: return GL_CLAMP_TO_EDGE;
    }
}

static GLuint sampler_for(const Nv2aWorldTexture *t)
{
    GLenum u = gl_wrap_mode(t->desc.addr_u, t->border_color);
    GLenum v = gl_wrap_mode(t->desc.addr_v, t->border_color);
    uint32_t border = (u == GL_CLAMP_TO_BORDER || v == GL_CLAMP_TO_BORDER) ? t->border : 0;
    SamplerEntry *e;
    for (int i = 0; i < SAMPLER_SLOTS; i++) {
        e = &world.samplers[i];
        if (e->sampler && e->u == (uint32_t)u && e->v == (uint32_t)v &&
            e->border == border && e->linear == t->bilinear)
            return e->sampler;
    }
    e = &world.samplers[world.sampler_next++ % SAMPLER_SLOTS];
    if (e->sampler) {
        for (unsigned stage = 0; stage < 4; stage++) {
            if (world.bound_samp[stage] == e->sampler)
                world.bound_samp[stage] = 0;
        }
        glDeleteSamplers(1, &e->sampler);
    }
    *e = (SamplerEntry){(uint32_t)u, (uint32_t)v, border, t->bilinear, 0};
    glGenSamplers(1, &e->sampler);
    glSamplerParameteri(e->sampler, GL_TEXTURE_WRAP_S, (GLint)u);
    glSamplerParameteri(e->sampler, GL_TEXTURE_WRAP_T, (GLint)v);
    glSamplerParameteri(e->sampler, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);

    static int s_aniso = -1;
    if (s_aniso < 0) {
        const char *a = getenv("RECOMP_ANISOTROPY");
        s_aniso = (a && *a) ? atoi(a) : 16;
        if (s_aniso < 1) s_aniso = 1;
        if (s_aniso > 16) s_aniso = 16;
    }
    if (t->bilinear) {
        glSamplerParameteri(e->sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glSamplerParameteri(e->sampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        if (world.has_aniso && s_aniso > 1)
            glSamplerParameterf(e->sampler, GL_TEXTURE_MAX_ANISOTROPY_EXT, (float)s_aniso);
    } else {
        glSamplerParameteri(e->sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glSamplerParameteri(e->sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        if (world.has_aniso)
            glSamplerParameterf(e->sampler, GL_TEXTURE_MAX_ANISOTROPY_EXT, 1.0f);
    }
    if (u == GL_CLAMP_TO_BORDER || v == GL_CLAMP_TO_BORDER) {
        float bc[4];
        unpack_argb_rgba_f(border, bc);
        glSamplerParameterfv(e->sampler, GL_TEXTURE_BORDER_COLOR, bc);
    }
    return e->sampler;
}

static GLenum gl_blend_factor(uint32_t value, int alpha)
{
    switch (value) {
    case 0: return GL_ZERO;
    case 1: return GL_ONE;
    case 0x300: return alpha ? GL_SRC_ALPHA : GL_SRC_COLOR;
    case 0x301: return alpha ? GL_ONE_MINUS_SRC_ALPHA : GL_ONE_MINUS_SRC_COLOR;
    case 0x302: return GL_SRC_ALPHA;
    case 0x303: return GL_ONE_MINUS_SRC_ALPHA;
    case 0x304: return GL_DST_ALPHA;
    case 0x305: return GL_ONE_MINUS_DST_ALPHA;
    case 0x306: return alpha ? GL_DST_ALPHA : GL_DST_COLOR;
    case 0x307: return alpha ? GL_ONE_MINUS_DST_ALPHA : GL_ONE_MINUS_DST_COLOR;
    case 0x308: return alpha ? GL_ONE : GL_SRC_ALPHA_SATURATE;
    case 0x8001: case 0x8003: return GL_CONSTANT_COLOR;
    case 0x8002: case 0x8004: return GL_ONE_MINUS_CONSTANT_COLOR;
    default: return GL_ONE;
    }
}

static GLenum gl_blend_eq(uint32_t eq)
{
    switch (eq) {
    case 0x8007: return GL_MIN;
    case 0x8008: return GL_MAX;
    case 0x800a: return GL_FUNC_SUBTRACT;
    case 0x800b: return GL_FUNC_REVERSE_SUBTRACT;
    default:     return GL_FUNC_ADD;
    }
}

static GLenum gl_cmp_func(uint32_t v)
{
    switch (v) {
    case 0x200: return GL_NEVER;
    case 0x201: return GL_LESS;
    case 0x202: return GL_EQUAL;
    case 0x203: return GL_LEQUAL;
    case 0x204: return GL_GREATER;
    case 0x205: return GL_NOTEQUAL;
    case 0x206: return GL_GEQUAL;
    default:    return GL_ALWAYS;
    }
}

static GLenum gl_stencil_op(uint32_t op)
{
    switch (op) {
    case 0:      return GL_ZERO;
    case 0x1e01: return GL_REPLACE;
    case 0x1e02: return GL_INCR;
    case 0x1e03: return GL_DECR;
    case 0x150a: return GL_INVERT;
    case 0x8507: return GL_INCR_WRAP;
    case 0x8508: return GL_DECR_WRAP;
    default:     return GL_KEEP;
    }
}

static void apply_render_state(const Nv2aRenderState *s, const float *depth)
{
    int blend_on = s->blend_enable && (s->blend_src != 1 || s->blend_dst != 0);
    if (blend_on) {
        uint32_t src = s->blend_src, dst = s->blend_dst;
        GLenum eq = gl_blend_eq(s->blend_eq);
        if (s->blend_eq == 0x8007 || s->blend_eq == 0x8008)
            src = dst = 1;
        glEnable(GL_BLEND);
        glBlendEquation(eq);
        glBlendFuncSeparate(gl_blend_factor(src, 0), gl_blend_factor(dst, 0),
                            gl_blend_factor(src, 1), gl_blend_factor(dst, 1));
        if (src == 0x8001 || src == 0x8002 || dst == 0x8001 || dst == 0x8002 ||
            src == 0x8003 || src == 0x8004 || dst == 0x8003 || dst == 0x8004) {
            float fc[4];
            unpack_argb_rgba_f(s->blend_color, fc);
            if (s->blend_src == 0x8003 || s->blend_src == 0x8004 ||
                s->blend_dst == 0x8003 || s->blend_dst == 0x8004)
                fc[0] = fc[1] = fc[2] = fc[3];
            glBlendColor(fc[0], fc[1], fc[2], fc[3]);
        }
    } else {
        glDisable(GL_BLEND);
    }

    glColorMask((s->color_mask & 0x00010000u) ? GL_TRUE : GL_FALSE,
                (s->color_mask & 0x00000100u) ? GL_TRUE : GL_FALSE,
                (s->color_mask & 0x00000001u) ? GL_TRUE : GL_FALSE,
                (s->color_mask & 0x01000000u) ? GL_TRUE : GL_FALSE);

    /* NV2A/D3D8 ZWRITEENABLE has no effect when ZENABLE (depth_test_enable) is
     * disabled; post-process passes (like bloom composite) leave depth_write=1
     * with depth_test_enable=0 and must not overwrite the scene Z buffer. */
    if (depth && s->depth_test_enable) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(gl_cmp_func(s->depth_func));
        glDepthMask(s->depth_write ? GL_TRUE : GL_FALSE);
    } else {
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
    }

    if (depth && s->stencil_enable) {
        glEnable(GL_STENCIL_TEST);
        glStencilFunc(gl_cmp_func(s->stencil_func), (GLint)(s->stencil_ref & 0xFFu),
                      (GLuint)(s->stencil_func_mask & 0xFFu));
        glStencilMask((GLuint)(s->stencil_write_mask & 0xFFu));
        glStencilOp(gl_stencil_op(s->stencil_fail),
                    gl_stencil_op(s->stencil_zfail),
                    gl_stencil_op(s->stencil_zpass));
    } else {
        glDisable(GL_STENCIL_TEST);
    }
}

static void pack_combiner(GlCombinerConstants *c, const Nv2aCombinerProgram *program)
{
    const Nv2aCombiner *r = &program->registers;
    memset(c, 0, sizeof *c);
    for (int i = 0; i < 4; i++) {
        c->color_icw[i]    = r->color_icw[i];
        c->color_icw_hi[i] = r->color_icw[i + 4];
        c->alpha_icw[i]    = r->alpha_icw[i];
        c->alpha_icw_hi[i] = r->alpha_icw[i + 4];
        c->color_ocw[i]    = r->color_ocw[i];
        c->color_ocw_hi[i] = r->color_ocw[i + 4];
        c->alpha_ocw[i]    = r->alpha_ocw[i];
        c->alpha_ocw_hi[i] = r->alpha_ocw[i + 4];
    }
    memcpy(c->c0, program->c0, sizeof c->c0);
    memcpy(c->c1, program->c1, sizeof c->c1);
    memcpy(c->final_c0, program->final_c0, sizeof c->final_c0);
    memcpy(c->final_c1, program->final_c1, sizeof c->final_c1);
    c->config[0] = (r->control & 0x0Fu) | ((r->control & 0x100u) ? 0x100u : 0u);
    c->config[1] = r->stage_program;
    c->config[2] = r->final0;
    c->config[3] = r->final1;
}

static void upload_ubo(GLuint ubo, const void *data, size_t sz)
{
    glBindBuffer(GL_UNIFORM_BUFFER, ubo);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, (GLsizeiptr)sz, data);
}

/* ============================================================================
 * Visibility / Clear / Sync Callbacks
 * ============================================================================ */

static void enqueue_visibility(VisibilityEvent ev)
{
    if (world.event_count < REPORT_EVENTS)
        world.visibility[world.event_count++] = ev;
}

static unsigned begin_visibility_slot(void)
{
    if (world.vis_next < VISIBILITY_SLOTS)
        return world.vis_next++;
    return 0;
}

static void resolve_visibility_uav_sync(void)
{
    if (!world.vis_next || world.failed || !world.vis_ssbo)
        return;
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, world.vis_ssbo);
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                       (GLsizeiptr)(world.vis_next * sizeof(uint32_t)),
                       world.vis_counts);
    uint32_t zero = 0;
    glClearBufferData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, &zero);
    for (unsigned i = 0; i < world.event_count; i++) {
        VisibilityEvent *e = &world.visibility[i];
        if (e->kind == VISIBILITY_UAV_SAMPLES) {
            e->kind = VISIBILITY_VALUE;
            e->value = normalize_vis_pixels(world.vis_counts[e->slot]);
        }
    }
    world.vis_next = 0;
}

static void clear_visibility(void)
{
    if (world.event_count)
        enqueue_visibility((VisibilityEvent){.kind = VISIBILITY_CLEAR});
    else
        world.query_pixels = 0;
}

static int queue_visibility_report(uint8_t *dst, uint64_t stamp, uint32_t cpu_pixels)
{
    if (occlusion_conservative()) {
        uint32_t pixels = 1024u + cpu_pixels;
        memcpy(dst, &stamp, 8);
        memcpy(dst + 8, &pixels, 4);
        __atomic_store_n((volatile uint32_t *)(dst + 12), 0u, __ATOMIC_SEQ_CST);
        return 1;
    }
    if (!world.event_count && !world.query_pixels)
        return 0;
    enqueue_visibility((VisibilityEvent){
        .kind = VISIBILITY_REPORT, .destination = dst,
        .stamp = stamp, .cpu_pixels = cpu_pixels
    });
    return 1;
}

static void flush_visibility_reports(int src)
{
    (void)src;
    if (!world.event_count)
        return;
    resolve_visibility_uav_sync();
    for (unsigned i = 0; i < world.event_count; i++) {
        const VisibilityEvent *ev = &world.visibility[i];
        if (ev->kind == VISIBILITY_CLEAR) {
            world.query_pixels = 0;
        } else if (ev->kind == VISIBILITY_VALUE) {
            world.query_pixels += ev->value;
        } else if (ev->kind == VISIBILITY_REPORT) {
            uint32_t pixels = world.query_pixels + ev->cpu_pixels;
            memcpy(ev->destination, &ev->stamp, 8);
            memcpy(ev->destination + 8, &pixels, 4);
            __atomic_store_n((volatile uint32_t *)(ev->destination + 12), 0u, __ATOMIC_SEQ_CST);
            world.reports++;
        } else if (ev->kind == VISIBILITY_SAMPLES && ev->query) {
            GLuint px = 0;
            glGetQueryObjectuiv(ev->query, GL_QUERY_RESULT, &px);
            world.query_pixels += normalize_vis_pixels(px);
        }
    }
    world.event_count = 0;
    world.query_count = 0;
}

static int clear_color(uint32_t *target, uint32_t argb, uint32_t mask,
                       uint32_t width, uint32_t height)
{
    if (world.failed) return 0;
    if (!world.inited && !init_world()) return 0;
    if (!width) width = WIDTH;
    if (!height) height = HEIGHT;
    uint32_t surf_w = (width == 64 && height == 64) ? 64u : WIDTH;
    uint32_t surf_h = (width == 64 && height == 64) ? 64u : HEIGHT;
    int sub_rect = (width < surf_w || height < surf_h);

    ColorSurface *surface = NULL;
    for (int i = 0; i < COLOR_SLOTS; i++) {
        if (world.color[i].host == target &&
            world.color[i].width == surf_w && world.color[i].height == surf_h) {
            surface = &world.color[i];
            break;
        }
    }
    if (!surface)
        surface = bind_color(target, surf_w, surf_h);
    if (!surface)
        return 0;

    float value[4];
    unpack_argb_rgba_f(argb, value);
    bind_targets(surface, NULL);

    if (mask == 0x01010101u && !sub_rect) {
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearBufferfv(GL_COLOR, 0, value);
    } else {
        uint32_t sc_w = scale_dim_to_surface(width, surf_w, surface->tex_w);
        uint32_t sc_h = scale_dim_to_surface(height, surf_h, surface->tex_h);
        glScissor(0, 0, (GLsizei)sc_w, (GLsizei)sc_h);
        world.bound_sc_w = sc_w;
        world.bound_sc_h = sc_h;
        glColorMask((mask & 0x00010000u) ? GL_TRUE : GL_FALSE,
                    (mask & 0x00000100u) ? GL_TRUE : GL_FALSE,
                    (mask & 0x00000001u) ? GL_TRUE : GL_FALSE,
                    (mask & 0x01000000u) ? GL_TRUE : GL_FALSE);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        bind_program(world.clear_prog);
        glUniform4fv(world.clear_loc_color, 1, value);
        glBindVertexArray(world.empty_vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    surface->dirty = 1;
    if (mask & 0x00FFFFFFu)
        surface->rgb_draws++;
    world.clears++;
    return 1;
}

static int clear_depth(const float *depth, uint32_t flags, float value, uint8_t stencil)
{
    int cleared = 0;
    if (world.failed || !world.inited)
        return 0;
    for (int i = 0; i < DEPTH_SLOTS; i++) {
        DepthSurface *s = &world.depth[i];
        if (s->host == depth && s->fbo) {
            float d = value / 33554432.0f;
            if (d > 1.0f) d = 1.0f;
            if (d < 0.0f) d = 0.0f;
            glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
            world.bound_fbo = s->fbo;
            set_viewport_scissor(s->tex_w, s->tex_h);
            if ((flags & 3u) == 3u) {
                glDepthMask(GL_TRUE);
                glStencilMask(0xFFu);
                glClearBufferfi(GL_DEPTH_STENCIL, 0, d, (GLint)stencil);
            } else if (flags & 1u) {
                glDepthMask(GL_TRUE);
                glClearBufferfv(GL_DEPTH, 0, &d);
            } else if (flags & 2u) {
                GLint sv = (GLint)stencil;
                glStencilMask(0xFFu);
                glClearBufferiv(GL_STENCIL, 0, &sv);
            }
            s->dirty = 1;
            cleared = 1;
        }
    }
    return cleared;
}

/* ============================================================================
 * Shared Pre-Draw Target / Texture / State Helpers
 * ============================================================================ */

static void sync_incompatible(const uint32_t *target_color, const Nv2aWorldTexture *tex4, int shade)
{
    Nv2aWorldRegion incomp[5];
    unsigned count = 0;
    for (int j = 0; j < COLOR_SLOTS; j++) {
        const ColorSurface *s = &world.color[j];
        if (!s->host || !s->dirty) continue;
        size_t sw = s->width ? s->width : WIDTH;
        size_t sh = s->height ? s->height : HEIGHT;
        size_t bytes = sw * sh * 4u;
        if (s->host != target_color && regions_overlap(s->host, bytes, target_color, bytes)) {
            incomp[count++] = (Nv2aWorldRegion){(const uint8_t *)target_color, bytes};
            break;
        }
    }
    for (int i = 0; shade && i < 4; i++) {
        const Nv2aWorldTexture *t = &tex4[i];
        if (!t->bytes) continue;
        if (t->desc.color == 0x12) {
            int res = 0;
            for (int j = 0; j < COLOR_SLOTS; j++) {
                const ColorSurface *cs = &world.color[j];
                if (cs->host && (const uint8_t *)cs->host == t->bytes) {
                    uint32_t sw = cs->width ? cs->width : WIDTH;
                    uint32_t sh = cs->height ? cs->height : HEIGHT;
                    if (t->desc.pitch == sw * 4u && t->desc.width > 0 && t->desc.width <= sw &&
                        t->desc.height > 0 && t->desc.height <= sh) {
                        res = 1; break;
                    }
                }
            }
            if (res) continue;
        }
        for (int j = 0; j < COLOR_SLOTS; j++) {
            const ColorSurface *cs = &world.color[j];
            if (!cs->host || !cs->dirty) continue;
            uint32_t sw = cs->width ? cs->width : WIDTH;
            uint32_t sh = cs->height ? cs->height : HEIGHT;
            size_t bytes = (size_t)sw * sh * 4u;
            if ((const uint8_t *)cs->host == t->bytes ||
                (t->desc.color == 0x12 && regions_overlap(cs->host, bytes, t->bytes, t->byte_count))) {
                incomp[count++] = (Nv2aWorldRegion){t->bytes, t->byte_count};
                break;
            }
        }
    }
    if (count)
        sync_world(incomp, count, NULL, 0);
}

static int bind_stage_textures(const Nv2aWorldTexture *tex4, ColorSurface *color, GlDrawInfo *info, int shade)
{
    int snapshot = 0;
    for (int i = 0; i < 4; i++) {
        GLuint t2d = world.dummy_tex2d;
        GLuint tcube = world.dummy_cube;
        GLuint samp = world.present_sampler_point;
        const Nv2aWorldTexture *t = &tex4[i];

        if (shade && t->bytes) {
            int is_cube = 0;
            GLuint tex = texture_for(t, color, &snapshot, i, &is_cube);
            if (!tex) return 0;
            samp = sampler_for(t);
            if (!samp) return 0;
            if (is_cube) tcube = tex;
            else         t2d = tex;

            int rt = 0;
            if (t->desc.color == 0x12) {
                for (int j = 0; j < COLOR_SLOTS; j++) {
                    const ColorSurface *cs = &world.color[j];
                    if (cs->host && (const uint8_t *)cs->host == t->bytes &&
                        cs->width == WIDTH && cs->height == HEIGHT) {
                        rt = 2; break;
                    }
                }
            }
            if (rt == 2) {
                info->texture_scale[i][0] = t->normalized ? ((float)t->desc.width / (float)WIDTH) : (1.0f / (float)WIDTH);
                info->texture_scale[i][1] = t->normalized ? ((float)t->desc.height / (float)HEIGHT) : (1.0f / (float)HEIGHT);
            } else {
                info->texture_scale[i][0] = t->normalized ? 1.0f : (1.0f / (float)t->desc.width);
                info->texture_scale[i][1] = t->normalized ? 1.0f : (1.0f / (float)t->desc.height);
            }
            info->texture_scale[i][2] = 1.0f;
        }
        if (world.bound_tex2d[i] != t2d) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, t2d);
            world.bound_tex2d[i] = t2d;
        }
        if (world.bound_cube[i] != tcube) {
            glActiveTexture(GL_TEXTURE4 + i);
            glBindTexture(GL_TEXTURE_2D_ARRAY, tcube);
            world.bound_cube[i] = tcube;
        }
        if (world.bound_samp[i] != samp) {
            glBindSampler((GLuint)i, samp);
            glBindSampler((GLuint)(4 + i), samp);
            world.bound_samp[i] = samp;
        }
    }
    return 1;
}

static GLuint begin_occlusion_query_or_uav(int visibility, const Nv2aRenderState *s,
                                           int allow_uav, int *out_uav_used,
                                           unsigned *out_uav_slot, int *out_has_query)
{
    *out_uav_used = 0;
    *out_uav_slot = 0;
    *out_has_query = 0;
    if (!visibility || occlusion_conservative())
        return 0;
    if (allow_uav && visibility_uav_can_handle(s)) {
        *out_uav_used = 1;
        *out_uav_slot = begin_visibility_slot();
        return 0;
    }
    if (world.query_count == QUERY_SLOTS || world.event_count == REPORT_EVENTS)
        flush_visibility_reports(NV2A_FLUSH_SRC_INTERNAL);
    if (!world.queries[world.query_count])
        glGenQueries(1, &world.queries[world.query_count]);
    *out_has_query = 1;
    return world.queries[world.query_count];
}

static int draw_world(const Nv2aWorldDraw *draw)
{
    const Nv2aRenderState *s = draw->state;
    const int constant_color = s->blend_src == 0x8001 || s->blend_src == 0x8002 ||
                               s->blend_dst == 0x8001 || s->blend_dst == 0x8002;
    const int constant_alpha = s->blend_src == 0x8003 || s->blend_src == 0x8004 ||
                               s->blend_dst == 0x8003 || s->blend_dst == 0x8004;
    if (world.failed || !draw->vertex_count || draw->vertex_count > MAX_VERTICES ||
        (s->blend_enable && ((constant_color && constant_alpha) || s->blend_dst == 0x308)))
        return 0;
    if (draw->visibility && occlusion_conservative() &&
        !(s->color_mask & 0x01010101u) && !s->depth_write && !s->stencil_enable)
        return 1;
    if (!world.inited && !init_world())
        return 0;

    const int has_clip_plane = program_has_clip_plane(draw->program);
    const int shade = (s->color_mask & 0x01010101u) || s->alpha_test_enable || has_clip_plane;
    sync_incompatible(draw->color, draw->texture, shade);

    uint32_t dw = draw->width ? draw->width : WIDTH;
    uint32_t dh = draw->height ? draw->height : HEIGHT;
    uint32_t surf_w = (dw == 64 && dh == 64) ? 64u : WIDTH;
    uint32_t surf_h = (dw == 64 && dh == 64) ? 64u : HEIGHT;
    ColorSurface *color = bind_color(draw->color, surf_w, surf_h);
    DepthSurface *depth = draw->depth ? bind_depth(draw->depth, draw->stencil, draw->depth_stride, surf_w, surf_h) : NULL;
    if (!color || (draw->depth && !depth))
        return 0;

    GlCombinerConstants combiner;
    GlDrawInfo info = {0};
    info.half_dim[0] = (float)surf_w * 0.5f;
    info.half_dim[1] = (float)surf_h * 0.5f;
    info.clip_plane_mode = has_clip_plane ? s->clip_plane_mode : 0u;

    int uav_used = 0, has_query = 0;
    unsigned uav_slot = 0;
    GLuint query = begin_occlusion_query_or_uav(draw->visibility, s, !has_clip_plane, &uav_used, &uav_slot, &has_query);
    if (uav_used)
        info.visibility_slot = uav_slot;

    if (!bind_stage_textures(draw->texture, color, &info, shade))
        return 0;

    GLuint ps = world.ps_empty;
    uint32_t ps_id = 3;
    if (uav_used) {
        ps = world.ps_uav;
        ps_id = 2;
    } else if (shade) {
        pack_combiner(&combiner, draw->program);
        if (!world.have_combiner || memcmp(&world.last_combiner, &combiner, sizeof combiner) != 0) {
            upload_ubo(world.ubo_combiner, &combiner, sizeof combiner);
            world.last_combiner = combiner;
            world.have_combiner = 1;
        }
        memcpy(info.fog_color, draw->fog_color, sizeof info.fog_color);
        info.alpha[0] = s->alpha_ref & 0xFFu;
        info.alpha[1] = s->alpha_func;
        info.alpha[2] = s->alpha_test_enable;

        uint32_t jit_id = 0;
        GLuint jit_ps = gpu_gl_jit_get_ps(&combiner, s->alpha_test_enable, s->alpha_func, &jit_id);
        if (jit_ps) { ps = jit_ps; ps_id = jit_id; }
        else        { ps = world.ps_generic; ps_id = 1; }
    }

    if (!world.have_drawinfo || memcmp(&world.last_drawinfo, &info, sizeof info) != 0) {
        upload_ubo(world.ubo_drawinfo, &info, sizeof info);
        world.last_drawinfo = info;
        world.have_drawinfo = 1;
    }

    GLuint prog = gpu_gl_jit_link_pair(world.vs_prexform, 1, ps, ps_id);
    if (!prog) return 0;

    bind_targets(color, depth);
    apply_render_state(s, draw->depth);
    uint32_t sc_w = scale_dim_to_surface(dw, surf_w, color->tex_w);
    uint32_t sc_h = scale_dim_to_surface(dh, surf_h, color->tex_h);
    glScissor(0, 0, (GLsizei)sc_w, (GLsizei)sc_h);
    world.bound_sc_w = sc_w;
    world.bound_sc_h = sc_h;

    uint32_t base = upload_world_vertices(draw->vertices, draw->vertex_count);
    bind_program(prog);
    glBindVertexArray(world.world_vao);

    if (has_query) glBeginQuery(GL_SAMPLES_PASSED, query);
    glDrawArrays(GL_TRIANGLES, (GLint)base, (GLsizei)draw->vertex_count);
    if (has_query) {
        glEndQuery(GL_SAMPLES_PASSED);
        world.query_count++;
        enqueue_visibility((VisibilityEvent){.kind = VISIBILITY_SAMPLES, .query = query});
    } else if (uav_used) {
        enqueue_visibility((VisibilityEvent){.kind = VISIBILITY_UAV_SAMPLES, .slot = uav_slot});
    }

    color->dirty |= (s->color_mask != 0);
    if (s->color_mask & 0x00FFFFFFu) color->rgb_draws++;
    if (depth) depth->dirty |= ((s->depth_test_enable && s->depth_write) ||
                                (s->stencil_enable && (s->stencil_write_mask & 0xFFu)));
    world.draws++;
    world.draws_in_frame++;
    return 1;
}

static int draw_world_program(const Nv2aWorldDrawProgram *draw)
{
    const Nv2aRenderState *s = draw->state;
    const int constant_color = s->blend_src == 0x8001 || s->blend_src == 0x8002 ||
                               s->blend_dst == 0x8001 || s->blend_dst == 0x8002;
    const int constant_alpha = s->blend_src == 0x8003 || s->blend_src == 0x8004 ||
                               s->blend_dst == 0x8003 || s->blend_dst == 0x8004;
    if (world.failed || !draw->index_count ||
        (s->blend_enable && ((constant_color && constant_alpha) || s->blend_dst == 0x308)))
        return 0;
    if (draw->visibility && occlusion_conservative() &&
        !(s->color_mask & 0x01010101u) && !s->depth_write && !s->stencil_enable)
        return 1;
    if (!world.inited && !init_world())
        return 0;

    const int has_clip_plane = program_has_clip_plane(draw->program);
    const int shade = (s->color_mask & 0x01010101u) || s->alpha_test_enable || has_clip_plane;
    sync_incompatible(draw->color, draw->texture, shade);

    uint32_t dw = draw->width ? draw->width : WIDTH;
    uint32_t dh = draw->height ? draw->height : HEIGHT;
    uint32_t surf_w = (dw == 64 && dh == 64) ? 64u : WIDTH;
    uint32_t surf_h = (dw == 64 && dh == 64) ? 64u : HEIGHT;
    ColorSurface *color = bind_color(draw->color, surf_w, surf_h);
    DepthSurface *depth = draw->depth ? bind_depth(draw->depth, draw->stencil, draw->depth_stride, surf_w, surf_h) : NULL;
    if (!color || (draw->depth && !depth))
        return 0;

    GlCombinerConstants combiner;
    GlDrawInfo info = {0};
    info.half_dim[0] = (float)surf_w * 0.5f;
    info.half_dim[1] = (float)surf_h * 0.5f;
    info.clip_plane_mode = has_clip_plane ? s->clip_plane_mode : 0u;

    int uav_used = 0, has_query = 0;
    unsigned uav_slot = 0;
    GLuint query = begin_occlusion_query_or_uav(draw->visibility, s, !has_clip_plane, &uav_used, &uav_slot, &has_query);
    if (uav_used)
        info.visibility_slot = uav_slot;

    if (!bind_stage_textures(draw->texture, color, &info, shade))
        return 0;

    GLuint ps = world.ps_empty;
    uint32_t ps_id = 3;
    if (uav_used) {
        ps = world.ps_uav;
        ps_id = 2;
    } else if (shade) {
        pack_combiner(&combiner, draw->program);
        if (!world.have_combiner || memcmp(&world.last_combiner, &combiner, sizeof combiner) != 0) {
            upload_ubo(world.ubo_combiner, &combiner, sizeof combiner);
            world.last_combiner = combiner;
            world.have_combiner = 1;
        }
        memcpy(info.fog_color, draw->fog_color, sizeof info.fog_color);
        info.alpha[0] = s->alpha_ref & 0xFFu;
        info.alpha[1] = s->alpha_func;
        info.alpha[2] = s->alpha_test_enable;

        uint32_t jit_id = 0;
        GLuint jit_ps = gpu_gl_jit_get_ps(&combiner, s->alpha_test_enable, s->alpha_func, &jit_id);
        if (jit_ps) { ps = jit_ps; ps_id = jit_id; }
        else        { ps = world.ps_generic; ps_id = 1; }
    }
    if (!world.have_drawinfo || memcmp(&world.last_drawinfo, &info, sizeof info) != 0) {
        upload_ubo(world.ubo_drawinfo, &info, sizeof info);
        world.last_drawinfo = info;
        world.have_drawinfo = 1;
    }

    uint32_t vs_id = 2;
    GLuint jit_vs = gpu_gl_jit_get_vsh(draw->instructions, draw->instruction_count,
                                         draw->stream_mask, draw->program_revision, &vs_id);
    GLuint vs = jit_vs ? jit_vs : world.vs_vsh_gather;
    if (!jit_vs) vs_id = 2;

    uint32_t ins_base = 0, const_base = 0, words_base = 0, attrs_base = 0, defaults_base = 0, start_index = 0;
    if (!jit_vs) {
        if (!update_ssbo_ring(&world.ssbo_ins, 0, draw->instruction_count * NV2A_VSH_GPU_INST_STRIDE,
                              sizeof(uint32_t), draw->instructions, &ins_base))
            return 0;
    }
    if (draw->const_revision && draw->const_revision == world.last_const_rev && world.ssbo_const.buf) {
        const_base = world.ssbo_const.last_base;
    } else {
        if (!update_ssbo_ring(&world.ssbo_const, 1, draw->constant_count, 16u, draw->constants, &const_base))
            return 0;
        world.last_const_rev = draw->const_revision;
    }
    if (!update_ssbo_ring(&world.ssbo_words, 2, (draw->vertex_bytes + 3u) / 4u, 4u, draw->vertex_words, &words_base))
        return 0;
    if (!update_ssbo_ring(&world.ssbo_attrs, 3, 16u, 16u, draw->attributes, &attrs_base))
        return 0;
    if (!update_ssbo_ring(&world.ssbo_defaults, 4, 16u, 16u, draw->attribute_defaults, &defaults_base))
        return 0;
    if (!upload_indices(draw->index_count, draw->indices, &start_index))
        return 0;

    GlVshParams vp = {
        draw->instruction_count, draw->index_count, ins_base, const_base,
        draw->vertex_bytes, draw->stream_mask, draw->index_count, words_base,
        {draw->aa_scale[0], draw->aa_scale[1]},
        {draw->fog_param[0], draw->fog_param[1]},
        draw->fog_mode,
        {(float)surf_w * 0.5f, (float)surf_h * 0.5f},
        ((attrs_base / 16u) & 0xFFFFu) | (((defaults_base / 16u) & 0xFFFFu) << 16)
    };
    if (!world.have_vsh_params || memcmp(&world.last_vsh_params, &vp, sizeof vp) != 0) {
        upload_ubo(world.ubo_vsh, &vp, sizeof vp);
        world.last_vsh_params = vp;
        world.have_vsh_params = 1;
    }

    GLuint prog = gpu_gl_jit_link_pair(vs, vs_id, ps, ps_id);
    if (!prog) return 0;

    bind_targets(color, depth);
    apply_render_state(s, draw->depth);
    uint32_t sc_w = scale_dim_to_surface(dw, surf_w, color->tex_w);
    uint32_t sc_h = scale_dim_to_surface(dh, surf_h, color->tex_h);
    glScissor(0, 0, (GLsizei)sc_w, (GLsizei)sc_h);
    world.bound_sc_w = sc_w;
    world.bound_sc_h = sc_h;

    bind_program(prog);
    glBindVertexArray(world.empty_vao);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, world.vsh_ibo);

    if (has_query) glBeginQuery(GL_SAMPLES_PASSED, query);
    glDrawElements(GL_TRIANGLES, (GLsizei)draw->index_count, GL_UNSIGNED_INT,
                   (const void *)(uintptr_t)((size_t)start_index * 4u));
    if (has_query) {
        glEndQuery(GL_SAMPLES_PASSED);
        world.query_count++;
        enqueue_visibility((VisibilityEvent){.kind = VISIBILITY_SAMPLES, .query = query});
    } else if (uav_used) {
        enqueue_visibility((VisibilityEvent){.kind = VISIBILITY_UAV_SAMPLES, .slot = uav_slot});
    }

    color->dirty |= (s->color_mask != 0);
    if (s->color_mask & 0x00FFFFFFu) color->rgb_draws++;
    if (depth) depth->dirty |= ((s->depth_test_enable && s->depth_write) ||
                                (s->stencil_enable && (s->stencil_write_mask & 0xFFu)));
    world.draws++;
    world.draws_in_frame++;
    return 1;
}

/* ============================================================================
 * Presentation, Aspect Ratio Viewport, CAS, Screenshots, Overlay & Telemetry
 * ============================================================================ */

static void compute_aspect_viewport(uint32_t win_w, uint32_t win_h,
                                    int *vx, int *vy, int *vw, int *vh)
{
    present_cfg_ensure_init();
    int am = __atomic_load_n(&s_present_cfg.aspect_mode, __ATOMIC_RELAXED);
    double target = 16.0 / 9.0;
    switch (am) {
    case ASPECT_MODE_STRETCH:
        *vx = 0; *vy = 0; *vw = (int)win_w; *vh = (int)win_h;
        return;
    case ASPECT_MODE_4_3:   target = 4.0 / 3.0; break;
    case ASPECT_MODE_16_10: target = 16.0 / 10.0; break;
    case ASPECT_MODE_21_9:  target = 21.0 / 9.0; break;
    case ASPECT_MODE_32_9:  target = 32.0 / 9.0; break;
    case ASPECT_MODE_16_9:
    case ASPECT_MODE_AUTO:
    default:                target = 16.0 / 9.0; break;
    }

    double win_aspect = (double)win_w / (double)(win_h ? win_h : 1u);
    if (fabs(win_aspect - target) < 0.01) {
        *vx = 0; *vy = 0; *vw = (int)win_w; *vh = (int)win_h;
    } else if (win_aspect > target) {
        int w = (int)((double)win_h * target + 0.5);
        *vx = ((int)win_w - w) / 2;
        *vy = 0;
        *vw = w;
        *vh = (int)win_h;
    } else {
        int h = (int)((double)win_w / target + 0.5);
        *vx = 0;
        *vy = ((int)win_h - h) / 2;
        *vw = (int)win_w;
        *vh = h;
    }
}

static void write_bmp_bottom_up_bgra(const char *path, uint32_t w, uint32_t h, const uint8_t *bgra)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint32_t row = w * 4u;
    uint32_t img_size = row * h;
    uint8_t hdr[54] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    uint32_t fsize = 54u + img_size;
    uint32_t off = 54u;
    uint32_t dib = 40u;
    int32_t iw = (int32_t)w, ih = (int32_t)h;
    uint16_t planes = 1, bpp = 32;
    memcpy(hdr + 2, &fsize, 4);
    memcpy(hdr + 10, &off, 4);
    memcpy(hdr + 14, &dib, 4);
    memcpy(hdr + 18, &iw, 4);
    memcpy(hdr + 22, &ih, 4);
    memcpy(hdr + 26, &planes, 2);
    memcpy(hdr + 28, &bpp, 2);
    memcpy(hdr + 34, &img_size, 4);
    fwrite(hdr, sizeof hdr, 1, f);
    fwrite(bgra, img_size, 1, f);
    fclose(f);
}

static void maybe_capture_screenshot(uint32_t win_w, uint32_t win_h, int f12_pressed)
{
    static uint32_t s_pres_count = 0;
    static int s_sec_idx = 0;
    static uint32_t s_secs[32];
    static int s_sec_count = -1;
    static int64_t s_start_ns = 0;

    uint32_t n = s_pres_count++;
    const char *dir = getenv("RECOMP_SCREENSHOT_DIR");
    int take = f12_pressed;

    if (dir && *dir) {
        const char *ev_env = getenv("RECOMP_SCREENSHOT_EVERY");
        if (ev_env && atoi(ev_env) > 0 && (n % (uint32_t)atoi(ev_env)) == 0)
            take = 1;
        if (s_sec_count < 0) {
            s_sec_count = 0;
            const char *se = getenv("RECOMP_SCREENSHOT_SECONDS");
            if (se && *se) {
                char buf[256];
                snprintf(buf, sizeof buf, "%s", se);
                char *p = buf;
                while (*p && s_sec_count < 32) {
                    s_secs[s_sec_count++] = (uint32_t)strtoul(p, &p, 10);
                    if (*p == ',') p++;
                }
            }
            s_start_ns = world_ticks_ns();
        }
        if (s_sec_idx < s_sec_count) {
            double elapsed_s = (double)(world_ticks_ns() - s_start_ns) / 1e9;
            if (elapsed_s >= (double)s_secs[s_sec_idx]) {
                take = 1;
                s_sec_idx++;
            }
        }
    }
    if (!take) return;
    if (!dir || !*dir) dir = "screenshots";
    mkdir(dir, 0755);

    size_t need = (size_t)win_w * win_h;
    if (need > world.readback_scratch_cap) {
        uint32_t *p = (uint32_t *)realloc(world.readback_scratch, need * 4u);
        if (!p) return;
        world.readback_scratch = p;
        world.readback_scratch_cap = need;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, (GLsizei)win_w, (GLsizei)win_h, GL_BGRA, GL_UNSIGNED_BYTE, world.readback_scratch);
    char path[512];
    snprintf(path, sizeof path, "%s/present-%05u.bmp", dir, n);
    write_bmp_bottom_up_bgra(path, win_w, win_h, (const uint8_t *)world.readback_scratch);
    fprintf(stderr, "[GL-WORLD] screenshot: %s (%ux%u)\n", path, win_w, win_h);
}

static int present_world(const void *target, uint32_t pitch)
{
    if (world.failed) return 0;
    if (!world.inited && !init_world()) return 0;
    if (!target || pitch != WIDTH * 4u) return 0;

    ColorSurface *surface = NULL;
    for (int i = 0; i < COLOR_SLOTS; i++) {
        if (world.color[i].host == target &&
            world.color[i].width == WIDTH && world.color[i].height == HEIGHT) {
            surface = &world.color[i];
            break;
        }
    }
    if (!surface || !surface->rgb_draws)
        return 0;

    uint32_t win_w = WIDTH, win_h = HEIGHT;
    xbox_FramebufferWindowGetDrawableSize(&win_w, &win_h);

    present_cfg_ensure_init();
    int want_vsync = __atomic_load_n(&s_present_cfg.vsync, __ATOMIC_RELAXED);
    if (want_vsync != world.last_vsync) {
        SDL_GL_SetSwapInterval(want_vsync);
        world.last_vsync = want_vsync;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    world.bound_fbo = 0;
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    glViewport(0, 0, (GLsizei)win_w, (GLsizei)win_h);
    glScissor(0, 0, (GLsizei)win_w, (GLsizei)win_h);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    int vx = 0, vy = 0, vw = (int)win_w, vh = (int)win_h;
    compute_aspect_viewport(win_w, win_h, &vx, &vy, &vw, &vh);
    glViewport(vx, vy, vw, vh);
    glScissor(vx, vy, vw, vh);
    world.bound_vp_w = world.bound_vp_h = 0;
    world.bound_sc_w = world.bound_sc_h = 0;

    int use_cas = __atomic_load_n(&s_present_cfg.cas, __ATOMIC_RELAXED);
    bind_program(use_cas ? world.present_prog_cas : world.present_prog_linear);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, surface->tex);
    glBindSampler(0, world.present_sampler_linear);
    world.bound_tex2d[0] = surface->tex;
    world.bound_samp[0] = world.present_sampler_linear;
    glBindVertexArray(world.empty_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    /* Render in-game F1 overlay & live FPS HUD at full native resolution */
    glViewport(0, 0, (GLsizei)win_w, (GLsizei)win_h);
    glScissor(0, 0, (GLsizei)win_w, (GLsizei)win_h);
    overlay_render_gl(win_w, win_h);
    reset_gl_caches();

    int f12 = xbox_FramebufferWindowConsumeScreenshot();
    maybe_capture_screenshot(win_w, win_h, f12);

    SDL_GL_SwapWindow(world.win);

    /* Update live FPS telemetry + title bar */
    static uint32_t s_fps_frames = 0;
    static int64_t s_fps_last_ns = 0;
    s_fps_frames++;
    s_last_draws_in_frame = world.draws_in_frame;
    int64_t now_ns = world_ticks_ns();
    if (!s_fps_last_ns)
        s_fps_last_ns = now_ns;
    if (now_ns - s_fps_last_ns >= 500000000LL) {
        double elapsed_ms = (double)(now_ns - s_fps_last_ns) / 1e6;
        s_live_fps = (double)s_fps_frames * 1000.0 / elapsed_ms;
        s_live_frame_ms = elapsed_ms / (double)s_fps_frames;
        s_fps_frames = 0;
        s_fps_last_ns = now_ns;

        int show_fps = __atomic_load_n(&s_present_cfg.show_fps, __ATOMIC_RELAXED);
        const char *base_title = s_present_cfg.base_title;
        if (show_fps) {
            uint32_t tw, th;
            surface_dims(WIDTH, HEIGHT, &tw, &th);
            char title[256];
            snprintf(title, sizeof title, "%s  |  %.1f FPS (%.2f ms)  |  %ux (%ux%u)  |  %u draws",
                     base_title, s_live_fps, s_live_frame_ms,
                     world_res_scale(), tw, th,
                     s_last_draws_in_frame);
            xbox_FramebufferWindowSetTitleText(title);
        } else {
            xbox_FramebufferWindowSetTitleText(base_title);
        }
    }

    /* Frame rate limiter (RECOMP_FPS_LIMIT / live overlay override) */
    {
        int fps_lim = __atomic_load_n(&s_present_cfg.fps_limit, __ATOMIC_RELAXED);
        static int64_t s_last_present_ns = 0;
        if (fps_lim > 0) {
            int64_t target_ns = 1000000000LL / fps_lim;
            int64_t cur = world_ticks_ns();
            if (s_last_present_ns && cur - s_last_present_ns < target_ns) {
                int64_t rem = target_ns - (cur - s_last_present_ns);
                if (rem > 1500000LL) {
                    struct timespec req = {0, (long)(rem - 1000000LL)};
                    nanosleep(&req, NULL);
                }
                while (world_ticks_ns() - s_last_present_ns < target_ns) {}
            }
        }
        s_last_present_ns = world_ticks_ns();
    }

    world.draws_in_frame = 0;
    return 1;
}

static const Nv2aWorldBackend g_world_backend_gl = {
    .draw                    = draw_world,
    .draw_program            = draw_world_program,
    .sync                    = sync_world,
    .clear_color             = clear_color,
    .clear_depth             = clear_depth,
    .clear_visibility        = clear_visibility,
    .queue_visibility_report = queue_visibility_report,
    .flush_visibility_reports = flush_visibility_reports,
    .present                 = present_world,
};

void bf2_register_gpu_world(void)
{
    const char *e = getenv("RECOMP_GPU_WORLD");
    if (e && strcmp(e, "0") == 0) {
        nv2a_set_world_backend(NULL);
        return;
    }
    nv2a_set_world_backend(&g_world_backend_gl);
}

#endif /* !_WIN32 */
