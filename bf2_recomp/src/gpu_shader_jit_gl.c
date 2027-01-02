/*
 * gpu_shader_jit_gl.c - OpenGL 4.3 Core GLSL JIT Compiler & Program Cache
 *
 * Mirrors gpu_shader_jit.c's exact NV2A vertex program & register combiner
 * translation to GLSL 4.30 Core, with an in-memory cache of linked programs.
 */
#if !defined(_WIN32)

#include "gpu_shader_jit_gl.h"
#include "nv2a_vsh_interp.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The instruction layout is defined by nv2a_vsh_export_gpu(). */
enum {
    VSH_INST_STRIDE  = NV2A_VSH_GPU_INST_STRIDE,
    VSH_I_MAC        = 0,
    VSH_I_ILU        = 1,
    VSH_I_MAC_MASK   = 2,
    VSH_I_ILU_MASK   = 3,
    VSH_I_MAC_DST    = 4,
    VSH_I_ILU_DST    = 5,
    VSH_I_OMASK      = 6,
    VSH_I_OADDR      = 7,
    VSH_I_TO_O       = 8,
    VSH_I_FROM_ILU   = 9,
    VSH_I_FINAL      = 10,
    VSH_I_READS      = 11,
    VSH_SRC_STRIDE   = 10,
    VSH_S_MUX        = 0,
    VSH_S_IDX        = 1,
    VSH_S_NEG        = 2,
    VSH_S_REL        = 3,
    VSH_S_IDENT      = 4,
    VSH_S_SW0        = 5,
    VSH_S_CONST      = 9,
    VSH_DEC_TEMP     = 1,
    VSH_DEC_INPUT    = 2
};
#define VSH_SRC_BASE(k) (12u + (k) * VSH_SRC_STRIDE)

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    int oom;
} StrBuf;

static void sb_init(StrBuf *sb, size_t init_cap)
{
    sb->len = 0;
    sb->cap = init_cap ? init_cap : 4096;
    sb->data = (char *)malloc(sb->cap);
    sb->oom = sb->data ? 0 : 1;
    if (sb->data)
        sb->data[0] = '\0';
}

static void sb_free(StrBuf *sb)
{
    free(sb->data);
    sb->data = NULL;
    sb->len = sb->cap = 0;
}

static void sb_appendf(StrBuf *sb, const char *fmt, ...)
{
    if (sb->oom)
        return;
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(sb->data + sb->len, sb->cap - sb->len, fmt, ap);
        va_end(ap);
        if (n < 0) {
            sb->oom = 1;
            return;
        }
        if ((size_t)n < sb->cap - sb->len) {
            sb->len += (size_t)n;
            return;
        }
        size_t new_cap = sb->cap * 2;
        if (new_cap < sb->len + (size_t)n + 1)
            new_cap = sb->len + (size_t)n + 4096;
        char *p = (char *)realloc(sb->data, new_cap);
        if (!p) {
            sb->oom = 1;
            return;
        }
        sb->data = p;
        sb->cap = new_cap;
    }
}

static uint64_t hash_u32_slice(uint64_t h, const uint32_t *data, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        h ^= data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static int env_enabled_default_on(const char *name, int *cache)
{
    if (*cache < 0) {
        const char *e = getenv(name);
        *cache = (!e || (strcmp(e, "0") != 0 && strcmp(e, "cpu") != 0)) ? 1 : 0;
    }
    return *cache;
}

GLuint gpu_gl_compile_shader(GLenum type, const char *src, const char *label)
{
    GLuint sh = glCreateShader(type);
    if (!sh)
        return 0;
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(sh, (GLsizei)sizeof log, NULL, log);
        fprintf(stderr, "[GL-SHADER] %s compile failed: %s\n", label ? label : "shader", log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

GLuint gpu_gl_link_shaders(GLuint vs, GLuint ps, const char *label)
{
    if (!vs && !ps)
        return 0;
    GLuint prog = glCreateProgram();
    if (!prog)
        return 0;
    if (vs) glAttachShader(prog, vs);
    if (ps) glAttachShader(prog, ps);
    glLinkProgram(prog);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetProgramInfoLog(prog, (GLsizei)sizeof log, NULL, log);
        fprintf(stderr, "[GL-SHADER] %s link failed: %s\n", label ? label : "program", log);
        glDeleteProgram(prog);
        return 0;
    }
    if (vs) glDetachShader(prog, vs);
    if (ps) glDetachShader(prog, ps);
    return prog;
}

/* ============================================================================
 * 1. GLSL Vertex Program JIT Compiler & Cache
 * ============================================================================ */

enum {
    VSH_CACHE_BUCKETS = 1024,
    VSH_CACHE_MAX     = 512,
    VSH_MAX_INS       = 136
};

typedef struct {
    int used;
    uint64_t hash;
    uint32_t ins_count;
    uint32_t stream_mask;
    uint32_t *ins_copy;
    GLuint shader;
    uint32_t shader_id;
} VshCacheEntry;

typedef struct {
    uint32_t rev;
    uint32_t count;
    uint32_t mask16;
    GLuint shader;
    uint32_t shader_id;
} VshRevSlot;

static VshCacheEntry s_vsh_cache[VSH_CACHE_BUCKETS];
static VshRevSlot s_vsh_rev_cache[64];
static unsigned s_vsh_count = 0;
static uint64_t s_vsh_hits = 0, s_vsh_misses = 0, s_vsh_fails = 0;
static int s_vsh_jit_enabled = -1;
static uint32_t s_next_vsh_id = 100;

static const char *VSH_GL_PREAMBLE =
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
"    uint b = load_vertex_word(w + 1u);\n"
"    return (a >> s) | (b << (32u - s));\n"
"}\n"
"vec4 gather_stream_attr(uint k, uint vindex, uint attr_base) {\n"
"    uvec4 desc = g_attributes[attr_base + k];\n"
"    uint base = desc.x + vindex * desc.y;\n"
"    uint type = desc.z;\n"
"    uint size = desc.w;\n"
"    vec4 r = vec4(0.0, 0.0, 0.0, 1.0);\n"
"    if (type == 2u) {\n"
"        if (size > 0u) r.x = uintBitsToFloat(load_unaligned_u32(base + 0u));\n"
"        if (size > 1u) r.y = uintBitsToFloat(load_unaligned_u32(base + 4u));\n"
"        if (size > 2u) r.z = uintBitsToFloat(load_unaligned_u32(base + 8u));\n"
"        if (size > 3u) r.w = uintBitsToFloat(load_unaligned_u32(base + 12u));\n"
"    } else if (type == 0u) {\n"
"        uint pk = load_unaligned_u32(base);\n"
"        uint c0 = (pk >> 16u) & 0xffu;\n"
"        uint c1 = (pk >> 8u) & 0xffu;\n"
"        uint c2 = pk & 0xffu;\n"
"        uint c3 = (pk >> 24u) & 0xffu;\n"
"        r = vec4(float(c0), float(c1), float(c2), float(c3)) / 255.0;\n"
"    } else if (type == 4u) {\n"
"        uint pk = load_unaligned_u32(base);\n"
"        uint c0 = pk & 0xffu;\n"
"        uint c1 = (pk >> 8u) & 0xffu;\n"
"        uint c2 = (pk >> 16u) & 0xffu;\n"
"        uint c3 = (pk >> 24u) & 0xffu;\n"
"        r = vec4(float(c0), float(c1), float(c2), float(c3)) / 255.0;\n"
"    } else if (type == 1u || type == 5u) {\n"
"        uint w0 = load_unaligned_u32(base + 0u);\n"
"        uint w1 = (size > 2u) ? load_unaligned_u32(base + 4u) : 0u;\n"
"        int s0 = int((w0 & 0xFFFFu) << 16) >> 16;\n"
"        int s1 = int(w0) >> 16;\n"
"        int s2 = int((w1 & 0xFFFFu) << 16) >> 16;\n"
"        int s3 = int(w1) >> 16;\n"
"        if (size > 0u) r.x = (type == 1u) ? (float(s0) / 32767.0) : float(s0);\n"
"        if (size > 1u) r.y = (type == 1u) ? (float(s1) / 32767.0) : float(s1);\n"
"        if (size > 2u) r.z = (type == 1u) ? (float(s2) / 32767.0) : float(s2);\n"
"        if (size > 3u) r.w = (type == 1u) ? (float(s3) / 32767.0) : float(s3);\n"
"    } else if (type == 6u) {\n"
"        uint p = load_unaligned_u32(base);\n"
"        int x = int(p << 21) >> 21;\n"
"        int y = int((p >> 11u) << 21) >> 21;\n"
"        int z = int((p >> 22u) << 22) >> 22;\n"
"        r = vec4(float(x) / 1023.0, float(y) / 1023.0, float(z) / 511.0, 1.0);\n"
"    }\n"
"    return r;\n"
"}\n"
"vec4 vsh_splat(float x) { return vec4(x, x, x, x); }\n"
"vec4 read_relative_constant(uint index, int a0) {\n"
"    int address = int(index) + a0;\n"
"    return g_const[g_const_base + uint(address >= 0 && address < 192 ? address : 0)];\n"
"}\n"
"vec4 vsh_rcc(float x) {\n"
"    if (abs(x) < 1e-20) x = (x < 0.0) ? -1e-20 : 1e-20;\n"
"    float r = clamp(1.0 / x, -3.4e38, 3.4e38);\n"
"    return vec4(r, r, r, r);\n"
"}\n"
"vec4 vsh_exp(float x) {\n"
"    vec4 r;\n"
"    r.x = pow(2.0, floor(x));\n"
"    r.y = x - floor(x);\n"
"    r.z = pow(2.0, x);\n"
"    r.w = 1.0;\n"
"    return r;\n"
"}\n"
"vec4 vsh_log(float x) {\n"
"    float a = abs(x);\n"
"    if (a < 1e-30) return vec4(-3.4e38, 1.0, -3.4e38, 1.0);\n"
"    float e = floor(log2(a));\n"
"    vec4 r;\n"
"    r.x = e;\n"
"    r.y = a / exp2(e);\n"
"    r.z = log2(a);\n"
"    r.w = 1.0;\n"
"    return r;\n"
"}\n"
"vec4 vsh_lit(vec4 v) {\n"
"    float e = clamp(v.w, -128.0, 128.0);\n"
"    return vec4(1.0, max(v.x, 0.0), (v.x > 0.0 && v.y > 0.0) ? pow(v.y, e) : 0.0, 1.0);\n"
"}\n"
"float eval_fog(float fog_in) {\n"
"    if (g_fog_mode == 0u) return 1.0;\n"
"    float f = 1.0;\n"
"    if (g_fog_mode == 0x2601u) {\n"
"        float d = g_fog_param.y - g_fog_param.x;\n"
"        f = abs(d) > 1e-6 ? (g_fog_param.y - fog_in) / d : 1.0;\n"
"    } else if (g_fog_mode == 0x0800u || g_fog_mode == 0x0802u) {\n"
"        f = exp(-g_fog_param.x * abs(fog_in));\n"
"    } else if (g_fog_mode == 0x0801u || g_fog_mode == 0x0803u) {\n"
"        float d = g_fog_param.x * fog_in;\n"
"        f = exp(-(d * d));\n"
"    }\n"
"    return clamp(f, 0.0, 1.0);\n"
"}\n";

static void mask_to_swiz(uint32_t mask, char out[5])
{
    int p = 0;
    if (mask & 8u) out[p++] = 'x';
    if (mask & 4u) out[p++] = 'y';
    if (mask & 2u) out[p++] = 'z';
    if (mask & 1u) out[p++] = 'w';
    out[p] = '\0';
}

static void emit_vsh_src(StrBuf *sb, const uint32_t *src)
{
    static const char ch[4] = {'x', 'y', 'z', 'w'};
    uint32_t mux = src[VSH_S_MUX];
    uint32_t neg = src[VSH_S_NEG];

    if (neg)
        sb_appendf(sb, "(-(");
    if (mux == VSH_DEC_TEMP) {
        uint32_t idx = src[VSH_S_IDX];
        sb_appendf(sb, "r%u", idx <= 12u ? idx : 12u);
    } else if (mux == VSH_DEC_INPUT) {
        uint32_t idx = src[VSH_S_IDX];
        if (idx > 15u) idx = 15u;
        sb_appendf(sb, "v%u", idx);
    } else {
        uint32_t ci = src[VSH_S_CONST];
        if (src[VSH_S_REL]) {
            sb_appendf(sb, "read_relative_constant(%uu, a0)", ci);
        } else {
            if (ci >= NV2A_VSH_CONSTANTS) ci = 0;
            sb_appendf(sb, "g_const[g_const_base + %uu]", ci);
        }
    }
    if (!src[VSH_S_IDENT]) {
        uint32_t s0 = src[VSH_S_SW0 + 0] & 3u;
        uint32_t s1 = src[VSH_S_SW0 + 1] & 3u;
        uint32_t s2 = src[VSH_S_SW0 + 2] & 3u;
        uint32_t s3 = src[VSH_S_SW0 + 3] & 3u;
        sb_appendf(sb, ".%c%c%c%c", ch[s0], ch[s1], ch[s2], ch[s3]);
    }
    if (neg)
        sb_appendf(sb, "))");
}

static void emit_vsh_masked_assign(StrBuf *sb, const char *dst, const char *val, uint32_t mask)
{
    mask &= 15u;
    if (!mask)
        return;
    if (mask == 15u) {
        sb_appendf(sb, "    %s = %s;\n", dst, val);
    } else {
        char sw[5];
        mask_to_swiz(mask, sw);
        sb_appendf(sb, "    %s.%s = (%s).%s;\n", dst, sw, val, sw);
    }
}

static const char *vsh_out_reg_name(uint32_t oaddr)
{
    switch (oaddr) {
    case 0:  return "r12";
    case 3:  return "o_d0";
    case 4:  return "o_d1";
    case 5:  return "o_fog";
    case 9:  return "o_tex0";
    case 10: return "o_tex1";
    case 11: return "o_tex2";
    case 12: return "o_tex3";
    default: return NULL;
    }
}

static GLuint compile_vsh_gl(const uint32_t *instructions, uint32_t ins_count, uint32_t stream_mask)
{
    uint32_t count = ins_count < VSH_MAX_INS ? ins_count : VSH_MAX_INS;
    uint32_t used_inputs = 0;
    uint32_t active_count = 0;

    for (uint32_t i = 0; i < count; i++) {
        const uint32_t *ins = instructions + (size_t)i * VSH_INST_STRIDE;
        uint32_t reads = ins[VSH_I_READS];
        for (uint32_t k = 0; k < 3; k++) {
            if (reads & (1u << k)) {
                const uint32_t *src = ins + VSH_SRC_BASE(k);
                if (src[VSH_S_MUX] == VSH_DEC_INPUT) {
                    uint32_t idx = src[VSH_S_IDX];
                    if (idx > 15u) idx = 15u;
                    used_inputs |= (1u << idx);
                }
            }
        }
        active_count = i + 1;
        if (ins[VSH_I_FINAL])
            break;
    }

    StrBuf sb;
    sb_init(&sb, 8192 + active_count * 256);
    sb_appendf(&sb, "%s", VSH_GL_PREAMBLE);
    sb_appendf(&sb,
        "void main() {\n"
        "    uint index = uint(gl_VertexID);\n"
        "    uint attr_base = (g_transform_reserved & 0xFFFFu) * 16u;\n"
        "    uint def_base = (g_transform_reserved >> 16) * 16u;\n");

    for (uint32_t k = 0; k < 16; k++) {
        if (!(used_inputs & (1u << k)))
            continue;
        if (stream_mask & (1u << k))
            sb_appendf(&sb, "    vec4 v%u = gather_stream_attr(%uu, index, attr_base);\n", k, k);
        else
            sb_appendf(&sb, "    vec4 v%u = g_attribute_defaults[def_base + %uu];\n", k, k);
    }

    sb_appendf(&sb,
        "    vec4 r0=vec4(0.0),r1=vec4(0.0),r2=vec4(0.0),r3=vec4(0.0),r4=vec4(0.0),r5=vec4(0.0);\n"
        "    vec4 r6=vec4(0.0),r7=vec4(0.0),r8=vec4(0.0),r9=vec4(0.0),r10=vec4(0.0),r11=vec4(0.0),r12=vec4(0.0);\n"
        "    vec4 o_d0 = vec4(0.0,0.0,0.0,1.0), o_d1 = vec4(0.0,0.0,0.0,1.0), o_fog = vec4(0.0);\n"
        "    vec4 o_tex0 = vec4(0.0,0.0,0.0,1.0), o_tex1 = vec4(0.0,0.0,0.0,1.0);\n"
        "    vec4 o_tex2 = vec4(0.0,0.0,0.0,1.0), o_tex3 = vec4(0.0,0.0,0.0,1.0);\n"
        "    int a0 = 0;\n"
        "    vec4 _a, _b, _c, _m, _i;\n");

    for (uint32_t i = 0; i < active_count; i++) {
        const uint32_t *ins = instructions + (size_t)i * VSH_INST_STRIDE;
        uint32_t mac = ins[VSH_I_MAC];
        uint32_t ilu = ins[VSH_I_ILU];
        uint32_t mac_mask = ins[VSH_I_MAC_MASK] & 15u;
        uint32_t ilu_mask = ins[VSH_I_ILU_MASK] & 15u;
        uint32_t mac_dst = ins[VSH_I_MAC_DST];
        uint32_t ilu_dst = ins[VSH_I_ILU_DST];
        uint32_t omask = ins[VSH_I_OMASK] & 15u;
        uint32_t oaddr = ins[VSH_I_OADDR];
        uint32_t to_o = ins[VSH_I_TO_O];
        uint32_t from_ilu = ins[VSH_I_FROM_ILU];
        uint32_t reads = ins[VSH_I_READS];

        int need_mac_write = (mac_mask && mac_dst <= 12) || (omask && to_o && !from_ilu && vsh_out_reg_name(oaddr));
        int need_ilu_write = (ilu_mask && ilu_dst <= 12) || (omask && to_o && from_ilu && vsh_out_reg_name(oaddr));
        int need_arl = (mac == 13);

        if (!need_mac_write && !need_ilu_write && !need_arl)
            continue;

        if (reads & 1u) {
            sb_appendf(&sb, "    _a = ");
            emit_vsh_src(&sb, ins + VSH_SRC_BASE(0));
            sb_appendf(&sb, ";\n");
        } else if (mac) {
            sb_appendf(&sb, "    _a = vec4(0.0);\n");
        }
        if (reads & 2u) {
            sb_appendf(&sb, "    _b = ");
            emit_vsh_src(&sb, ins + VSH_SRC_BASE(1));
            sb_appendf(&sb, ";\n");
        } else if (mac) {
            sb_appendf(&sb, "    _b = vec4(0.0);\n");
        }
        if (reads & 4u) {
            sb_appendf(&sb, "    _c = ");
            emit_vsh_src(&sb, ins + VSH_SRC_BASE(2));
            sb_appendf(&sb, ";\n");
        } else if (mac || ilu) {
            sb_appendf(&sb, "    _c = vec4(0.0);\n");
        }

        if (need_mac_write || need_arl) {
            switch (mac) {
            case 0:  sb_appendf(&sb, "    _m = vec4(0.0);\n"); break;
            case 1:  sb_appendf(&sb, "    _m = _a;\n"); break;
            case 2:  sb_appendf(&sb, "    _m = _a * _b;\n"); break;
            case 3:  sb_appendf(&sb, "    _m = _a + _c;\n"); break;
            case 4:  sb_appendf(&sb, "    _m = (_a * _b) + _c;\n"); break;
            case 5:  sb_appendf(&sb, "    _m = vsh_splat(dot(_a.xyz, _b.xyz));\n"); break;
            case 6:  sb_appendf(&sb, "    _m = vsh_splat(dot(_a.xyz, _b.xyz) + _b.w);\n"); break;
            case 7:  sb_appendf(&sb, "    _m = vsh_splat(dot(_a, _b));\n"); break;
            case 8:  sb_appendf(&sb, "    _m = vec4(1.0, _a.y * _b.y, _a.z, _b.w);\n"); break;
            case 9:  sb_appendf(&sb, "    _m = min(_a, _b);\n"); break;
            case 10: sb_appendf(&sb, "    _m = max(_a, _b);\n"); break;
            case 11: sb_appendf(&sb, "    _m = mix(vec4(1.0), vec4(0.0), greaterThanEqual(_a, _b));\n"); break;
            case 12: sb_appendf(&sb, "    _m = mix(vec4(0.0), vec4(1.0), greaterThanEqual(_a, _b));\n"); break;
            case 13: sb_appendf(&sb, "    a0 = int(floor(_a.x + 0.001)); _m = _a;\n"); break;
            default: sb_appendf(&sb, "    _m = _a;\n"); break;
            }
        }
        if (need_ilu_write) {
            switch (ilu) {
            case 0:  sb_appendf(&sb, "    _i = vec4(0.0);\n"); break;
            case 1:  sb_appendf(&sb, "    _i = _c;\n"); break;
            case 2:  sb_appendf(&sb, "    _i = vsh_splat(1.0 / _c.x);\n"); break;
            case 3:  sb_appendf(&sb, "    _i = vsh_rcc(_c.x);\n"); break;
            case 4:  sb_appendf(&sb, "    _i = vsh_splat(inversesqrt(abs(_c.x)));\n"); break;
            case 5:  sb_appendf(&sb, "    _i = vsh_exp(_c.x);\n"); break;
            case 6:  sb_appendf(&sb, "    _i = vsh_log(_c.x);\n"); break;
            case 7:  sb_appendf(&sb, "    _i = vsh_lit(_c);\n"); break;
            default: sb_appendf(&sb, "    _i = _c;\n"); break;
            }
        }

        if (mac_mask && mac_dst <= 12) {
            char dst[8];
            snprintf(dst, sizeof dst, "r%u", mac_dst);
            emit_vsh_masked_assign(&sb, dst, "_m", mac_mask);
        }
        if (ilu_mask && ilu_dst <= 12) {
            char dst[8];
            snprintf(dst, sizeof dst, "r%u", ilu_dst);
            emit_vsh_masked_assign(&sb, dst, "_i", ilu_mask);
        }
        if (omask && to_o) {
            const char *oname = vsh_out_reg_name(oaddr);
            if (oname)
                emit_vsh_masked_assign(&sb, oname, from_ilu ? "_i" : "_m", omask);
        }
    }

    /* Top-down FBO coordinates: y=0 maps to NDC -1 (FBO row 0) so textures &
     * guest memory match 1-to-1 without per-surface vertical flips. glClipControl
     * handles [0,1] depth range matching D3D11 directly. */
    sb_appendf(&sb,
        "    float w = r12.w;\n"
        "    if (w == 0.0 && floatBitsToUint(w) == 0u) w = 1.0;\n"
        "    vec2 pos_xy = r12.xy * g_aa_scale;\n"
        "    vec2 hd = g_half_dim_x > 0.0 ? vec2(g_half_dim_x, g_half_dim_y) : vec2(320.0, 240.0);\n"
        "    gl_Position = vec4((pos_xy.x / hd.x - 1.0) * w,\n"
        "                       (pos_xy.y / hd.y - 1.0) * w,\n"
        "                       (r12.z / 33554432.0) * w, w);\n"
        "    v_diffuse = clamp(o_d0, 0.0, 1.0);\n"
        "    v_specular = clamp(o_d1, 0.0, 1.0);\n"
        "    float inv_w = 1.0 / w;\n"
        "    v_tc0 = o_tex0 * inv_w;\n"
        "    v_tc1 = o_tex1 * inv_w;\n"
        "    v_tc2 = o_tex2 * inv_w;\n"
        "    v_tc3 = o_tex3 * inv_w;\n"
        "    v_fog = eval_fog(o_fog.x);\n"
        "}\n");

    GLuint vs = 0;
    if (!sb.oom)
        vs = gpu_gl_compile_shader(GL_VERTEX_SHADER, sb.data, "vsh_jit.glsl");
    sb_free(&sb);
    return vs;
}

GLuint gpu_gl_jit_get_vsh(const uint32_t *instructions,
                          uint32_t instruction_count,
                          uint32_t stream_mask,
                          uint32_t program_revision,
                          uint32_t *out_shader_id)
{
    if (out_shader_id) *out_shader_id = 0;
    if (!instructions || !env_enabled_default_on("RECOMP_VSH_JIT", &s_vsh_jit_enabled))
        return 0;

    uint32_t count = instruction_count < VSH_MAX_INS ? instruction_count : VSH_MAX_INS;
    uint32_t mask16 = stream_mask & 0xFFFFu;

    VshRevSlot *rslot = NULL;
    if (program_revision) {
        rslot = &s_vsh_rev_cache[(program_revision ^ (mask16 * 2654435761u)) & 63u];
        if (rslot->rev == program_revision && rslot->mask16 == mask16 && rslot->count == count) {
            s_vsh_hits++;
            if (out_shader_id) *out_shader_id = rslot->shader_id;
            return rslot->shader;
        }
    }

    size_t words = (size_t)count * VSH_INST_STRIDE;
    uint64_t h = 14695981039346656037ULL;
    h ^= count; h *= 1099511628211ULL;
    h ^= mask16; h *= 1099511628211ULL;
    h = hash_u32_slice(h, instructions, words);

    unsigned slot = (unsigned)(h & (VSH_CACHE_BUCKETS - 1));
    for (unsigned probe = 0; probe < VSH_CACHE_BUCKETS; probe++) {
        VshCacheEntry *e = &s_vsh_cache[(slot + probe) & (VSH_CACHE_BUCKETS - 1)];
        if (!e->used) {
            if (s_vsh_count >= VSH_CACHE_MAX)
                return 0;
            uint32_t *copy = NULL;
            if (words) {
                copy = (uint32_t *)malloc(words * sizeof(uint32_t));
                if (!copy)
                    return 0;
                memcpy(copy, instructions, words * sizeof(uint32_t));
            }
            s_vsh_misses++;
            GLuint vs = compile_vsh_gl(instructions, count, mask16);
            if (!vs)
                s_vsh_fails++;
            e->used = 1;
            e->hash = h;
            e->ins_count = count;
            e->stream_mask = mask16;
            e->ins_copy = copy;
            e->shader = vs;
            e->shader_id = vs ? s_next_vsh_id++ : 0;
            s_vsh_count++;
            if (rslot) {
                rslot->rev = program_revision;
                rslot->count = count;
                rslot->mask16 = mask16;
                rslot->shader = vs;
                rslot->shader_id = e->shader_id;
            }
            if (out_shader_id) *out_shader_id = e->shader_id;
            return vs;
        }
        if (e->hash == h && e->ins_count == count && e->stream_mask == mask16 &&
            (words == 0 || memcmp(e->ins_copy, instructions, words * sizeof(uint32_t)) == 0)) {
            s_vsh_hits++;
            if (rslot) {
                rslot->rev = program_revision;
                rslot->count = count;
                rslot->mask16 = mask16;
                rslot->shader = e->shader;
                rslot->shader_id = e->shader_id;
            }
            if (out_shader_id) *out_shader_id = e->shader_id;
            return e->shader;
        }
    }
    return 0;
}

/* ============================================================================
 * 2. GLSL Pixel Combiner JIT Compiler & Cache
 * ============================================================================ */

enum { PS_CACHE_BUCKETS = 2048, PS_CACHE_MAX = 1024 };

typedef struct {
    uint32_t color_icw[8];
    uint32_t alpha_icw[8];
    uint32_t color_ocw[8];
    uint32_t alpha_ocw[8];
    uint32_t config[4];
    uint32_t alpha_func;
} PsJitKey;

typedef struct {
    int used;
    uint64_t hash;
    PsJitKey key;
    GLuint shader;
    uint32_t shader_id;
} PsCacheEntry;

static PsCacheEntry s_ps_cache[PS_CACHE_BUCKETS];
static unsigned s_ps_count = 0;
static uint64_t s_ps_hits = 0, s_ps_misses = 0, s_ps_fails = 0;
static int s_ps_jit_enabled = -1;
static uint32_t s_next_ps_id = 100;

static const char *PS_GL_PREAMBLE =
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
"    if (ax >= ay && ax >= az) {\n"
"        face = x > 0.0 ? 0.0 : 1.0; ma = ax; sc = x > 0.0 ? -z : z; tc = -y;\n"
"    } else if (ay >= az) {\n"
"        face = y > 0.0 ? 2.0 : 3.0; ma = ay; sc = x; tc = y > 0.0 ? z : -z;\n"
"    } else {\n"
"        face = z > 0.0 ? 4.0 : 5.0; ma = az; sc = z > 0.0 ? x : -x; tc = -y;\n"
"    }\n"
"    if (ma == 0.0) ma = 1.0;\n"
"    return vec3((sc / ma + 1.0) * 0.5, (tc / ma + 1.0) * 0.5, face);\n"
"}\n";

static void emit_ps_read_rgb(StrBuf *sb, uint32_t input_byte)
{
    uint32_t reg = input_byte & 15u;
    uint32_t map = (input_byte >> 5) & 7u;
    const char *ch = (input_byte & 16u) ? "aaa" : "rgb";

    if (reg == 0u) {
        switch (map) {
        case 1: case 3: sb_appendf(sb, "vec3(1.0,1.0,1.0)"); break;
        case 2:         sb_appendf(sb, "vec3(-1.0,-1.0,-1.0)"); break;
        case 4:         sb_appendf(sb, "vec3(-0.5,-0.5,-0.5)"); break;
        case 5:         sb_appendf(sb, "vec3(0.5,0.5,0.5)"); break;
        default:        sb_appendf(sb, "vec3(0.0,0.0,0.0)"); break;
        }
        return;
    }
    switch (map) {
    case 0: sb_appendf(sb, "max(r%u.%s, 0.0)", reg, ch); break;
    case 1: sb_appendf(sb, "(1.0 - clamp(r%u.%s, 0.0, 1.0))", reg, ch); break;
    case 2: sb_appendf(sb, "(2.0 * max(r%u.%s, 0.0) - 1.0)", reg, ch); break;
    case 3: sb_appendf(sb, "(1.0 - 2.0 * max(r%u.%s, 0.0))", reg, ch); break;
    case 4: sb_appendf(sb, "(max(r%u.%s, 0.0) - 0.5)", reg, ch); break;
    case 5: sb_appendf(sb, "(0.5 - max(r%u.%s, 0.0))", reg, ch); break;
    case 6: sb_appendf(sb, "r%u.%s", reg, ch); break;
    default: sb_appendf(sb, "(-r%u.%s)", reg, ch); break;
    }
}

static void emit_ps_read_alpha(StrBuf *sb, uint32_t input_byte)
{
    uint32_t reg = input_byte & 15u;
    uint32_t map = (input_byte >> 5) & 7u;
    const char *ch = (input_byte & 16u) ? "a" : "b";

    if (reg == 0u) {
        switch (map) {
        case 1: case 3: sb_appendf(sb, "1.0"); break;
        case 2:         sb_appendf(sb, "(-1.0)"); break;
        case 4:         sb_appendf(sb, "(-0.5)"); break;
        case 5:         sb_appendf(sb, "0.5"); break;
        default:        sb_appendf(sb, "0.0"); break;
        }
        return;
    }
    switch (map) {
    case 0: sb_appendf(sb, "max(r%u.%s, 0.0)", reg, ch); break;
    case 1: sb_appendf(sb, "(1.0 - clamp(r%u.%s, 0.0, 1.0))", reg, ch); break;
    case 2: sb_appendf(sb, "(2.0 * max(r%u.%s, 0.0) - 1.0)", reg, ch); break;
    case 3: sb_appendf(sb, "(1.0 - 2.0 * max(r%u.%s, 0.0))", reg, ch); break;
    case 4: sb_appendf(sb, "(max(r%u.%s, 0.0) - 0.5)", reg, ch); break;
    case 5: sb_appendf(sb, "(0.5 - max(r%u.%s, 0.0))", reg, ch); break;
    case 6: sb_appendf(sb, "r%u.%s", reg, ch); break;
    default: sb_appendf(sb, "(-r%u.%s)", reg, ch); break;
    }
}

static void emit_ps_map_output(StrBuf *sb, const char *expr, uint32_t flags)
{
    switch (flags & 0x38u) {
    case 0x08u: sb_appendf(sb, "clamp((%s) - 0.5, -1.0, 1.0)", expr); break;
    case 0x10u: sb_appendf(sb, "clamp((%s) * 2.0, -1.0, 1.0)", expr); break;
    case 0x18u: sb_appendf(sb, "clamp(((%s) - 0.5) * 2.0, -1.0, 1.0)", expr); break;
    case 0x20u: sb_appendf(sb, "clamp((%s) * 4.0, -1.0, 1.0)", expr); break;
    case 0x30u: sb_appendf(sb, "clamp((%s) * 0.5, -1.0, 1.0)", expr); break;
    default:    sb_appendf(sb, "clamp(%s, -1.0, 1.0)", expr); break;
    }
}

static GLuint compile_ps_gl(const PsJitKey *k)
{
    StrBuf sb;
    sb_init(&sb, 8192);
    sb_appendf(&sb, "%s", PS_GL_PREAMBLE);
    sb_appendf(&sb,
        "void main() {\n"
        "    vec4 r1 = vec4(0.0), r2 = vec4(0.0);\n"
        "    vec4 r3 = vec4(fog_color.rgb, v_fog);\n"
        "    vec4 r4 = v_diffuse;\n"
        "    vec4 r5 = v_specular;\n"
        "    vec4 r6 = vec4(0.0), r7 = vec4(0.0);\n");

    for (uint32_t s = 0; s < 4; s++) {
        uint32_t mode = (k->config[1] >> (5u * s)) & 31u;
        uint32_t ridx = 8u + s;
        if (mode == 0u) {
            sb_appendf(&sb, "    vec4 r%u = vec4(0.0, 0.0, 0.0, 1.0);\n", ridx);
        } else if (mode == 3u) {
            sb_appendf(&sb,
                "    vec4 r%u = (texture_scale[%u].z == 0.0) ? vec4(1.0) :\n"
                "        textureLod(cube%u, cube_uv_face(v_tc%u.xyz), 0.0);\n",
                ridx, s, s, s);
        } else if (mode == 4u) {
            sb_appendf(&sb, "    vec4 r%u = clamp(v_tc%u, 0.0, 1.0);\n", ridx, s);
        } else if (mode == 5u) {
            sb_appendf(&sb,
                "    uint _cpm%u = (clip_plane_mode >> %uu) & 15u;\n"
                "    if ((((_cpm%u & 1u) != 0u) ? (v_tc%u.x >= 0.0) : (v_tc%u.x < 0.0)) ||\n"
                "        (((_cpm%u & 2u) != 0u) ? (v_tc%u.y >= 0.0) : (v_tc%u.y < 0.0)) ||\n"
                "        (((_cpm%u & 4u) != 0u) ? (v_tc%u.z >= 0.0) : (v_tc%u.z < 0.0)) ||\n"
                "        (((_cpm%u & 8u) != 0u) ? (v_tc%u.w >= 0.0) : (v_tc%u.w < 0.0)))\n"
                "        discard;\n"
                "    vec4 r%u = vec4(0.0);\n",
                s, s * 4u,
                s, s, s,
                s, s, s,
                s, s, s,
                s, s, s,
                ridx);
        } else if (mode >= 6u) {
            sb_appendf(&sb, "    vec4 r%u = vec4(0.0);\n", ridx);
        } else {
            sb_appendf(&sb,
                "    vec4 r%u;\n"
                "    if (texture_scale[%u].z == 0.0) {\n"
                "        r%u = vec4(1.0);\n"
                "    } else {\n"
                "        vec2 _uv%u = v_tc%u.xy * texture_scale[%u].xy / (v_tc%u.w != 0.0 ? v_tc%u.w : 1.0);\n"
                "        r%u = textureGrad(tex%u, _uv%u, dFdx(_uv%u), dFdy(_uv%u));\n"
                "    }\n",
                ridx, s, ridx, s, s, s, s, s, ridx, s, s, s, s);
        }
    }

    sb_appendf(&sb,
        "    vec4 r12 = vec4(0.0, 0.0, 0.0, %s);\n"
        "    vec4 r13 = vec4(0.0), r14 = vec4(0.0), r15 = vec4(0.0);\n",
        (k->config[1] & 31u) ? "r8.a" : "1.0");

    uint32_t num_stages = k->config[0] & 255u;
    if (num_stages > 8u) num_stages = 8u;
    uint32_t mux_mode = (k->config[0] >> 8) & 1u;

    for (uint32_t st = 0; st < num_stages; st++) {
        uint32_t ocw = k->color_ocw[st];
        uint32_t aocw = k->alpha_ocw[st];
        if (!((ocw | aocw) & 0xfffu))
            continue;
        uint32_t icw = k->color_icw[st];
        uint32_t aicw = k->alpha_icw[st];
        uint32_t rgb_flags = ocw >> 12;
        uint32_t alpha_flags = aocw >> 12;
        uint32_t rdx = (ocw >> 4) & 15u;
        uint32_t rdy = ocw & 15u;
        uint32_t rdz = (ocw >> 8) & 15u;
        uint32_t adx = (aocw >> 4) & 15u;
        uint32_t ady = aocw & 15u;
        uint32_t adz = (aocw >> 8) & 15u;
        int need_mux = ((ocw & 0xfffu) && (rgb_flags & 4u)) || ((aocw & 0xfffu) && (alpha_flags & 4u));

        sb_appendf(&sb, "    {\n        r1 = c0[%u]; r2 = c1[%u];\n", st, st);
        if (need_mux) {
            if (mux_mode)
                sb_appendf(&sb, "        bool _mux = (r12.a >= 0.5);\n");
            else
                sb_appendf(&sb, "        bool _mux = ((int(r12.a * 255.0) & 1) != 0);\n");
        }
        if (aocw & 0xfffu) {
            sb_appendf(&sb, "        float _aab = ");
            emit_ps_read_alpha(&sb, aicw >> 24);
            sb_appendf(&sb, " * ");
            emit_ps_read_alpha(&sb, aicw >> 16);
            sb_appendf(&sb, ";\n        float _acd = ");
            emit_ps_read_alpha(&sb, aicw >> 8);
            sb_appendf(&sb, " * ");
            emit_ps_read_alpha(&sb, aicw);
            sb_appendf(&sb, ";\n        float _asum = %s;\n        vec3 _aout = ",
                       (alpha_flags & 4u) ? "(_mux ? _acd : _aab)" : "(_aab + _acd)");
            emit_ps_map_output(&sb, "vec3(_aab, _acd, _asum)", alpha_flags);
            sb_appendf(&sb, ";\n");
        }
        if (ocw & 0xfffu) {
            sb_appendf(&sb, "        vec3 _a = ");
            emit_ps_read_rgb(&sb, icw >> 24);
            sb_appendf(&sb, ";\n        vec3 _b = ");
            emit_ps_read_rgb(&sb, icw >> 16);
            sb_appendf(&sb, ";\n        vec3 _c = ");
            emit_ps_read_rgb(&sb, icw >> 8);
            sb_appendf(&sb, ";\n        vec3 _d = ");
            emit_ps_read_rgb(&sb, icw);
            sb_appendf(&sb, ";\n        precise vec3 _ab = _a * _b;\n        precise vec3 _cd = _c * _d;\n");
            if (rgb_flags & 2u)
                sb_appendf(&sb, "        _ab = vec3(_ab.r + _ab.g + _ab.b);\n");
            if (rgb_flags & 1u)
                sb_appendf(&sb, "        _cd = vec3(_cd.r + _cd.g + _cd.b);\n");
            if (rdz)
                sb_appendf(&sb, "        vec3 _sum = %s;\n",
                           (rgb_flags & 4u) ? "(_mux ? _cd : _ab)" : "(_ab + _cd)");
            if (rdx) {
                sb_appendf(&sb, "        vec3 _mab = ");
                emit_ps_map_output(&sb, "_ab", rgb_flags);
                sb_appendf(&sb, ";\n        r%u.rgb = _mab;\n", rdx);
                if (rgb_flags & 0x80u)
                    sb_appendf(&sb, "        r%u.a = _mab.b;\n", rdx);
            }
            if (rdy) {
                sb_appendf(&sb, "        vec3 _mcd = ");
                emit_ps_map_output(&sb, "_cd", rgb_flags);
                sb_appendf(&sb, ";\n        r%u.rgb = _mcd;\n", rdy);
                if (rgb_flags & 0x40u)
                    sb_appendf(&sb, "        r%u.a = _mcd.b;\n", rdy);
            }
            if (rdz) {
                sb_appendf(&sb, "        r%u.rgb = ", rdz);
                emit_ps_map_output(&sb, "_sum", rgb_flags);
                sb_appendf(&sb, ";\n");
            }
        }
        if (aocw & 0xfffu) {
            if (adx) sb_appendf(&sb, "        r%u.a = _aout.x;\n", adx);
            if (ady) sb_appendf(&sb, "        r%u.a = _aout.y;\n", ady);
            if (adz) sb_appendf(&sb, "        r%u.a = _aout.z;\n", adz);
        }
        sb_appendf(&sb, "    }\n");
    }

    if (k->config[2] || k->config[3]) {
        uint32_t f0 = k->config[2];
        uint32_t f1 = k->config[3];
        sb_appendf(&sb,
            "    r1 = final_c0; r2 = final_c1;\n"
            "    vec3 _va = %s;\n"
            "    vec3 _ra = %s;\n"
            "    vec3 _fsum = _va + _ra;\n"
            "    r14 = vec4(%s, 0.0);\n"
            "    r15 = vec4(",
            (f1 & 0x40u) ? "(1.0 - r5.rgb)" : "r5.rgb",
            (f1 & 0x20u) ? "(1.0 - r12.rgb)" : "r12.rgb",
            (f1 & 0x80u) ? "clamp(_fsum, 0.0, 1.0)" : "_fsum");
        emit_ps_read_rgb(&sb, f1 >> 24);
        sb_appendf(&sb, " * ");
        emit_ps_read_rgb(&sb, f1 >> 16);
        sb_appendf(&sb, ", 0.0);\n    vec3 _fa = ");
        emit_ps_read_rgb(&sb, f0 >> 24);
        sb_appendf(&sb, ";\n    vec3 _fb = ");
        emit_ps_read_rgb(&sb, f0 >> 16);
        sb_appendf(&sb, ";\n    vec3 _fc = ");
        emit_ps_read_rgb(&sb, f0 >> 8);
        sb_appendf(&sb, ";\n    vec3 _fd = ");
        emit_ps_read_rgb(&sb, f0);
        sb_appendf(&sb, ";\n    precise vec4 _res = vec4((_fd + _fc * (1.0 - _fa)) + _fb * _fa, ");
        emit_ps_read_alpha(&sb, f1 >> 8);
        sb_appendf(&sb, ");\n");
    } else {
        sb_appendf(&sb, "    precise vec4 _res = r12;\n");
    }

    sb_appendf(&sb, "    vec4 _bytes = floor(clamp(_res, 0.0, 1.0) * 255.0 + 0.5);\n");
    switch (k->alpha_func) {
    case 0x200u: sb_appendf(&sb, "    discard;\n"); break;
    case 0x201u: sb_appendf(&sb, "    if (!(uint(_bytes.a) < alpha_state.x)) discard;\n"); break;
    case 0x202u: sb_appendf(&sb, "    if (!(uint(_bytes.a) == alpha_state.x)) discard;\n"); break;
    case 0x203u: sb_appendf(&sb, "    if (!(uint(_bytes.a) <= alpha_state.x)) discard;\n"); break;
    case 0x204u: sb_appendf(&sb, "    if (!(uint(_bytes.a) > alpha_state.x)) discard;\n"); break;
    case 0x205u: sb_appendf(&sb, "    if (!(uint(_bytes.a) != alpha_state.x)) discard;\n"); break;
    case 0x206u: sb_appendf(&sb, "    if (!(uint(_bytes.a) >= alpha_state.x)) discard;\n"); break;
    default: break;
    }
    sb_appendf(&sb, "    frag_color = _bytes / 255.0;\n}\n");

    GLuint ps = 0;
    if (!sb.oom)
        ps = gpu_gl_compile_shader(GL_FRAGMENT_SHADER, sb.data, "ps_jit.glsl");
    sb_free(&sb);
    return ps;
}

GLuint gpu_gl_jit_get_ps(const GlCombinerConstants *combiner,
                         uint32_t alpha_test_enable,
                         uint32_t alpha_func,
                         uint32_t *out_shader_id)
{
    if (out_shader_id) *out_shader_id = 0;
    if (!combiner || !env_enabled_default_on("RECOMP_PS_JIT", &s_ps_jit_enabled))
        return 0;

    PsJitKey key;
    memset(&key, 0, sizeof key);
    uint32_t num_stages = combiner->config[0] & 255u;
    if (num_stages > 8u) num_stages = 8u;
    for (uint32_t st = 0; st < num_stages; st++) {
        uint32_t ocw = (st < 4u) ? combiner->color_ocw[st] : combiner->color_ocw_hi[st - 4u];
        uint32_t aocw = (st < 4u) ? combiner->alpha_ocw[st] : combiner->alpha_ocw_hi[st - 4u];
        uint32_t icw = (st < 4u) ? combiner->color_icw[st] : combiner->color_icw_hi[st - 4u];
        uint32_t aicw = (st < 4u) ? combiner->alpha_icw[st] : combiner->alpha_icw_hi[st - 4u];
        if (ocw & 0xfffu) {
            key.color_icw[st] = icw;
            key.color_ocw[st] = ocw;
        }
        if (aocw & 0xfffu) {
            key.alpha_icw[st] = aicw;
            key.alpha_ocw[st] = aocw;
        }
    }
    key.config[0] = num_stages | (combiner->config[0] & 0x100u);
    key.config[1] = combiner->config[1] & 0xFFFFFu;
    key.config[2] = combiner->config[2];
    key.config[3] = combiner->config[3];
    if (alpha_test_enable && alpha_func >= 0x200u && alpha_func <= 0x206u)
        key.alpha_func = alpha_func;

    uint64_t h = hash_u32_slice(14695981039346656037ULL, (const uint32_t *)&key, sizeof(key) / 4);
    unsigned slot = (unsigned)(h & (PS_CACHE_BUCKETS - 1));
    for (unsigned probe = 0; probe < PS_CACHE_BUCKETS; probe++) {
        PsCacheEntry *e = &s_ps_cache[(slot + probe) & (PS_CACHE_BUCKETS - 1)];
        if (!e->used) {
            if (s_ps_count >= PS_CACHE_MAX)
                return 0;
            s_ps_misses++;
            GLuint ps = compile_ps_gl(&key);
            if (!ps)
                s_ps_fails++;
            e->used = 1;
            e->hash = h;
            e->key = key;
            e->shader = ps;
            e->shader_id = ps ? s_next_ps_id++ : 0;
            s_ps_count++;
            if (out_shader_id) *out_shader_id = e->shader_id;
            return ps;
        }
        if (e->hash == h && memcmp(&e->key, &key, sizeof key) == 0) {
            s_ps_hits++;
            if (out_shader_id) *out_shader_id = e->shader_id;
            return e->shader;
        }
    }
    return 0;
}

/* ============================================================================
 * 3. Linked (VS, PS) Program Pair Cache
 * ============================================================================ */

enum { PAIR_CACHE_BUCKETS = 4096 };

typedef struct {
    int used;
    uint32_t vs_id;
    uint32_t ps_id;
    GLuint program;
} PairCacheEntry;

static PairCacheEntry s_pair_cache[PAIR_CACHE_BUCKETS];
static unsigned s_pair_count = 0;

GLuint gpu_gl_jit_link_pair(GLuint vs_shader, uint32_t vs_id,
                            GLuint ps_shader, uint32_t ps_id)
{
    if (!vs_shader || !ps_shader)
        return 0;
    uint64_t h = ((uint64_t)vs_id * 2654435761ULL) ^ ((uint64_t)ps_id * 2246822519ULL);
    unsigned slot = (unsigned)(h & (PAIR_CACHE_BUCKETS - 1));
    for (unsigned probe = 0; probe < PAIR_CACHE_BUCKETS; probe++) {
        PairCacheEntry *e = &s_pair_cache[(slot + probe) & (PAIR_CACHE_BUCKETS - 1)];
        if (!e->used) {
            GLuint prog = gpu_gl_link_shaders(vs_shader, ps_shader, "jit_pair");
            e->used = 1;
            e->vs_id = vs_id;
            e->ps_id = ps_id;
            e->program = prog;
            s_pair_count++;
            return prog;
        }
        if (e->vs_id == vs_id && e->ps_id == ps_id)
            return e->program;
    }
    return 0;
}

void gpu_gl_jit_report_stats(void)
{
    static uint64_t last_v_miss = 0, last_p_miss = 0;
    if (s_vsh_misses != last_v_miss || s_ps_misses != last_p_miss) {
        fprintf(stderr, "[GL-JIT] vsh=%u (hits=%llu misses=%llu fails=%llu) "
                        "ps=%u (hits=%llu misses=%llu fails=%llu) pairs=%u\n",
                s_vsh_count, (unsigned long long)s_vsh_hits, (unsigned long long)s_vsh_misses, (unsigned long long)s_vsh_fails,
                s_ps_count, (unsigned long long)s_ps_hits, (unsigned long long)s_ps_misses, (unsigned long long)s_ps_fails,
                s_pair_count);
        last_v_miss = s_vsh_misses;
        last_p_miss = s_ps_misses;
    }
}

void gpu_gl_jit_shutdown(void)
{
    for (unsigned i = 0; i < PAIR_CACHE_BUCKETS; i++) {
        if (s_pair_cache[i].used && s_pair_cache[i].program)
            glDeleteProgram(s_pair_cache[i].program);
        memset(&s_pair_cache[i], 0, sizeof s_pair_cache[i]);
    }
    s_pair_count = 0;
    for (unsigned i = 0; i < VSH_CACHE_BUCKETS; i++) {
        if (s_vsh_cache[i].used) {
            if (s_vsh_cache[i].shader)
                glDeleteShader(s_vsh_cache[i].shader);
            free(s_vsh_cache[i].ins_copy);
            memset(&s_vsh_cache[i], 0, sizeof s_vsh_cache[i]);
        }
    }
    s_vsh_count = 0;
    memset(s_vsh_rev_cache, 0, sizeof s_vsh_rev_cache);
    for (unsigned i = 0; i < PS_CACHE_BUCKETS; i++) {
        if (s_ps_cache[i].used) {
            if (s_ps_cache[i].shader)
                glDeleteShader(s_ps_cache[i].shader);
            memset(&s_ps_cache[i], 0, sizeof s_ps_cache[i]);
        }
    }
    s_ps_count = 0;
}

#endif /* !_WIN32 */
