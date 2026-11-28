#define CINTERFACE
#define COBJMACROS
#include "overlay_menu.h"
#include "overlay_draw.h"
#include "overlay_config.h"
#include "xnet_hle.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#ifdef _WIN32
#include <d3dcompiler.h>
#else
#include "gpu_shader_jit_gl.h"
extern void xbox_FramebufferWindowLockOverlay(void);
extern void xbox_FramebufferWindowUnlockOverlay(void);
#endif

extern void xbox_InputKeysClear(void);
extern void gpu_world_get_telemetry(double *out_fps, double *out_frame_ms,
                                    uint32_t *out_res_scale, uint32_t *out_draws_in_frame,
                                    uint64_t *out_total_draws);

typedef enum {
    TAB_DISPLAY = 0,
    TAB_CONTROLS = 1,
    TAB_TELEMETRY = 2,
    TAB_NETWORK = 3,
    TAB_COUNT
} OverlayTab;

static int s_dragging_tab = -1;

static struct {
#ifdef _WIN32
    ID3D11Device           *device;
    ID3D11DeviceContext    *context;
    ID3D11VertexShader     *vs;
    ID3D11PixelShader      *ps;
    ID3D11InputLayout      *layout;
    ID3D11Buffer           *vb;
    ID3D11Buffer           *cb_screen;
    ID3D11Texture2D        *atlas_tex;
    ID3D11ShaderResourceView *atlas_srv;
    ID3D11SamplerState     *sampler;
    ID3D11BlendState       *blend_state;
#else
    GLuint                  gl_program;
    GLuint                  gl_vao;
    GLuint                  gl_vbo;
    GLuint                  gl_atlas;
    GLint                   gl_screen_dim;
#endif

    bool                    is_open;
    OverlayTab              active_tab;
    int                     selected_row;
    OverlayConfig           config;

    int                     mouse_x;
    int                     mouse_y;
    bool                    mouse_down;
    int                     dragging_slider; /* -1 for none */

    char                    status_msg[64];
    uint32_t                status_timer;

    uint32_t                screen_w;
    uint32_t                screen_h;

    OverlayBatch            batch;
} s_overlay = {0};

#ifdef _WIN32
/* HLSL for 2D UI presentation */
static const char s_overlay_hlsl[] =
    "cbuffer ScreenParams : register(b0) {\n"
    "    float2 g_screen_dim;\n"
    "    float2 g_pad;\n"
    "};\n"
    "struct VSInput {\n"
    "    float2 pos : POSITION;\n"
    "    float2 uv  : TEXCOORD0;\n"
    "    float4 col : COLOR0;\n"
    "};\n"
    "struct PSInput {\n"
    "    float4 pos : SV_Position;\n"
    "    float2 uv  : TEXCOORD0;\n"
    "    float4 col : COLOR0;\n"
    "};\n"
    "PSInput vs_main(VSInput input) {\n"
    "    PSInput output;\n"
    "    output.pos = float4(input.pos.x / (g_screen_dim.x * 0.5) - 1.0,\n"
    "                        1.0 - input.pos.y / (g_screen_dim.y * 0.5),\n"
    "                        0.0, 1.0);\n"
    "    output.uv  = input.uv;\n"
    "    output.col = input.col;\n"
    "    return output;\n"
    "}\n"
    "Texture2D g_atlas : register(t0);\n"
    "SamplerState g_sampler : register(s0);\n"
    "float4 ps_main(PSInput input) : SV_Target {\n"
    "    float a = g_atlas.Sample(g_sampler, input.uv).r;\n"
    "    return input.col * float4(1.0, 1.0, 1.0, a);\n"
    "}\n";
#endif

bool overlay_is_open(void)
{
#ifdef _WIN32
    return s_overlay.is_open;
#else
    return __atomic_load_n(&s_overlay.is_open, __ATOMIC_RELAXED);
#endif
}

bool overlay_hud_visible(void)
{
    return !overlay_is_open() && s_overlay.config.show_fps != 0;
}

static void sync_config_from_env(OverlayConfig *cfg)
{
    const char *e;
    if (!cfg) return;
    if ((e = getenv("RECOMP_SHOW_FPS")) != NULL && *e) cfg->show_fps = (e[0] != '0');
    if ((e = getenv("RECOMP_AUDIO_VOLUME")) != NULL && *e) cfg->audio_volume = atoi(e);
    if ((e = getenv("RECOMP_AUDIO_MUTE")) != NULL && *e) cfg->audio_mute = (atoi(e) != 0);
    if ((e = getenv("RECOMP_PLAYER_NAME")) != NULL && *e) {
        strncpy(cfg->player_name, e, sizeof(cfg->player_name) - 1);
        cfg->player_name[sizeof(cfg->player_name) - 1] = '\0';
    }
    if ((e = getenv("RECOMP_SESSION_NAME")) != NULL && *e) {
        strncpy(cfg->session_name, e, sizeof(cfg->session_name) - 1);
        cfg->session_name[sizeof(cfg->session_name) - 1] = '\0';
    }
    if ((e = getenv("RECOMP_NET_PORT_BASE")) != NULL && *e) cfg->net_port_base = atoi(e);
    overlay_config_clamp(cfg);
}

void overlay_set_open(bool open)
{
    if (overlay_is_open() != open) {
#ifdef _WIN32
        s_overlay.is_open = open;
#else
        __atomic_store_n(&s_overlay.is_open, open, __ATOMIC_RELAXED);
#endif
        if (open) {
            xbox_InputKeysClear();
            overlay_config_load(&s_overlay.config, "bf2_recomp.ini");
            sync_config_from_env(&s_overlay.config);
            s_overlay.dragging_slider = -1;
            s_dragging_tab = -1;
            s_overlay.status_msg[0] = '\0';
        } else {
            overlay_config_save(&s_overlay.config, "bf2_recomp.ini");
            overlay_config_apply_to_runtime(&s_overlay.config);
        }
    }
}

void overlay_toggle(void)
{
    overlay_set_open(!overlay_is_open());
}

OverlayConfig *overlay_get_config(void)
{
    return &s_overlay.config;
}

static void load_overlay_config(void)
{
    overlay_config_defaults(&s_overlay.config);
    overlay_config_load(&s_overlay.config, "bf2_recomp.ini");
    sync_config_from_env(&s_overlay.config);
}

#ifdef _WIN32
bool overlay_init(ID3D11Device *device, ID3D11DeviceContext *context)
{
    if (!device || !context) return false;
    overlay_shutdown();

    s_overlay.device = device;
    s_overlay.context = context;
    load_overlay_config();

    /* 1. Compile Shaders */
    ID3DBlob *vs_blob = NULL, *ps_blob = NULL;
    HRESULT hr = D3DCompile(s_overlay_hlsl, sizeof(s_overlay_hlsl) - 1,
                            "overlay_shaders", NULL, NULL,
                            "vs_main", "vs_5_0", 0, 0, &vs_blob, NULL);
    if (FAILED(hr) || !vs_blob) return false;

    hr = D3DCompile(s_overlay_hlsl, sizeof(s_overlay_hlsl) - 1,
                    "overlay_shaders", NULL, NULL,
                    "ps_main", "ps_5_0", 0, 0, &ps_blob, NULL);
    if (FAILED(hr) || !ps_blob) {
        ID3D10Blob_Release(vs_blob);
        return false;
    }

    hr = ID3D11Device_CreateVertexShader(device, ID3D10Blob_GetBufferPointer(vs_blob),
                                         ID3D10Blob_GetBufferSize(vs_blob), NULL, &s_overlay.vs);
    hr = ID3D11Device_CreatePixelShader(device, ID3D10Blob_GetBufferPointer(ps_blob),
                                        ID3D10Blob_GetBufferSize(ps_blob), NULL, &s_overlay.ps);

    /* 2. Input Layout */
    D3D11_INPUT_ELEMENT_DESC layout_desc[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 8,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM,     0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    ID3D11Device_CreateInputLayout(device, layout_desc, 3,
                                  ID3D10Blob_GetBufferPointer(vs_blob),
                                  ID3D10Blob_GetBufferSize(vs_blob),
                                  &s_overlay.layout);
    ID3D10Blob_Release(vs_blob);
    ID3D10Blob_Release(ps_blob);

    /* 3. Screen Constant Buffer */
    D3D11_BUFFER_DESC cbd = {0};
    cbd.ByteWidth = 16;
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Device_CreateBuffer(device, &cbd, NULL, &s_overlay.cb_screen);

    /* 4. Dynamic Vertex Buffer (1024 quads = 6144 vertices) */
    D3D11_BUFFER_DESC vbd = {0};
    vbd.ByteWidth = 1024 * 6 * sizeof(OverlayVertex);
    vbd.Usage = D3D11_USAGE_DYNAMIC;
    vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Device_CreateBuffer(device, &vbd, NULL, &s_overlay.vb);

    /* 5. Font Atlas Texture & SRV (128x128 R8_UNORM) */
    uint8_t atlas_raw[128 * 128];
    overlay_font_build_atlas(atlas_raw, 128, 128);

    D3D11_TEXTURE2D_DESC td = {0};
    td.Width = 128;
    td.Height = 128;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA srd = {0};
    srd.pSysMem = atlas_raw;
    srd.SysMemPitch = 128;
    ID3D11Device_CreateTexture2D(device, &td, &srd, &s_overlay.atlas_tex);
    if (s_overlay.atlas_tex) {
        ID3D11Device_CreateShaderResourceView(device, (ID3D11Resource *)s_overlay.atlas_tex,
                                             NULL, &s_overlay.atlas_srv);
    }

    /* 6. Sampler (Point / Clamp) */
    D3D11_SAMPLER_DESC smpd = {0};
    smpd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    smpd.AddressU = smpd.AddressV = smpd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smpd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11Device_CreateSamplerState(device, &smpd, &s_overlay.sampler);

    /* 7. Alpha Blend State */
    D3D11_BLEND_DESC bld = {0};
    bld.RenderTarget[0].BlendEnable = TRUE;
    bld.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bld.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bld.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bld.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bld.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    bld.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ID3D11Device_CreateBlendState(device, &bld, &s_overlay.blend_state);

    overlay_batch_init(&s_overlay.batch, 512);
    return true;
}

void overlay_shutdown(void)
{
    overlay_batch_free(&s_overlay.batch);
    if (s_overlay.blend_state) { ID3D11BlendState_Release(s_overlay.blend_state); s_overlay.blend_state = NULL; }
    if (s_overlay.sampler)     { ID3D11SamplerState_Release(s_overlay.sampler); s_overlay.sampler = NULL; }
    if (s_overlay.atlas_srv)   { ID3D11ShaderResourceView_Release(s_overlay.atlas_srv); s_overlay.atlas_srv = NULL; }
    if (s_overlay.atlas_tex)   { ID3D11Texture2D_Release(s_overlay.atlas_tex); s_overlay.atlas_tex = NULL; }
    if (s_overlay.cb_screen)   { ID3D11Buffer_Release(s_overlay.cb_screen); s_overlay.cb_screen = NULL; }
    if (s_overlay.vb)          { ID3D11Buffer_Release(s_overlay.vb); s_overlay.vb = NULL; }
    if (s_overlay.layout)      { ID3D11InputLayout_Release(s_overlay.layout); s_overlay.layout = NULL; }
    if (s_overlay.ps)          { ID3D11PixelShader_Release(s_overlay.ps); s_overlay.ps = NULL; }
    if (s_overlay.vs)          { ID3D11VertexShader_Release(s_overlay.vs); s_overlay.vs = NULL; }
}
#endif

void overlay_next_tab(void)
{
    s_overlay.active_tab = (OverlayTab)((s_overlay.active_tab + 1) % TAB_COUNT);
    s_overlay.selected_row = 0;
}

void overlay_prev_tab(void)
{
    s_overlay.active_tab = (OverlayTab)((s_overlay.active_tab + TAB_COUNT - 1) % TAB_COUNT);
    s_overlay.selected_row = 0;
}

static int tab_max_rows(OverlayTab tab)
{
    switch (tab) {
        case TAB_DISPLAY:   return 6;
        case TAB_CONTROLS:  return 7;
        case TAB_TELEMETRY: return 2;
        case TAB_NETWORK:   return 1;
        default:            return 1;
    }
}

void overlay_navigate(int delta_row)
{
    int max_rows = tab_max_rows(s_overlay.active_tab);
    s_overlay.selected_row += delta_row;
    if (s_overlay.selected_row < 0) s_overlay.selected_row = max_rows - 1;
    if (s_overlay.selected_row >= max_rows) s_overlay.selected_row = 0;
}

void overlay_adjust_value(int delta)
{
    OverlayConfig *c = &s_overlay.config;
    if (s_overlay.active_tab == TAB_DISPLAY) {
        switch (s_overlay.selected_row) {
            case 0: c->res_scale = (c->res_scale + delta); break;
            case 1: {
                static const char *aspects[] = { "16:9", "4:3", "16:10", "21:9", "32:9" };
                int idx = 0;
                for (int i = 0; i < 5; i++) {
                    if (!strcmp(c->aspect, aspects[i])) { idx = i; break; }
                }
                idx = (idx + delta + 5) % 5;
                strncpy(c->aspect, aspects[idx], sizeof(c->aspect) - 1);
                break;
            }
            case 2: c->vsync = !c->vsync; break;
            case 3: {
                static const int limits[] = { 0, 60, 120, 144, 240 };
                int idx = 0;
                for (int i = 0; i < 5; i++) {
                    if (c->fps_limit == limits[i]) { idx = i; break; }
                }
                idx = (idx + delta + 5) % 5;
                c->fps_limit = limits[idx];
                break;
            }
            case 4: c->cas = !c->cas; break;
            case 5: c->show_fps = !c->show_fps; break;
        }
    } else if (s_overlay.active_tab == TAB_CONTROLS) {
        switch (s_overlay.selected_row) {
            case 0: c->mouse_sens += (float)delta * 0.1f; break;
            case 1: c->mouse_sens_x += (float)delta * 0.1f; break;
            case 2: c->mouse_sens_y += (float)delta * 0.1f; break;
            case 3: c->deadzone += (float)delta * 0.02f; break;
            case 4: c->mouse_smoothing = !c->mouse_smoothing; break;
            case 5: c->mouse_invert_y = !c->mouse_invert_y; break;
            case 6: c->mouse_full += delta * 4; break;
        }
    } else if (s_overlay.active_tab == TAB_TELEMETRY) {
        switch (s_overlay.selected_row) {
            case 0: c->audio_volume += delta * 5; break;
            case 1: c->audio_mute = !c->audio_mute; break;
        }
    } else if (s_overlay.active_tab == TAB_NETWORK) {
        if (s_overlay.selected_row == 0) {
            static const int offsets[] = { 0, 1000, 2000, 3000 };
            int idx = 0;
            for (int i = 0; i < 4; i++) {
                if (c->net_port_base == offsets[i]) { idx = i; break; }
            }
            idx = (idx + delta + 4) % 4;
            c->net_port_base = offsets[idx];
        }
    }
    overlay_config_clamp(c);
    overlay_config_apply_to_runtime(c);
}

void overlay_activate(void)
{
    overlay_adjust_value(1);
}

void overlay_set_mouse_pos(int mouse_x, int mouse_y)
{
    s_overlay.mouse_x = mouse_x;
    s_overlay.mouse_y = mouse_y;
}

static bool point_in_rect(int px, int py, float rx, float ry, float rw, float rh)
{
    return (px >= rx && px <= rx + rw && py >= ry && py <= ry + rh);
}

void overlay_on_mouse_click(int mouse_x, int mouse_y, bool down)
{
    s_overlay.mouse_x = mouse_x;
    s_overlay.mouse_y = mouse_y;
    s_overlay.mouse_down = down;

    if (!down) {
        s_overlay.dragging_slider = -1;
        s_dragging_tab = -1;
        return;
    }

    /* Modal bounds dynamically centered on viewport */
    float sw = s_overlay.screen_w ? (float)s_overlay.screen_w : 1280.0f;
    float sh = s_overlay.screen_h ? (float)s_overlay.screen_h : 720.0f;
    float mw = 680.0f;
    float mh = 440.0f;
    float mx = (sw - mw) * 0.5f;
    float my = (sh - mh) * 0.5f;

    /* Close button [X] at top-right */
    if (point_in_rect(mouse_x, mouse_y, mx + mw - 34.0f, my + 6.0f, 26.0f, 22.0f)) {
        overlay_set_open(false);
        return;
    }

    /* Tab buttons (4 tabs at x = mx + 20 + t * 150) */
    float tab_y = my + 38.0f;
    float tab_w = 140.0f;
    for (int t = 0; t < TAB_COUNT; t++) {
        if (point_in_rect(mouse_x, mouse_y, mx + 20.0f + (float)t * 150.0f, tab_y, tab_w, 26.0f)) {
            s_overlay.active_tab = (OverlayTab)t;
            s_overlay.selected_row = 0;
            return;
        }
    }

    /* Footer buttons */
    float btn_w = 200.0f;
    float btn_h = 30.0f;
    float save_btn_x = mx + 20.0f;
    float save_btn_y = my + mh - 44.0f;
    if (point_in_rect(mouse_x, mouse_y, save_btn_x, save_btn_y, btn_w, btn_h)) {
        if (overlay_config_save(&s_overlay.config, "bf2_recomp.ini")) {
            strncpy(s_overlay.status_msg, "[+] SETTINGS SAVED TO bf2_recomp.ini", sizeof(s_overlay.status_msg) - 1);
            s_overlay.status_timer = 120;
        }
        overlay_config_apply_to_runtime(&s_overlay.config);
        return;
    }

    /* Reset Defaults button */
    float reset_btn_x = mx + 230.0f;
    if (point_in_rect(mouse_x, mouse_y, reset_btn_x, save_btn_y, 150.0f, btn_h)) {
        overlay_config_defaults(&s_overlay.config);
        overlay_config_apply_to_runtime(&s_overlay.config);
        strncpy(s_overlay.status_msg, "[*] RESTORED FACTORY DEFAULTS (UNSAVED UNTIL APPLY)", sizeof(s_overlay.status_msg) - 1);
        s_overlay.status_timer = 150;
        return;
    }

    /* Close button */
    float close_btn_x = mx + mw - 140.0f;
    if (point_in_rect(mouse_x, mouse_y, close_btn_x, save_btn_y, 120.0f, btn_h)) {
        overlay_set_open(false);
        return;
    }

    /* Row clicking & slider drag detection */
    float content_y = my + 78.0f;
    float row_h = 36.0f;
    int max_rows = tab_max_rows(s_overlay.active_tab);

    for (int r = 0; r < max_rows; r++) {
        float ry = content_y + (float)r * row_h;
        if (point_in_rect(mouse_x, mouse_y, mx + 20.0f, ry, mw - 40.0f, row_h - 4.0f)) {
            s_overlay.selected_row = r;

            /* Check if clicking on slider or toggle area (right column: mx + 320 to mx + mw - 40) */
            float control_x = mx + 320.0f;
            float control_w = mw - 360.0f;
            if (point_in_rect(mouse_x, mouse_y, control_x, ry, control_w, row_h - 4.0f)) {
                if (s_overlay.active_tab == TAB_DISPLAY) {
                    if (r == 2 || r == 4 || r == 5) {
                        overlay_adjust_value(1);
                    } else {
                        overlay_adjust_value(mouse_x < control_x + control_w * 0.5f ? -1 : 1);
                    }
                } else if (s_overlay.active_tab == TAB_CONTROLS) {
                    if (r == 4 || r == 5) {
                        overlay_adjust_value(1);
                    } else {
                        float ratio = ((float)mouse_x - control_x) / (control_w - 70.0f);
                        if (ratio < 0.0f) ratio = 0.0f;
                        if (ratio > 1.0f) ratio = 1.0f;
                        OverlayConfig *c = &s_overlay.config;
                        if (r == 0) c->mouse_sens = 0.1f + ratio * (5.0f - 0.1f);
                        if (r == 1) c->mouse_sens_x = 0.1f + ratio * (5.0f - 0.1f);
                        if (r == 2) c->mouse_sens_y = 0.1f + ratio * (5.0f - 0.1f);
                        if (r == 3) c->deadzone = ratio * 0.5f;
                        if (r == 6) c->mouse_full = 8 + (int)(ratio * (128 - 8));
                        overlay_config_clamp(c);
                        overlay_config_apply_to_runtime(c);
                        s_overlay.dragging_slider = r;
                        s_dragging_tab = TAB_CONTROLS;
                    }
                } else if (s_overlay.active_tab == TAB_TELEMETRY) {
                    if (r == 0) {
                        float ratio = ((float)mouse_x - control_x) / (control_w - 70.0f);
                        if (ratio < 0.0f) ratio = 0.0f;
                        if (ratio > 1.0f) ratio = 1.0f;
                        s_overlay.config.audio_volume = (int)(ratio * 100.0f + 0.5f);
                        overlay_config_clamp(&s_overlay.config);
                        overlay_config_apply_to_runtime(&s_overlay.config);
                        s_overlay.dragging_slider = r;
                        s_dragging_tab = TAB_TELEMETRY;
                    } else {
                        overlay_adjust_value(1);
                    }
                } else if (s_overlay.active_tab == TAB_NETWORK) {
                    overlay_adjust_value(mouse_x < control_x + control_w * 0.5f ? -1 : 1);
                }
            }
            break;
        }
    }
}

static const OverlayBatch *build_overlay_batch(uint32_t screen_w, uint32_t screen_h)
{
    const bool is_open = overlay_is_open();
    bool show_hud = overlay_hud_visible();
    if ((!is_open && !show_hud) || screen_w == 0 || screen_h == 0)
        return NULL;

    s_overlay.screen_w = screen_w;
    s_overlay.screen_h = screen_h;

    double live_fps = 0.0, live_ms = 0.0;
    uint32_t boot_res_scale = 2, draws_in_frame = 0;
    uint64_t total_draws = 0;
    gpu_world_get_telemetry(&live_fps, &live_ms, &boot_res_scale, &draws_in_frame, &total_draws);

    XNetHleStatus net_status = {0};
    if (!is_open || s_overlay.active_tab == TAB_NETWORK)
        xnet_hle_get_status(&net_status);

    OverlayBatch *b = &s_overlay.batch;
    overlay_batch_clear(b);

    if (!is_open) {
        char hud[128];
        if (net_status.active_sockets > 0) {
            snprintf(hud, sizeof(hud), "%.1f FPS | %.1fms | %ux | %s P:%u",
                     live_fps, live_ms, boot_res_scale,
                     net_status.connect_target[0] ? "JOIN" : "LAN",
                     net_status.peer_count);
        } else {
            snprintf(hud, sizeof(hud), "%.1f FPS | %.1fms | %ux HD%s",
                     live_fps, live_ms, boot_res_scale,
                     s_overlay.config.audio_mute ? " | MUTED" : "");
        }
        overlay_draw_rect(b, 12.0f, 12.0f, 316.0f, 22.0f, 0xB80B0E14);
        overlay_draw_rect(b, 12.0f, 12.0f, 3.0f, 22.0f, 0xFF38BDF8);
        overlay_draw_text(b, 20.0f, 17.0f, 1.0f, hud, 0xFFF8FAFC);
        return b;
    }

    /* Handle dragging slider update */
    float mw = 680.0f;
    float mh = 440.0f;
    float mx = ((float)screen_w - mw) * 0.5f;
    float my = ((float)screen_h - mh) * 0.5f;
    float control_x = mx + 320.0f;
    float control_w = mw - 360.0f;

    if (s_overlay.mouse_down && s_overlay.dragging_slider >= 0 && s_overlay.active_tab == (OverlayTab)s_dragging_tab) {
        float ratio = ((float)s_overlay.mouse_x - control_x) / (control_w - 70.0f);
        if (ratio < 0.0f) ratio = 0.0f;
        if (ratio > 1.0f) ratio = 1.0f;
        OverlayConfig *c = &s_overlay.config;
        int r = s_overlay.dragging_slider;
        if (s_overlay.active_tab == TAB_CONTROLS) {
            if (r == 0) c->mouse_sens = 0.1f + ratio * (5.0f - 0.1f);
            if (r == 1) c->mouse_sens_x = 0.1f + ratio * (5.0f - 0.1f);
            if (r == 2) c->mouse_sens_y = 0.1f + ratio * (5.0f - 0.1f);
            if (r == 3) c->deadzone = ratio * 0.5f;
            if (r == 6) c->mouse_full = 8 + (int)(ratio * (128 - 8));
        } else if (s_overlay.active_tab == TAB_TELEMETRY && r == 0) {
            c->audio_volume = (int)(ratio * 100.0f + 0.5f);
        }
        overlay_config_clamp(c);
        overlay_config_apply_to_runtime(c);
    }

    /* 1. Translucent backdrop covering entire screen */
    overlay_draw_rect(b, 0.0f, 0.0f, (float)screen_w, (float)screen_h, 0x9006090F);

    /* 2. Main Dialog Frame */
    overlay_draw_rect(b, mx, my, mw, mh, 0xF20B0E14);
    overlay_draw_rect_outline(b, mx, my, mw, mh, 1.5f, 0xFF38BDF8);

    /* Title Bar */
    overlay_draw_rect(b, mx + 2.0f, my + 2.0f, mw - 4.0f, 30.0f, 0xFF141C2B);
    overlay_draw_text(b, mx + 16.0f, my + 10.0f, 1.1f,
                      "[//] STAR WARS: BATTLEFRONT II - SYSTEM CONFIGURATION", 0xFF38BDF8);

    /* Close Button [X] */
    bool hover_close = point_in_rect(s_overlay.mouse_x, s_overlay.mouse_y, mx + mw - 32.0f, my + 6.0f, 24.0f, 20.0f);
    overlay_draw_rect(b, mx + mw - 32.0f, my + 6.0f, 24.0f, 20.0f, hover_close ? 0xFFEF4444 : 0xFF243048);
    overlay_draw_text(b, mx + mw - 24.0f, my + 10.0f, 1.0f, "X", 0xFFFFFFFF);

    /* 3. Navigation Tabs */
    float tab_y = my + 38.0f;
    const char *tabs[] = { "[ DISPLAY ]", "[ CONTROLS ]", "[ AUDIO / SYS ]", "[ NETWORK ]" };
    for (int t = 0; t < TAB_COUNT; t++) {
        float tx = mx + 20.0f + (float)t * 150.0f;
        bool is_active = (s_overlay.active_tab == (OverlayTab)t);
        bool is_hover = point_in_rect(s_overlay.mouse_x, s_overlay.mouse_y, tx, tab_y, 140.0f, 26.0f);
        uint32_t bg = is_active ? 0xFF38BDF8 : (is_hover ? 0xFF1E293B : 0xFF0F172A);
        uint32_t fg = is_active ? 0xFF0B0E14 : (is_hover ? 0xFFF8FAFC : 0xFF94A3B8);
        overlay_draw_rect(b, tx, tab_y, 140.0f, 26.0f, bg);
        overlay_draw_text(b, tx + 10.0f, tab_y + 7.0f, 1.0f, tabs[t], fg);
    }

    /* Content Area */
    float content_y = my + 78.0f;
    float row_h = 36.0f;
    OverlayConfig *c = &s_overlay.config;

    if (s_overlay.active_tab == TAB_DISPLAY) {
        struct { const char *label; char val[48]; } rows[6];
        rows[0].label = "Internal 3D Resolution:";
        snprintf(rows[0].val, sizeof(rows[0].val), "< %dx (%s)%s >", c->res_scale,
                 c->res_scale == 1 ? "640x480" : c->res_scale == 2 ? "1280x960 HD" :
                 c->res_scale == 3 ? "1920x1440 QHD" : "2560x1920 4K",
                 (c->res_scale != (int)boot_res_scale) ? " [RESTART]" : "");

        rows[1].label = "Aspect Ratio Viewport:";
        snprintf(rows[1].val, sizeof(rows[1].val), "< %s >", c->aspect);

        rows[2].label = "Vertical Sync (VSync):";
        snprintf(rows[2].val, sizeof(rows[2].val), "[ %s ]", c->vsync ? "ON" : "OFF");

        rows[3].label = "Target FPS Limiter:";
        snprintf(rows[3].val, sizeof(rows[3].val), "< %s >", c->fps_limit == 0 ? "UNCAPPED" :
                 c->fps_limit == 60 ? "60 FPS" : c->fps_limit == 120 ? "120 FPS" :
                 c->fps_limit == 144 ? "144 FPS" : "240 FPS");

        rows[4].label = "FidelityFX Sharpness (CAS):";
        snprintf(rows[4].val, sizeof(rows[4].val), "[ %s ]", c->cas ? "ON" : "OFF");

        rows[5].label = "FPS & Status HUD Overlay:";
        snprintf(rows[5].val, sizeof(rows[5].val), "[ %s ]", c->show_fps ? "ON" : "OFF");

        for (int r = 0; r < 6; r++) {
            float ry = content_y + (float)r * row_h;
            bool is_selected = (s_overlay.selected_row == r);
            if (is_selected) {
                overlay_draw_rect(b, mx + 16.0f, ry, mw - 32.0f, row_h - 4.0f, 0x3038BDF8);
                overlay_draw_rect_outline(b, mx + 16.0f, ry, mw - 32.0f, row_h - 4.0f, 1.0f, 0x8038BDF8);
            }
            overlay_draw_text(b, mx + 26.0f, ry + 10.0f, 1.0f, rows[r].label, 0xFFE2E8F0);
            uint32_t vc = 0xFF38BDF8;
            if ((r == 2 && c->vsync) || (r == 4 && c->cas) || (r == 5 && c->show_fps))
                vc = 0xFF10B981;
            overlay_draw_text(b, control_x, ry + 10.0f, 1.0f, rows[r].val, vc);
        }
    } else if (s_overlay.active_tab == TAB_CONTROLS) {
        struct { const char *label; float val; float min_v; float max_v; int is_toggle; } rows[7] = {
            { "Mouse Sensitivity:",       c->mouse_sens,     0.1f, 5.0f, 0 },
            { "Horizontal Sensitivity X:", c->mouse_sens_x,   0.1f, 5.0f, 0 },
            { "Vertical Sensitivity Y:",   c->mouse_sens_y,   0.1f, 5.0f, 0 },
            { "Stick Deadzone Comp:",      c->deadzone,       0.0f, 0.5f, 0 },
            { "EMA Input Smoothing:",      (float)c->mouse_smoothing, 0, 1, 1 },
            { "Invert Vertical Aim Axis:", (float)c->mouse_invert_y,  0, 1, 1 },
            { "Aim Saturation (Full):",    (float)c->mouse_full, 8.0f, 128.0f, 0 },
        };

        for (int r = 0; r < 7; r++) {
            float ry = content_y + (float)r * row_h;
            bool is_selected = (s_overlay.selected_row == r);
            if (is_selected) {
                overlay_draw_rect(b, mx + 16.0f, ry, mw - 32.0f, row_h - 4.0f, 0x3038BDF8);
                overlay_draw_rect_outline(b, mx + 16.0f, ry, mw - 32.0f, row_h - 4.0f, 1.0f, 0x8038BDF8);
            }
            overlay_draw_text(b, mx + 26.0f, ry + 10.0f, 1.0f, rows[r].label, 0xFFE2E8F0);

            if (rows[r].is_toggle) {
                const char *ts = rows[r].val > 0.5f ? "[ ON ]" : "[ OFF ]";
                uint32_t tc = rows[r].val > 0.5f ? 0xFF10B981 : 0xFF94A3B8;
                overlay_draw_text(b, control_x, ry + 10.0f, 1.0f, ts, tc);
            } else {
                /* Slider track */
                float sw = control_w - 70.0f;
                float sh = 8.0f;
                float sy = ry + 12.0f;
                overlay_draw_rect(b, control_x, sy, sw, sh, 0xFF1E293B);
                overlay_draw_rect_outline(b, control_x, sy, sw, sh, 1.0f, 0xFF475569);

                float ratio = (rows[r].val - rows[r].min_v) / (rows[r].max_v - rows[r].min_v);
                if (ratio < 0.0f) ratio = 0.0f;
                if (ratio > 1.0f) ratio = 1.0f;

                /* Filled bar and handle */
                overlay_draw_rect(b, control_x, sy, sw * ratio, sh, 0xFF38BDF8);
                overlay_draw_rect(b, control_x + sw * ratio - 3.0f, sy - 3.0f, 6.0f, sh + 6.0f, 0xFFF8FAFC);

                /* Value text */
                char val_str[16];
                if (r == 6) {
                    snprintf(val_str, sizeof(val_str), "%d", (int)rows[r].val);
                } else {
                    snprintf(val_str, sizeof(val_str), "%.2f", rows[r].val);
                }
                overlay_draw_text(b, control_x + sw + 10.0f, ry + 10.0f, 1.0f, val_str, 0xFF38BDF8);
            }
        }
    } else if (s_overlay.active_tab == TAB_TELEMETRY) {
        /* Audio Controls + Live GPU/Engine Telemetry */
        for (int r = 0; r < 2; r++) {
            float ry = content_y + (float)r * row_h;
            if (s_overlay.selected_row == r) {
                overlay_draw_rect(b, mx + 16.0f, ry, mw - 32.0f, row_h - 4.0f, 0x3038BDF8);
                overlay_draw_rect_outline(b, mx + 16.0f, ry, mw - 32.0f, row_h - 4.0f, 1.0f, 0x8038BDF8);
            }
            if (r == 0) {
                overlay_draw_text(b, mx + 26.0f, ry + 10.0f, 1.0f, "Master Game Audio Volume:", 0xFFE2E8F0);
                float sw = control_w - 70.0f;
                float sy = ry + 12.0f;
                float ratio = (float)c->audio_volume / 100.0f;
                overlay_draw_rect(b, control_x, sy, sw, 8.0f, 0xFF1E293B);
                overlay_draw_rect_outline(b, control_x, sy, sw, 8.0f, 1.0f, 0xFF475569);
                overlay_draw_rect(b, control_x, sy, sw * ratio, 8.0f, c->audio_mute ? 0xFF64748B : 0xFF38BDF8);
                overlay_draw_rect(b, control_x + sw * ratio - 3.0f, sy - 3.0f, 6.0f, 14.0f, 0xFFF8FAFC);
                char vs[16];
                snprintf(vs, sizeof(vs), "%d%%", c->audio_volume);
                overlay_draw_text(b, control_x + sw + 10.0f, ry + 10.0f, 1.0f, vs, 0xFF38BDF8);
            } else {
                overlay_draw_text(b, mx + 26.0f, ry + 10.0f, 1.0f, "Mute Game Audio (Software):", 0xFFE2E8F0);
                overlay_draw_text(b, control_x, ry + 10.0f, 1.0f,
                                  c->audio_mute ? "[ MUTED ]" : "[ ACTIVE ]",
                                  c->audio_mute ? 0xFFEF4444 : 0xFF10B981);
            }
        }

        overlay_draw_rect(b, mx + 20.0f, content_y + 78.0f, mw - 40.0f, 1.0f, 0xFF1E293B);

        char l1[96], l2[96], l3[96], l4[96];
        snprintf(l1, sizeof(l1), "LIVE PERF:  %.1f FPS (%.2f ms) | DRAWS/FRAME: %u | TOTAL: %llu",
                 live_fps, live_ms, draws_in_frame, (unsigned long long)total_draws);
#ifdef _WIN32
        const char *renderer = "D3D11";
        const char *shader_backend = "HLSL JIT (DXBC Cache)";
#else
        const char *renderer = "OpenGL";
        const char *shader_backend = "GLSL JIT";
#endif
        snprintf(l2, sizeof(l2), "DISPLAY:    %s %ux (%ux%u) | Swap: %ux%u | Upscaler: %s",
                 renderer, boot_res_scale, 640u * boot_res_scale, 480u * boot_res_scale,
                 screen_w, screen_h, c->cas ? "FidelityFX CAS" : "Bilinear");
        snprintf(l3, sizeof(l3), "AUDIO PIPE: MCPX APU Software Master Gain %d%% (%s)",
                 c->audio_volume, c->audio_mute ? "MUTED" : "STREAMING");
        snprintf(l4, sizeof(l4), "SHADERS:    %s", shader_backend);

        overlay_draw_text(b, mx + 26.0f, content_y + 92.0f, 1.0f, l1, 0xFF38BDF8);
        overlay_draw_text(b, mx + 26.0f, content_y + 118.0f, 1.0f, l2, 0xFFE2E8F0);
        overlay_draw_text(b, mx + 26.0f, content_y + 144.0f, 1.0f, l3, 0xFFE2E8F0);
        overlay_draw_text(b, mx + 26.0f, content_y + 170.0f, 1.0f, l4, 0xFFE2E8F0);
        overlay_draw_text(b, mx + 26.0f, content_y + 202.0f, 1.0f,
                          "HOTKEYS: F1/Home=Overlay | F9=Mouse Lock | F11=Fullscreen | F12=Shot", 0xFF94A3B8);
    } else {
        /* TAB_NETWORK: Live XNet HLE & LAN Multiplayer Status */
        float ry = content_y;
        if (s_overlay.selected_row == 0) {
            overlay_draw_rect(b, mx + 16.0f, ry, mw - 32.0f, row_h - 4.0f, 0x3038BDF8);
            overlay_draw_rect_outline(b, mx + 16.0f, ry, mw - 32.0f, row_h - 4.0f, 1.0f, 0x8038BDF8);
        }
        overlay_draw_text(b, mx + 26.0f, ry + 10.0f, 1.0f, "Port Offset (Applies After Restart):", 0xFFE2E8F0);
        char port_str[32];
        snprintf(port_str, sizeof(port_str), "< +%d %s>",
                 c->net_port_base, c->net_port_base == 0 ? "(STD)" : "(OFFSET)");
        overlay_draw_text(b, control_x, ry + 10.0f, 1.0f, port_str, 0xFF38BDF8);

        overlay_draw_rect(b, mx + 20.0f, content_y + 42.0f, mw - 40.0f, 1.0f, 0xFF1E293B);

        char n1[96], n2[96], n3[96], n4[96], n5[96], n6[96];
        snprintf(n1, sizeof(n1), "PROFILE:   Callsign: %s | Session: %s",
                 c->player_name, c->session_name);
        snprintf(n2, sizeof(n2), "ADDRESS:   LAN IPv4: %s | Virtual XNADDR: %s",
                 net_status.local_ip_str[0] ? net_status.local_ip_str : "0.0.0.0",
                 net_status.virtual_ip_str[0] ? net_status.virtual_ip_str : "127.0.0.1");
        snprintf(n3, sizeof(n3), "PORTS:     Game UDP: %u | VDP Voice: %u | Beacon: %u",
                 net_status.bound_game_port ? net_status.bound_game_port : (uint16_t)(1000u + net_status.port_offset),
                 (uint16_t)((net_status.bound_game_port ? net_status.bound_game_port : 1000u + net_status.port_offset) + 1u),
                 net_status.bound_disc_port ? net_status.bound_disc_port : (uint16_t)(3658u + net_status.port_offset));
        snprintf(n4, sizeof(n4), "XNET HLE:  %s | Sockets: %u | Peers: %u | Keys: %u",
                 net_status.initialized ? "ACTIVE" : "STANDBY",
                 net_status.active_sockets, net_status.peer_count, net_status.registered_keys);
        snprintf(n5, sizeof(n5), "TRAFFIC:   TX: %llu pkts (%llu B) | RX: %llu pkts (%llu B)",
                 (unsigned long long)net_status.packets_sent, (unsigned long long)net_status.bytes_sent,
                 (unsigned long long)net_status.packets_recv, (unsigned long long)net_status.bytes_recv);
        snprintf(n6, sizeof(n6), "TARGET:    %s",
                 net_status.connect_target[0] ? net_status.connect_target : "Listening for System Link LAN & Direct IP");

        overlay_draw_text(b, mx + 26.0f, content_y + 56.0f, 1.0f, n1, 0xFF38BDF8);
        overlay_draw_text(b, mx + 26.0f, content_y + 82.0f, 1.0f, n2, 0xFFE2E8F0);
        overlay_draw_text(b, mx + 26.0f, content_y + 108.0f, 1.0f, n3, 0xFFE2E8F0);
        overlay_draw_text(b, mx + 26.0f, content_y + 134.0f, 1.0f, n4,
                          net_status.initialized ? 0xFF10B981 : 0xFF94A3B8);
        overlay_draw_text(b, mx + 26.0f, content_y + 160.0f, 1.0f, n5, 0xFFE2E8F0);
        overlay_draw_text(b, mx + 26.0f, content_y + 186.0f, 1.0f, n6, 0xFF38BDF8);
        overlay_draw_text(b, mx + 26.0f, content_y + 218.0f, 1.0f,
                          "TIP: Use Desktop Launcher Server Browser to discover/join or host", 0xFF94A3B8);
    }

    if (s_overlay.status_timer > 0) {
        s_overlay.status_timer--;
        overlay_draw_text(b, mx + 20.0f, my + mh - 66.0f, 1.0f, s_overlay.status_msg, 0xFF10B981);
    }

    /* Footer Buttons */
    float btn_w = 200.0f;
    float btn_h = 30.0f;
    float save_btn_x = mx + 20.0f;
    float save_btn_y = my + mh - 44.0f;
    bool hover_save = point_in_rect(s_overlay.mouse_x, s_overlay.mouse_y, save_btn_x, save_btn_y, btn_w, btn_h);

    overlay_draw_rect(b, save_btn_x, save_btn_y, btn_w, btn_h, hover_save ? 0xFF0284C7 : 0xFF38BDF8);
    overlay_draw_text(b, save_btn_x + 14.0f, save_btn_y + 9.0f, 1.0f, "[ APPLY & SAVE TO INI ]", 0xFF0B0E14);

    float reset_btn_x = mx + 230.0f;
    bool hover_reset = point_in_rect(s_overlay.mouse_x, s_overlay.mouse_y, reset_btn_x, save_btn_y, 150.0f, btn_h);
    overlay_draw_rect(b, reset_btn_x, save_btn_y, 150.0f, btn_h, hover_reset ? 0xFF334155 : 0xFF1E293B);
    overlay_draw_text(b, reset_btn_x + 12.0f, save_btn_y + 9.0f, 1.0f, "[ RESET DEFAULTS ]", 0xFFF8FAFC);

    float close_btn_x = mx + mw - 140.0f;
    bool hover_close_btn = point_in_rect(s_overlay.mouse_x, s_overlay.mouse_y, close_btn_x, save_btn_y, 120.0f, btn_h);
    overlay_draw_rect(b, close_btn_x, save_btn_y, 120.0f, btn_h, hover_close_btn ? 0xFF334155 : 0xFF1E293B);
    overlay_draw_text(b, close_btn_x + 14.0f, save_btn_y + 9.0f, 1.0f, "[ CLOSE (ESC) ]", 0xFFF8FAFC);

    return b;
}

#ifdef _WIN32
void overlay_render(ID3D11RenderTargetView *backbuffer_rtv, uint32_t screen_w, uint32_t screen_h)
{
    if (!backbuffer_rtv || !s_overlay.device || !s_overlay.context)
        return;
    const OverlayBatch *b = build_overlay_batch(screen_w, screen_h);
    if (!b || b->count == 0) return;
    UINT vert_count = b->count > 1024 * 6 ? 1024 * 6 : b->count;

    /* Update dynamic vertex buffer */
    D3D11_MAPPED_SUBRESOURCE mapped;
    HRESULT hr = ID3D11DeviceContext_Map(s_overlay.context, (ID3D11Resource *)s_overlay.vb,
                                         0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (SUCCEEDED(hr)) {
        memcpy(mapped.pData, b->vertices, vert_count * sizeof(OverlayVertex));
        ID3D11DeviceContext_Unmap(s_overlay.context, (ID3D11Resource *)s_overlay.vb, 0);
    } else {
        return;
    }

    /* Update screen constant buffer */
    hr = ID3D11DeviceContext_Map(s_overlay.context, (ID3D11Resource *)s_overlay.cb_screen,
                                 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (SUCCEEDED(hr)) {
        float dim[4] = { (float)screen_w, (float)screen_h, 0.0f, 0.0f };
        memcpy(mapped.pData, dim, sizeof(dim));
        ID3D11DeviceContext_Unmap(s_overlay.context, (ID3D11Resource *)s_overlay.cb_screen, 0);
    }

    /* Set pipeline state */
    ID3D11DeviceContext_OMSetRenderTargets(s_overlay.context, 1, &backbuffer_rtv, NULL);

    D3D11_VIEWPORT vp = {0};
    vp.Width = (float)screen_w;
    vp.Height = (float)screen_h;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_RSSetViewports(s_overlay.context, 1, &vp);

    UINT stride = sizeof(OverlayVertex);
    UINT offset = 0;
    ID3D11DeviceContext_IASetInputLayout(s_overlay.context, s_overlay.layout);
    ID3D11DeviceContext_IASetVertexBuffers(s_overlay.context, 0, 1, &s_overlay.vb, &stride, &offset);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_overlay.context, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    ID3D11DeviceContext_VSSetShader(s_overlay.context, s_overlay.vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_overlay.context, 0, 1, &s_overlay.cb_screen);

    ID3D11DeviceContext_PSSetShader(s_overlay.context, s_overlay.ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_overlay.context, 0, 1, &s_overlay.atlas_srv);
    ID3D11DeviceContext_PSSetSamplers(s_overlay.context, 0, 1, &s_overlay.sampler);

    const float blend_factor[4] = { 0, 0, 0, 0 };
    ID3D11DeviceContext_OMSetBlendState(s_overlay.context, s_overlay.blend_state, blend_factor, 0xFFFFFFFF);
    ID3D11DeviceContext_OMSetDepthStencilState(s_overlay.context, NULL, 0);

    /* Draw full batch */
    ID3D11DeviceContext_Draw(s_overlay.context, vert_count, 0);
}
#else
bool overlay_init_gl(void)
{
    static const char vertex[] =
        "#version 430 core\n"
        "layout(location = 0) in vec2 pos;\n"
        "layout(location = 1) in vec2 uv;\n"
        "layout(location = 2) in vec4 color;\n"
        "uniform vec2 screen_dim;\n"
        "out vec2 atlas_uv;\n"
        "out vec4 vertex_color;\n"
        "void main() {\n"
        "    vec2 ndc = pos * 2.0 / screen_dim - 1.0;\n"
        "    gl_Position = vec4(ndc.x, -ndc.y, 0.0, 1.0);\n"
        "    atlas_uv = uv;\n"
        "    vertex_color = color;\n"
        "}\n";
    static const char fragment[] =
        "#version 430 core\n"
        "layout(binding = 0) uniform sampler2D atlas;\n"
        "in vec2 atlas_uv;\n"
        "in vec4 vertex_color;\n"
        "layout(location = 0) out vec4 frag_color;\n"
        "void main() {\n"
        "    frag_color = vertex_color * vec4(1.0, 1.0, 1.0, texture(atlas, atlas_uv).r);\n"
        "}\n";
    GLuint vs = gpu_gl_compile_shader(GL_VERTEX_SHADER, vertex, "overlay vertex");
    GLuint fs = gpu_gl_compile_shader(GL_FRAGMENT_SHADER, fragment, "overlay fragment");
    GLuint program = vs && fs ? gpu_gl_link_shaders(vs, fs, "overlay") : 0;
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    if (!program)
        return false;

    s_overlay.gl_program = program;
    s_overlay.gl_screen_dim = glGetUniformLocation(program, "screen_dim");
    glGenVertexArrays(1, &s_overlay.gl_vao);
    glGenBuffers(1, &s_overlay.gl_vbo);
    glBindVertexArray(s_overlay.gl_vao);
    glBindBuffer(GL_ARRAY_BUFFER, s_overlay.gl_vbo);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(OverlayVertex),
                          (const void *)offsetof(OverlayVertex, x));
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(OverlayVertex),
                          (const void *)offsetof(OverlayVertex, u));
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(OverlayVertex),
                          (const void *)offsetof(OverlayVertex, color));

    uint8_t atlas[128 * 128];
    overlay_font_build_atlas(atlas, 128, 128);
    glGenTextures(1, &s_overlay.gl_atlas);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, s_overlay.gl_atlas);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 128, 128, 0, GL_RED, GL_UNSIGNED_BYTE, atlas);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    xbox_FramebufferWindowLockOverlay();
    load_overlay_config();
    overlay_batch_init(&s_overlay.batch, 512);
    xbox_FramebufferWindowUnlockOverlay();
    return true;
}

void overlay_render_gl(uint32_t screen_w, uint32_t screen_h)
{
    if (!s_overlay.gl_program)
        return;

    xbox_FramebufferWindowLockOverlay();
    const OverlayBatch *b = build_overlay_batch(screen_w, screen_h);
    if (b && b->count) {
        glBindBuffer(GL_ARRAY_BUFFER, s_overlay.gl_vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)b->count * sizeof(OverlayVertex),
                     b->vertices, GL_STREAM_DRAW);
    }
    uint32_t count = b ? b->count : 0;
    xbox_FramebufferWindowUnlockOverlay();
    if (!count)
        return;

    glUseProgram(s_overlay.gl_program);
    glUniform2f(s_overlay.gl_screen_dim, (float)screen_w, (float)screen_h);
    glBindVertexArray(s_overlay.gl_vao);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, s_overlay.gl_atlas);
    glBindSampler(0, 0);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)count);
}
#endif
