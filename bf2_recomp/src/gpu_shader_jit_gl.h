#ifndef BF2_GPU_SHADER_JIT_GL_H
#define BF2_GPU_SHADER_JIT_GL_H

#include <stdint.h>
#include <epoxy/gl.h>
#include "nv2a_combiner.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t color_icw[4];
    uint32_t color_icw_hi[4];
    uint32_t alpha_icw[4];
    uint32_t alpha_icw_hi[4];
    uint32_t color_ocw[4];
    uint32_t color_ocw_hi[4];
    uint32_t alpha_ocw[4];
    uint32_t alpha_ocw_hi[4];
    float    c0[8][4];
    float    c1[8][4];
    float    final_c0[4];
    float    final_c1[4];
    uint32_t config[4];
} GlCombinerConstants;

/* Compile/lookup a GLSL vertex shader object for an NV2A vertex program.
 * Returns 0 if JIT is disabled or compilation fails (caller uses fallback VS). */
GLuint gpu_gl_jit_get_vsh(const uint32_t *instructions,
                          uint32_t instruction_count,
                          uint32_t stream_mask,
                          uint32_t program_revision,
                          uint32_t *out_shader_id);

/* Compile/lookup a GLSL fragment shader object for an NV2A combiner + alpha test.
 * Returns 0 if JIT is disabled or compilation fails (caller uses fallback PS). */
GLuint gpu_gl_jit_get_ps(const GlCombinerConstants *combiner,
                         uint32_t alpha_test_enable,
                         uint32_t alpha_func,
                         uint32_t *out_shader_id);

/* Link (or return cached) an OpenGL shader program pairing (vs_id, ps_id),
 * using persistent disk binary cache when RECOMP_SHADER_CACHE != 0. */
GLuint gpu_gl_jit_link_pair(GLuint vs_shader, uint32_t vs_id,
                            GLuint ps_shader, uint32_t ps_id);

/* Build/compile generic OpenGL shader object helper with diagnostic logging. */
GLuint gpu_gl_compile_shader(GLenum type, const char *src, const char *label);
GLuint gpu_gl_link_shaders(GLuint vs, GLuint ps, const char *label);

void gpu_gl_jit_report_stats(void);
void gpu_gl_jit_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* BF2_GPU_SHADER_JIT_GL_H */
