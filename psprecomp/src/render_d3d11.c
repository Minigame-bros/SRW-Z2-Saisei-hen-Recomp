/* psprecomp -- Direct3D 11 hardware GPU render backend.
 *
 * Implements the psp_render_backend interface (include/psprecomp/render.h)
 * directly on the GPU with configurable internal resolution scaling (1x..4x,
 * default 4x = 1920x1080), texture caching, and zero-copy presentation into
 * window.c's D3D11 swapchain.
 *
 * The software rasterizer in render.c remains completely untouched as the
 * reference oracle and fallback (toggle live with F7 or PSP_RENDER=software).
 */

#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "psprecomp/render.h"
#include "psprecomp/mem.h"
#include "psprecomp/config.h"
#include "psprecomp/overlay.h"
#include "d3d11_ge_shaders.h"

#define PSP_W 480
#define PSP_H 272

/* Shared D3D11 device/context owned by window.c */
extern ID3D11Device        *psp_d3d11_get_device(void);
extern ID3D11DeviceContext *psp_d3d11_get_context(void);
extern void                 psp_d3d11_lock(void);
extern void                 psp_d3d11_unlock(void);

/* ---- GPU vertex & constant buffer layouts -------------------------------- */

typedef struct {
    float    x, y, z;
    uint32_t rgba;
    float    u, v;
} ge_gpu_vertex;

typedef struct {
    float    tex_info[4];   /* xy = inv_tex_size, z = tex_enable, w = clear_mode */
    uint32_t tex_cfg[4];    /* x = func, y = alpha, z = double, w = 0 */
    float    tex_env[4];    /* rgb = TEC, a = 1 */
    uint32_t atest_cfg[4];  /* x = enable, y = func, z = ref, w = mask */
    uint32_t ctest_cfg[4];  /* x = enable, y = func, z = ref24, w = mask24 */
} ge_cb_data;

/* ---- Render target table (per VRAM fb_addr) ------------------------------ */

#define MAX_RTS 8

typedef struct {
    uint32_t                  fb_addr;
    ID3D11Texture2D          *tex;
    ID3D11RenderTargetView   *rtv;
    ID3D11ShaderResourceView *srv;
    int                       w, h;
    int                       drawn_this_frame;
    int                       drawn_ever;
} gpu_rt;

/* ---- Texture cache (256 sets x 4 ways = 1024 entries) -------------------- */

#define TEX_CACHE_SETS 256
#define TEX_CACHE_WAYS 4
#define TEX_CACHE_SIZE (TEX_CACHE_SETS * TEX_CACHE_WAYS)

typedef struct {
    uint32_t                  addr;
    int                       bw, w, h, fmt, swizzle;
    int                       gpu_w, gpu_h;
    uint64_t                  content_hash;
    uint64_t                  clut_hash;
    uint64_t                  last_used;
    ID3D11Texture2D          *tex;
    ID3D11ShaderResourceView *srv;
} tex_cache_entry;

/* ---- State caches -------------------------------------------------------- */

#define BLEND_CACHE_SIZE 64
#define DS_CACHE_SIZE    64

typedef struct {
    uint64_t          key;
    ID3D11BlendState *state;
} blend_cache_entry;

typedef struct {
    uint64_t                 key;
    ID3D11DepthStencilState *state;
} ds_cache_entry;

/* ---- Backend globals ----------------------------------------------------- */

#define VB_MAX_VERTS 65536

static int                        g_ready = 0;
static int                        g_res_scale = 4; /* 1..4 (4 = 1920x1080) */
static uint32_t                   g_cur_fb_addr = 0;
static uint32_t                   g_cur_fb_stride = 512;
static int                        g_cur_fb_fmt = 3;
static gpu_rt                    *g_cur_rt = NULL;
static ID3D11ShaderResourceView  *g_front_srv = NULL;
static int                        g_front_w = 0, g_front_h = 0;

static ID3D11VertexShader        *g_vs = NULL;
static ID3D11PixelShader         *g_ps = NULL;
static ID3D11InputLayout         *g_il = NULL;
static ID3D11Buffer              *g_cb = NULL;
static ID3D11Buffer              *g_vb = NULL;
static ID3D11RasterizerState     *g_rast = NULL;
static ID3D11SamplerState        *g_samplers[8]; /* bit0=linear, bit1=clamp_u, bit2=clamp_v */
static ID3D11Texture2D           *g_ds_tex = NULL;
static ID3D11DepthStencilView    *g_dsv = NULL;
static ID3D11Texture2D           *g_rtt_copy_tex = NULL;
static ID3D11ShaderResourceView  *g_rtt_copy_srv = NULL;
static int                        g_ds_w = 0, g_ds_h = 0;

static gpu_rt                     g_rts[MAX_RTS];
static tex_cache_entry            g_tex_cache[TEX_CACHE_SIZE];
static uint64_t                   g_tex_clock = 0;
static uint32_t                  *g_decode_buf = NULL;
static size_t                     g_decode_cap = 0;

static blend_cache_entry          g_blend_cache[BLEND_CACHE_SIZE];
static int                        g_blend_count = 0;
static ds_cache_entry             g_ds_cache[DS_CACHE_SIZE];
static int                        g_ds_count = 0;

static ge_gpu_vertex              g_vbuf[VB_MAX_VERTS];
static int                        g_vcount = 0;
static int                        g_vb_offset = 0;

/* ---- Draw-call batching & per-list fast texture reuse -------------------- */

typedef struct {
    gpu_rt                   *rt;
    ID3D11ShaderResourceView *tex_srv;
    int                       samp_idx;
    int                       use_absdiff;
    D3D11_PRIMITIVE_TOPOLOGY  topo;
    D3D11_RECT                scissor;
    ID3D11BlendState         *bs;
    float                     bf[4];
    ID3D11DepthStencilState  *dss;
    UINT                      sref;
    ge_cb_data                cb;
} ge_batch_state;

static ge_batch_state             g_batch_st;
static int                        g_batch_active = 0;
static int                        g_batch_enabled = -1;

static uint64_t                   g_list_gen = 1;
static uint64_t                   g_last_tex_gen = 0;
static uint32_t                   g_last_tex_addr = 0;
static int                        g_last_tex_bw = 0, g_last_tex_w = 0, g_last_tex_h = 0;
static int                        g_last_tex_fmt = 0, g_last_tex_swizzle = 0;
static uint64_t                   g_last_tex_cluth = 0;
static ID3D11ShaderResourceView  *g_last_tex_srv = NULL;

/* ---- Helpers ------------------------------------------------------------- */

static const int TEX_BPP[11] = { 16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8 };

static uint64_t fnv1a_bytes(const uint8_t *p, size_t n, uint64_t h) {
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t hash_texture_content(const psp_draw_state *st) {
    if (st->tex_fmt < 0 || st->tex_fmt > PSP_TPSM_DXT5) return 0;
    const uint32_t bpp = (uint32_t)TEX_BPP[st->tex_fmt];
    const uint32_t bw = (uint32_t)(st->tex_bw > 0 ? st->tex_bw : st->tex_w);
    const uint32_t rowb = bw * bpp / 8u;
    const size_t total = (size_t)rowb * (size_t)st->tex_h;
    if (total == 0) return 0;
    const uint8_t *ptr = (const uint8_t *)psp_mem_ptr(st->tex_addr, (uint32_t)total);
    if (!ptr) return 0;

    uint64_t h = 14695981039346656037ULL ^ (uint64_t)total;
    if (total <= 4096) {
        const size_t words = total / 8;
        const uint64_t *wp = (const uint64_t *)ptr;
        for (size_t i = 0; i < words; i++) {
            h ^= wp[i];
            h *= 1099511628211ULL;
        }
        if (total & 7) h = fnv1a_bytes(ptr + words * 8, total & 7, h);
    } else {
        /* Stride-sample 128 64-bit words across the texture for fast change detection */
        const size_t words = total / 8;
        const uint64_t *wp = (const uint64_t *)ptr;
        size_t step = words / 128;
        if (step < 1) step = 1;
        for (size_t i = 0; i < words; i += step) {
            h ^= wp[i];
            h *= 1099511628211ULL;
        }
        h ^= wp[words - 1];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t hash_clut(const psp_draw_state *st) {
    if (st->tex_fmt < PSP_TPSM_T4 || st->tex_fmt > PSP_TPSM_T32 || !st->clut) return 0;
    uint64_t h = 14695981039346656037ULL;
    h ^= (uint64_t)st->clut_fmt | ((uint64_t)st->clut_shift << 8) |
         ((uint64_t)st->clut_mask << 16) | ((uint64_t)st->clut_start << 24);
    h *= 1099511628211ULL;
    size_t n = (st->tex_fmt == PSP_TPSM_T4) ? 64 : 1024;
    const uint64_t *wp = (const uint64_t *)st->clut;
    for (size_t i = 0; i < n / 8; i++) {
        h ^= wp[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void release_rts_and_depth(void) {
    for (int i = 0; i < MAX_RTS; i++) {
        if (g_rts[i].srv) { ID3D11ShaderResourceView_Release(g_rts[i].srv); g_rts[i].srv = NULL; }
        if (g_rts[i].rtv) { ID3D11RenderTargetView_Release(g_rts[i].rtv); g_rts[i].rtv = NULL; }
        if (g_rts[i].tex) { ID3D11Texture2D_Release(g_rts[i].tex); g_rts[i].tex = NULL; }
        g_rts[i].fb_addr = 0;
        g_rts[i].drawn_this_frame = 0;
        g_rts[i].drawn_ever = 0;
    }
    g_cur_rt = NULL;
    g_front_srv = NULL;
    g_front_w = g_front_h = 0;
    if (g_dsv) { ID3D11DepthStencilView_Release(g_dsv); g_dsv = NULL; }
    if (g_ds_tex) { ID3D11Texture2D_Release(g_ds_tex); g_ds_tex = NULL; }
    if (g_rtt_copy_srv) { ID3D11ShaderResourceView_Release(g_rtt_copy_srv); g_rtt_copy_srv = NULL; }
    if (g_rtt_copy_tex) { ID3D11Texture2D_Release(g_rtt_copy_tex); g_rtt_copy_tex = NULL; }
    g_ds_w = g_ds_h = 0;
}

static int ensure_depth_and_copy(ID3D11Device *dev, int w, int h) {
    if (g_dsv && g_ds_w == w && g_ds_h == h) return 0;
    if (g_dsv) { ID3D11DepthStencilView_Release(g_dsv); g_dsv = NULL; }
    if (g_ds_tex) { ID3D11Texture2D_Release(g_ds_tex); g_ds_tex = NULL; }
    if (g_rtt_copy_srv) { ID3D11ShaderResourceView_Release(g_rtt_copy_srv); g_rtt_copy_srv = NULL; }
    if (g_rtt_copy_tex) { ID3D11Texture2D_Release(g_rtt_copy_tex); g_rtt_copy_tex = NULL; }

    D3D11_TEXTURE2D_DESC dd;
    ZeroMemory(&dd, sizeof(dd));
    dd.Width = (UINT)w;
    dd.Height = (UINT)h;
    dd.MipLevels = 1;
    dd.ArraySize = 1;
    dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dd.SampleDesc.Count = 1;
    dd.Usage = D3D11_USAGE_DEFAULT;
    dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &dd, NULL, &g_ds_tex))) return -1;
    if (FAILED(ID3D11Device_CreateDepthStencilView(dev, (ID3D11Resource *)g_ds_tex, NULL, &g_dsv))) return -1;

    D3D11_TEXTURE2D_DESC cd;
    ZeroMemory(&cd, sizeof(cd));
    cd.Width = (UINT)w;
    cd.Height = (UINT)h;
    cd.MipLevels = 1;
    cd.ArraySize = 1;
    cd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    cd.SampleDesc.Count = 1;
    cd.Usage = D3D11_USAGE_DEFAULT;
    cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &cd, NULL, &g_rtt_copy_tex))) return -1;
    if (FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)g_rtt_copy_tex, NULL, &g_rtt_copy_srv))) return -1;

    g_ds_w = w;
    g_ds_h = h;
    {
        ID3D11DeviceContext *ctx = psp_d3d11_get_context();
        if (ctx) {
            ID3D11DeviceContext_ClearDepthStencilView(ctx, g_dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
        }
    }
    return 0;
}

static gpu_rt *get_or_create_rt(ID3D11Device *dev, ID3D11DeviceContext *ctx, uint32_t addr) {
    const int w = PSP_W * g_res_scale;
    const int h = PSP_H * g_res_scale;
    if (ensure_depth_and_copy(dev, w, h) != 0) return NULL;

    for (int i = 0; i < MAX_RTS; i++) {
        if (g_rts[i].tex && g_rts[i].fb_addr == addr && g_rts[i].w == w && g_rts[i].h == h) {
            return &g_rts[i];
        }
    }
    int slot = -1;
    for (int i = 0; i < MAX_RTS; i++) {
        if (!g_rts[i].tex) { slot = i; break; }
    }
    if (slot < 0) {
        slot = 0;
        if (g_rts[slot].srv) ID3D11ShaderResourceView_Release(g_rts[slot].srv);
        if (g_rts[slot].rtv) ID3D11RenderTargetView_Release(g_rts[slot].rtv);
        if (g_rts[slot].tex) ID3D11Texture2D_Release(g_rts[slot].tex);
        ZeroMemory(&g_rts[slot], sizeof(g_rts[slot]));
    }

    D3D11_TEXTURE2D_DESC td;
    ZeroMemory(&td, sizeof(td));
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    gpu_rt *rt = &g_rts[slot];
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &rt->tex))) return NULL;
    if (FAILED(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)rt->tex, NULL, &rt->rtv))) return NULL;
    if (FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)rt->tex, NULL, &rt->srv))) return NULL;
    rt->fb_addr = addr;
    rt->w = w;
    rt->h = h;
    rt->drawn_this_frame = 0;
    rt->drawn_ever = 0;
    const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    ID3D11DeviceContext_ClearRenderTargetView(ctx, rt->rtv, black);
    return rt;
}

static gpu_rt *find_rt_by_addr(uint32_t addr) {
    for (int i = 0; i < MAX_RTS; i++) {
        if (g_rts[i].tex && g_rts[i].fb_addr == addr && g_rts[i].drawn_ever) {
            return &g_rts[i];
        }
    }
    return NULL;
}

/* ---- State mapping (PSP -> D3D11) ---------------------------------------- */

static D3D11_COMPARISON_FUNC map_cmp(int f) {
    switch (f & 7) {
    case 0: return D3D11_COMPARISON_NEVER;
    case 1: return D3D11_COMPARISON_ALWAYS;
    case 2: return D3D11_COMPARISON_EQUAL;
    case 3: return D3D11_COMPARISON_NOT_EQUAL;
    case 4: return D3D11_COMPARISON_LESS;
    case 5: return D3D11_COMPARISON_LESS_EQUAL;
    case 6: return D3D11_COMPARISON_GREATER;
    default: return D3D11_COMPARISON_GREATER_EQUAL;
    }
}

static D3D11_STENCIL_OP map_sop(int op) {
    switch (op) {
    case 0: return D3D11_STENCIL_OP_KEEP;
    case 1: return D3D11_STENCIL_OP_ZERO;
    case 2: return D3D11_STENCIL_OP_REPLACE;
    case 3: return D3D11_STENCIL_OP_INVERT;
    case 4: return D3D11_STENCIL_OP_INCR_SAT;
    case 5: return D3D11_STENCIL_OP_DECR_SAT;
    default: return D3D11_STENCIL_OP_KEEP;
    }
}

static D3D11_BLEND map_blend_factor(int code, int is_src, uint32_t fix, float bf[4], int *used_bf) {
    switch (code) {
    case 0: return is_src ? D3D11_BLEND_DEST_COLOR : D3D11_BLEND_SRC_COLOR;
    case 1: return is_src ? D3D11_BLEND_INV_DEST_COLOR : D3D11_BLEND_INV_SRC_COLOR;
    case 2: return D3D11_BLEND_SRC_ALPHA;
    case 3: return D3D11_BLEND_INV_SRC_ALPHA;
    case 4: return D3D11_BLEND_DEST_ALPHA;
    case 5: return D3D11_BLEND_INV_DEST_ALPHA;
    case 6: return D3D11_BLEND_SRC_ALPHA;
    case 7: return D3D11_BLEND_INV_SRC_ALPHA;
    case 8: return D3D11_BLEND_DEST_ALPHA;
    case 9: return D3D11_BLEND_INV_DEST_ALPHA;
    default: {
        uint32_t rgb = fix & 0xFFFFFFu;
        if (rgb == 0x000000u) return D3D11_BLEND_ZERO;
        if (rgb == 0xFFFFFFu) return D3D11_BLEND_ONE;
        bf[0] = (float)(rgb & 0xFFu) / 255.0f;
        bf[1] = (float)((rgb >> 8) & 0xFFu) / 255.0f;
        bf[2] = (float)((rgb >> 16) & 0xFFu) / 255.0f;
        bf[3] = 1.0f;
        *used_bf = 1;
        return D3D11_BLEND_BLEND_FACTOR;
    }
    }
}

static ID3D11BlendState *get_blend_state(ID3D11Device *dev, const psp_draw_state *st, float bf[4]) {
    bf[0] = bf[1] = bf[2] = bf[3] = 1.0f;
    uint8_t mask = D3D11_COLOR_WRITE_ENABLE_ALL;
    int enable = 0;
    D3D11_BLEND sb = D3D11_BLEND_ONE, db = D3D11_BLEND_ZERO;
    D3D11_BLEND_OP op = D3D11_BLEND_OP_ADD;

    if (st->clear) {
        mask = 0;
        if (st->clear_color) mask |= (D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE);
        if (st->clear_alpha) mask |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
    } else if (st->blend && st->blend_op != 5) {
        enable = 1;
        int used_bf = 0;
        sb = map_blend_factor(st->blend_src, 1, st->blend_sfix, bf, &used_bf);
        db = map_blend_factor(st->blend_dst, 0, st->blend_dfix, bf, &used_bf);
        switch (st->blend_op) {
        case 0: op = D3D11_BLEND_OP_ADD; break;
        case 1: op = D3D11_BLEND_OP_SUBTRACT; break;
        case 2: op = D3D11_BLEND_OP_REV_SUBTRACT; break;
        case 3: op = D3D11_BLEND_OP_MIN; sb = D3D11_BLEND_ONE; db = D3D11_BLEND_ONE; break;
        case 4: op = D3D11_BLEND_OP_MAX; sb = D3D11_BLEND_ONE; db = D3D11_BLEND_ONE; break;
        default: op = D3D11_BLEND_OP_ADD; break;
        }
    }

    uint64_t key = (uint64_t)enable | ((uint64_t)sb << 2) | ((uint64_t)db << 8) |
                   ((uint64_t)op << 14) | ((uint64_t)mask << 20);
    for (int i = 0; i < g_blend_count; i++) {
        if (g_blend_cache[i].key == key) return g_blend_cache[i].state;
    }

    D3D11_BLEND_DESC bd;
    ZeroMemory(&bd, sizeof(bd));
    bd.RenderTarget[0].BlendEnable = enable ? TRUE : FALSE;
    bd.RenderTarget[0].SrcBlend = sb;
    bd.RenderTarget[0].DestBlend = db;
    bd.RenderTarget[0].BlendOp = op;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = mask;

    ID3D11BlendState *bs = NULL;
    if (FAILED(ID3D11Device_CreateBlendState(dev, &bd, &bs))) return NULL;
    if (g_blend_count < BLEND_CACHE_SIZE) {
        g_blend_cache[g_blend_count].key = key;
        g_blend_cache[g_blend_count].state = bs;
        g_blend_count++;
    }
    return bs;
}

static ID3D11DepthStencilState *get_ds_state(ID3D11Device *dev, const psp_draw_state *st) {
    int z_en = 0, z_wr = 0, z_fn = 1;
    int s_en = 0, s_fn = 1, s_sf = 0, s_zf = 0, s_zp = 0, s_mk = 0xFF;

    if (st->clear) {
        if (st->clear_depth) {
            z_en = 1; z_wr = 1; z_fn = 1; /* ALWAYS */
        }
        if (st->clear_alpha) {
            s_en = 1; s_fn = 1; /* ALWAYS */
            s_sf = 2; s_zf = 2; s_zp = 2; /* REPLACE */
            s_mk = 0xFF;
        }
    } else {
        z_en = st->ztest ? 1 : 0;
        z_wr = (st->ztest && st->zwrite) ? 1 : 0;
        z_fn = st->zfunc & 7;
        s_en = st->stest ? 1 : 0;
        if (s_en) {
            s_fn = st->stest_func & 7;
            s_sf = st->sop_sfail & 7;
            s_zf = st->sop_zfail & 7;
            s_zp = st->sop_zpass & 7;
            s_mk = st->stest_mask & 0xFF;
        }
    }

    uint64_t key = (uint64_t)z_en | ((uint64_t)z_wr << 1) | ((uint64_t)z_fn << 2) |
                   ((uint64_t)s_en << 6) | ((uint64_t)s_fn << 7) | ((uint64_t)s_sf << 10) |
                   ((uint64_t)s_zf << 13) | ((uint64_t)s_zp << 16) | ((uint64_t)s_mk << 20);
    for (int i = 0; i < g_ds_count; i++) {
        if (g_ds_cache[i].key == key) return g_ds_cache[i].state;
    }

    D3D11_DEPTH_STENCIL_DESC dsd;
    ZeroMemory(&dsd, sizeof(dsd));
    dsd.DepthEnable = z_en ? TRUE : FALSE;
    dsd.DepthWriteMask = z_wr ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    dsd.DepthFunc = map_cmp(z_fn);
    dsd.StencilEnable = s_en ? TRUE : FALSE;
    dsd.StencilReadMask = (UINT8)s_mk;
    dsd.StencilWriteMask = 0xFF;
    dsd.FrontFace.StencilFunc = map_cmp(s_fn);
    dsd.FrontFace.StencilFailOp = map_sop(s_sf);
    dsd.FrontFace.StencilDepthFailOp = map_sop(s_zf);
    dsd.FrontFace.StencilPassOp = map_sop(s_zp);
    dsd.BackFace = dsd.FrontFace;

    ID3D11DepthStencilState *dss = NULL;
    if (FAILED(ID3D11Device_CreateDepthStencilState(dev, &dsd, &dss))) return NULL;
    if (g_ds_count < DS_CACHE_SIZE) {
        g_ds_cache[g_ds_count].key = key;
        g_ds_cache[g_ds_count].state = dss;
        g_ds_count++;
    }
    return dss;
}

/* ---- Texture cache lookup & upload --------------------------------------- */

static void decode_texture_fast(const psp_draw_state *st, uint32_t *dst_rgba, int tw, int th) {
    if (st->tex_fmt >= PSP_TPSM_565 && st->tex_fmt <= PSP_TPSM_T8 &&
        st->tex_bw > 0 && tw > 0 && th > 0) {
        const uint32_t bpp = (uint32_t)TEX_BPP[st->tex_fmt];
        const uint32_t rowb = (uint32_t)st->tex_bw * bpp / 8u;
        const size_t total = (size_t)rowb * (size_t)th;
        const uint8_t *src = (total > 0) ? (const uint8_t *)psp_mem_ptr(st->tex_addr, (uint32_t)total) : NULL;
        if (src) {
            const int swiz = st->tex_swizzle;
            const uint32_t blocks = rowb >> 4;
            if (st->tex_fmt == PSP_TPSM_T8 || st->tex_fmt == PSP_TPSM_T4) {
                uint32_t pal[256];
                const int n_pal = (st->tex_fmt == PSP_TPSM_T4) ? 16 : 256;
                if (st->clut) {
                    for (int i = 0; i < n_pal; i++) {
                        uint32_t e = (((uint32_t)i >> st->clut_shift) & (uint32_t)st->clut_mask) |
                                     ((uint32_t)st->clut_start << 4);
                        if (st->clut_fmt == 3) {
                            pal[i] = *(const uint32_t *)(st->clut + (e & 0xFFu) * 4u);
                        } else {
                            pal[i] = psp_color_expand(*(const uint16_t *)(st->clut + (e & 0x1FFu) * 2u), st->clut_fmt);
                        }
                    }
                } else {
                    memset(pal, 0, (size_t)n_pal * sizeof(uint32_t));
                }
                if (st->tex_fmt == PSP_TPSM_T8) {
                    if (!swiz) {
                        for (int y = 0; y < th; y++) {
                            const uint8_t *srow = src + (size_t)y * rowb;
                            uint32_t *drow = dst_rgba + (size_t)y * (size_t)tw;
                            for (int x = 0; x < tw; x++) drow[x] = pal[srow[x]];
                        }
                    } else {
                        for (int y = 0; y < th; y++) {
                            const uint32_t by = ((uint32_t)y >> 3) * blocks;
                            const uint32_t ly = ((uint32_t)y & 7u) * 16u;
                            uint32_t *drow = dst_rgba + (size_t)y * (size_t)tw;
                            for (int x = 0; x < tw; x += 16) {
                                const uint8_t *blk = src + (by + ((uint32_t)x >> 4)) * 128u + ly;
                                int lim = (x + 16 <= tw) ? 16 : (tw - x);
                                for (int k = 0; k < lim; k++) drow[x + k] = pal[blk[k]];
                            }
                        }
                    }
                    return;
                } else { /* PSP_TPSM_T4 */
                    if (!swiz) {
                        for (int y = 0; y < th; y++) {
                            const uint8_t *srow = src + (size_t)y * rowb;
                            uint32_t *drow = dst_rgba + (size_t)y * (size_t)tw;
                            int x = 0;
                            for (; x + 1 < tw; x += 2) {
                                uint8_t b = srow[x >> 1];
                                drow[x]     = pal[b & 0xFu];
                                drow[x + 1] = pal[b >> 4];
                            }
                            if (x < tw) drow[x] = pal[srow[x >> 1] & 0xFu];
                        }
                    } else {
                        for (int y = 0; y < th; y++) {
                            const uint32_t by = ((uint32_t)y >> 3) * blocks;
                            const uint32_t ly = ((uint32_t)y & 7u) * 16u;
                            uint32_t *drow = dst_rgba + (size_t)y * (size_t)tw;
                            for (int x = 0; x < tw; x += 32) {
                                const uint8_t *blk = src + (by + ((uint32_t)x >> 5)) * 128u + ly;
                                int lim = (x + 32 <= tw) ? 32 : (tw - x);
                                for (int k = 0; k < lim; k++) {
                                    uint8_t b = blk[k >> 1];
                                    drow[x + k] = pal[(k & 1) ? (b >> 4) : (b & 0xFu)];
                                }
                            }
                        }
                    }
                    return;
                }
            } else if (st->tex_fmt == PSP_TPSM_8888) {
                if (!swiz) {
                    for (int y = 0; y < th; y++) {
                        memcpy(dst_rgba + (size_t)y * (size_t)tw, src + (size_t)y * rowb, (size_t)tw * 4u);
                    }
                } else {
                    for (int y = 0; y < th; y++) {
                        const uint32_t by = ((uint32_t)y >> 3) * blocks;
                        const uint32_t ly = ((uint32_t)y & 7u) * 16u;
                        uint32_t *drow = dst_rgba + (size_t)y * (size_t)tw;
                        for (int x = 0; x < tw; x += 4) {
                            const uint32_t *blk = (const uint32_t *)(src + (by + ((uint32_t)x >> 2)) * 128u + ly);
                            int lim = (x + 4 <= tw) ? 4 : (tw - x);
                            for (int k = 0; k < lim; k++) drow[x + k] = blk[k];
                        }
                    }
                }
                return;
            } else { /* 565, 5551, 4444 */
                const int fmt = st->tex_fmt;
                if (!swiz) {
                    for (int y = 0; y < th; y++) {
                        const uint16_t *srow = (const uint16_t *)(src + (size_t)y * rowb);
                        uint32_t *drow = dst_rgba + (size_t)y * (size_t)tw;
                        for (int x = 0; x < tw; x++) drow[x] = psp_color_expand(srow[x], fmt);
                    }
                } else {
                    for (int y = 0; y < th; y++) {
                        const uint32_t by = ((uint32_t)y >> 3) * blocks;
                        const uint32_t ly = ((uint32_t)y & 7u) * 16u;
                        uint32_t *drow = dst_rgba + (size_t)y * (size_t)tw;
                        for (int x = 0; x < tw; x += 8) {
                            const uint16_t *blk = (const uint16_t *)(src + (by + ((uint32_t)x >> 3)) * 128u + ly);
                            int lim = (x + 8 <= tw) ? 8 : (tw - x);
                            for (int k = 0; k < lim; k++) drow[x + k] = psp_color_expand(blk[k], fmt);
                        }
                    }
                }
                return;
            }
        }
    }

    /* Fallback via shared oracle psp_tex_fetch() for DXT1/3/5, T16/T32, or unmapped ptrs */
    for (int y = 0; y < th; y++) {
        uint32_t *dst = dst_rgba + (size_t)y * (size_t)tw;
        for (int x = 0; x < tw; x++) {
            dst[x] = psp_tex_fetch(st, x, y);
        }
    }
}

static ID3D11ShaderResourceView *get_texture_srv(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                                                 const psp_draw_state *st,
                                                 float *inv_w, float *inv_h) {
    /* First check if the game is sampling from a GPU RenderTarget (RTT) */
    gpu_rt *rtt = find_rt_by_addr(st->tex_addr);
    if (rtt) {
        *inv_w = 1.0f / (float)PSP_W;
        *inv_h = 1.0f / (float)PSP_H;
        if (rtt == g_cur_rt) {
            ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)g_rtt_copy_tex, (ID3D11Resource *)rtt->tex);
            return g_rtt_copy_srv;
        }
        return rtt->srv;
    }

    const int tw = st->tex_w > 0 ? st->tex_w : 1;
    const int th = st->tex_h > 0 ? st->tex_h : 1;
    *inv_w = 1.0f / (float)tw;
    *inv_h = 1.0f / (float)th;

    const uint64_t cluth = hash_clut(st);

    /* Fast path: within the same GE Display List, RAM textures are immutable, so
     * consecutive draws using the same texture & CLUT skip content hashing. */
    if (g_last_tex_srv &&
        g_last_tex_gen == g_list_gen &&
        g_last_tex_addr == st->tex_addr &&
        g_last_tex_bw == st->tex_bw &&
        g_last_tex_w == tw && g_last_tex_h == th &&
        g_last_tex_fmt == st->tex_fmt &&
        g_last_tex_swizzle == st->tex_swizzle &&
        g_last_tex_cluth == cluth) {
        return g_last_tex_srv;
    }

    const uint64_t chash = hash_texture_content(st);
    g_tex_clock++;

    const uint32_t set = ((st->tex_addr >> 4) ^ (uint32_t)(chash ^ (chash >> 32) ^ cluth)) & (TEX_CACHE_SETS - 1);
    const int base = (int)(set * TEX_CACHE_WAYS);

    int lru_idx = base;
    uint64_t lru_time = UINT64_MAX;
    for (int i = base; i < base + TEX_CACHE_WAYS; i++) {
        tex_cache_entry *e = &g_tex_cache[i];
        if (e->tex &&
            e->addr == st->tex_addr &&
            e->bw == st->tex_bw &&
            e->w == tw && e->h == th &&
            e->fmt == st->tex_fmt &&
            e->swizzle == st->tex_swizzle &&
            e->content_hash == chash &&
            e->clut_hash == cluth) {
            e->last_used = g_tex_clock;
            g_last_tex_gen = g_list_gen;
            g_last_tex_addr = st->tex_addr;
            g_last_tex_bw = st->tex_bw;
            g_last_tex_w = tw;
            g_last_tex_h = th;
            g_last_tex_fmt = st->tex_fmt;
            g_last_tex_swizzle = st->tex_swizzle;
            g_last_tex_cluth = cluth;
            g_last_tex_srv = e->srv;
            return e->srv;
        }
        if (!e->tex) {
            lru_idx = i;
            lru_time = 0;
        } else if (e->last_used < lru_time) {
            lru_time = e->last_used;
            lru_idx = i;
        }
    }

    /* Decode texture into RGBA8 scratch buffer */
    const size_t npix = (size_t)tw * (size_t)th;
    if (npix > g_decode_cap) {
        uint32_t *nb = (uint32_t *)realloc(g_decode_buf, npix * 4u);
        if (!nb) return NULL;
        g_decode_buf = nb;
        g_decode_cap = npix;
    }

    decode_texture_fast(st, g_decode_buf, tw, th);

    const uint64_t tex_id = chash ^ (cluth * 0x9E3779B97F4A7C15ULL);
    const psp_pc_config *pcfg = psp_config_get();

    if (pcfg->dump_textures && tw >= 16 && th >= 16) {
        char dpath[256];
        snprintf(dpath, sizeof(dpath), "mods/hd_tex/dump/%016llX_%dx%d.png",
                 (unsigned long long)tex_id, tw, th);
        if (GetFileAttributesA(dpath) == INVALID_FILE_ATTRIBUTES) {
            psp_wic_save_rgba_png(dpath, g_decode_buf, tw, th);
        }
    }

    uint32_t *upload_buf = g_decode_buf;
    int upload_w = tw;
    int upload_h = th;
    uint32_t *hd_buf = NULL;
    if (pcfg->hd_textures) {
        static int s_hd_tex_checked = 0;
        static int s_hd_tex_available = 0;
        if (!s_hd_tex_checked) {
            s_hd_tex_checked = 1;
            WIN32_FIND_DATAA fd;
            HANDLE hfind = FindFirstFileA("mods\\hd_tex\\*.png", &fd);
            if (hfind != INVALID_HANDLE_VALUE) {
                s_hd_tex_available = 1;
                FindClose(hfind);
            }
        }
        if (s_hd_tex_available) {
            char hpath[256];
            snprintf(hpath, sizeof(hpath), "mods/hd_tex/%016llX.png",
                     (unsigned long long)tex_id);
            if (GetFileAttributesA(hpath) != INVALID_FILE_ATTRIBUTES) {
                int hw = 0, hh = 0;
                if (psp_wic_load_rgba_png(hpath, &hd_buf, &hw, &hh) == 0 && hd_buf) {
                    upload_buf = hd_buf;
                    upload_w = hw;
                    upload_h = hh;
                }
            }
        }
    }

    tex_cache_entry *e = &g_tex_cache[lru_idx];
    if (e->tex && (e->gpu_w != upload_w || e->gpu_h != upload_h)) {
        if (e->srv) ID3D11ShaderResourceView_Release(e->srv);
        ID3D11Texture2D_Release(e->tex);
        e->tex = NULL;
        e->srv = NULL;
    }

    if (!e->tex) {
        D3D11_TEXTURE2D_DESC td;
        ZeroMemory(&td, sizeof(td));
        td.Width = (UINT)upload_w;
        td.Height = (UINT)upload_h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA init;
        init.pSysMem = upload_buf;
        init.SysMemPitch = (UINT)(upload_w * 4);
        init.SysMemSlicePitch = 0;

        if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, &init, &e->tex))) {
            if (hd_buf) free(hd_buf);
            return NULL;
        }
        if (FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)e->tex, NULL, &e->srv))) {
            ID3D11Texture2D_Release(e->tex);
            e->tex = NULL;
            if (hd_buf) free(hd_buf);
            return NULL;
        }
    } else {
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)e->tex, 0, NULL, upload_buf, (UINT)(upload_w * 4), 0);
    }
    if (hd_buf) free(hd_buf);

    e->addr = st->tex_addr;
    e->bw = st->tex_bw;
    e->w = tw;
    e->h = th;
    e->gpu_w = upload_w;
    e->gpu_h = upload_h;
    e->fmt = st->tex_fmt;
    e->swizzle = st->tex_swizzle;
    e->content_hash = chash;
    e->clut_hash = cluth;
    e->last_used = g_tex_clock;
    g_last_tex_gen = g_list_gen;
    g_last_tex_addr = st->tex_addr;
    g_last_tex_bw = st->tex_bw;
    g_last_tex_w = tw;
    g_last_tex_h = th;
    g_last_tex_fmt = st->tex_fmt;
    g_last_tex_swizzle = st->tex_swizzle;
    g_last_tex_cluth = cluth;
    g_last_tex_srv = e->srv;
    return e->srv;
}

/* ---- Lazy D3D11 GPU resource initialization ------------------------------ */

static int ensure_gpu_init(ID3D11Device *dev) {
    if (g_ready) return 0;
    if (!dev) return -1;

    const char *env = getenv("PSP_RES_SCALE");
    if (env) {
        int s = atoi(env);
        if (s >= 1 && s <= 4) g_res_scale = s;
    }

    if (FAILED(ID3D11Device_CreateVertexShader(dev, g_ge_vs, sizeof(g_ge_vs), NULL, &g_vs))) return -1;
    if (FAILED(ID3D11Device_CreatePixelShader(dev, g_ge_ps, sizeof(g_ge_ps), NULL, &g_ps))) return -1;

    D3D11_INPUT_ELEMENT_DESC ied[4] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,   0,  0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "DEPTH",    0, DXGI_FORMAT_R32_FLOAT,      0,  8, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,   0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    if (FAILED(ID3D11Device_CreateInputLayout(dev, ied, 4, g_ge_vs, sizeof(g_ge_vs), &g_il))) return -1;

    D3D11_BUFFER_DESC cbd;
    ZeroMemory(&cbd, sizeof(cbd));
    cbd.ByteWidth = (UINT)((sizeof(ge_cb_data) + 15) & ~15u);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(dev, &cbd, NULL, &g_cb))) return -1;

    D3D11_BUFFER_DESC vbd;
    ZeroMemory(&vbd, sizeof(vbd));
    vbd.ByteWidth = (UINT)(VB_MAX_VERTS * sizeof(ge_gpu_vertex));
    vbd.Usage = D3D11_USAGE_DYNAMIC;
    vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(dev, &vbd, NULL, &g_vb))) return -1;

    D3D11_RASTERIZER_DESC rd;
    ZeroMemory(&rd, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    rd.ScissorEnable = TRUE;
    if (FAILED(ID3D11Device_CreateRasterizerState(dev, &rd, &g_rast))) return -1;

    for (int i = 0; i < 8; i++) {
        D3D11_SAMPLER_DESC sd;
        ZeroMemory(&sd, sizeof(sd));
        sd.Filter = (i & 1) ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = (i & 2) ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_WRAP;
        sd.AddressV = (i & 4) ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_WRAP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MinLOD = 0;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(ID3D11Device_CreateSamplerState(dev, &sd, &g_samplers[i]))) return -1;
    }

    g_ready = 1;
    printf("[D3D11-GPU] Hardware GE backend initialized (%dx internal scale = %dx%d).\n",
           g_res_scale, PSP_W * g_res_scale, PSP_H * g_res_scale);
    return 0;
}

/* ---- psp_render_backend methods ------------------------------------------ */

static int gpu_init(int w, int h) {
    (void)w; (void)h;
    return 0;
}

static void gpu_shutdown(void) {
    psp_d3d11_lock();
    g_batch_active = 0;
    g_vcount = 0;
    g_last_tex_srv = NULL;
    g_last_tex_gen = 0;
    release_rts_and_depth();
    for (int i = 0; i < TEX_CACHE_SIZE; i++) {
        if (g_tex_cache[i].srv) { ID3D11ShaderResourceView_Release(g_tex_cache[i].srv); g_tex_cache[i].srv = NULL; }
        if (g_tex_cache[i].tex) { ID3D11Texture2D_Release(g_tex_cache[i].tex); g_tex_cache[i].tex = NULL; }
    }
    for (int i = 0; i < g_blend_count; i++) {
        if (g_blend_cache[i].state) ID3D11BlendState_Release(g_blend_cache[i].state);
    }
    g_blend_count = 0;
    for (int i = 0; i < g_ds_count; i++) {
        if (g_ds_cache[i].state) ID3D11DepthStencilState_Release(g_ds_cache[i].state);
    }
    g_ds_count = 0;
    for (int i = 0; i < 8; i++) {
        if (g_samplers[i]) { ID3D11SamplerState_Release(g_samplers[i]); g_samplers[i] = NULL; }
    }
    if (g_rast) { ID3D11RasterizerState_Release(g_rast); g_rast = NULL; }
    if (g_vb) { ID3D11Buffer_Release(g_vb); g_vb = NULL; }
    if (g_cb) { ID3D11Buffer_Release(g_cb); g_cb = NULL; }
    if (g_il) { ID3D11InputLayout_Release(g_il); g_il = NULL; }
    if (g_ps) { ID3D11PixelShader_Release(g_ps); g_ps = NULL; }
    if (g_vs) { ID3D11VertexShader_Release(g_vs); g_vs = NULL; }
    free(g_decode_buf);
    g_decode_buf = NULL;
    g_decode_cap = 0;
    g_ready = 0;
    psp_d3d11_unlock();
}

static void gpu_set_target(uint32_t addr, uint32_t stride, int fmt) {
    g_cur_fb_addr = addr;
    g_cur_fb_stride = stride;
    g_cur_fb_fmt = fmt;
}

static inline void emit_v(float x, float y, float z, uint32_t rgba, float u, float v) {
    if (g_vcount < VB_MAX_VERTS) {
        ge_gpu_vertex *dst = &g_vbuf[g_vcount++];
        dst->x = x; dst->y = y; dst->z = z;
        dst->rgba = rgba;
        dst->u = u; dst->v = v;
    }
}

static void flush_batch_locked(ID3D11DeviceContext *ctx) {
    if (!g_batch_active || g_vcount <= 0) {
        g_batch_active = 0;
        g_vcount = 0;
        return;
    }

    gpu_rt *rt = g_batch_st.rt;
    if (!rt || !rt->rtv || !ctx) {
        g_batch_active = 0;
        g_vcount = 0;
        return;
    }

    /* Upload accumulated vertices with NO_OVERWRITE / DISCARD ring buffer */
    D3D11_MAP map_mode = D3D11_MAP_WRITE_NO_OVERWRITE;
    if (g_vb_offset + g_vcount > VB_MAX_VERTS) {
        g_vb_offset = 0;
        map_mode = D3D11_MAP_WRITE_DISCARD;
    }
    D3D11_MAPPED_SUBRESOURCE vmap;
    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)g_vb, 0, map_mode, 0, &vmap))) {
        g_batch_active = 0;
        g_vcount = 0;
        return;
    }
    memcpy((uint8_t *)vmap.pData + (size_t)g_vb_offset * sizeof(ge_gpu_vertex),
           g_vbuf, (size_t)g_vcount * sizeof(ge_gpu_vertex));
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)g_vb, 0);
    const UINT start_v = (UINT)g_vb_offset;
    const UINT draw_v = (UINT)g_vcount;
    g_vb_offset += g_vcount;
    g_vcount = 0;
    g_batch_active = 0;

    /* Update constant buffer */
    D3D11_MAPPED_SUBRESOURCE cmap;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)g_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &cmap))) {
        memcpy(cmap.pData, &g_batch_st.cb, sizeof(ge_cb_data));
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)g_cb, 0);
    }

    /* Bind RT, viewport, scissor */
    ID3D11ShaderResourceView *null_srvs[2] = { NULL, NULL };
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 2, null_srvs);
    if (g_batch_st.use_absdiff) {
        ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)g_rtt_copy_tex, (ID3D11Resource *)rt->tex);
    }
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rt->rtv, g_dsv);

    D3D11_VIEWPORT vp;
    vp.TopLeftX = 0.0f; vp.TopLeftY = 0.0f;
    vp.Width = (FLOAT)rt->w; vp.Height = (FLOAT)rt->h;
    vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(ctx, g_rast);
    ID3D11DeviceContext_RSSetScissorRects(ctx, 1, &g_batch_st.scissor);

    /* Blend & Depth-Stencil states */
    ID3D11DeviceContext_OMSetBlendState(ctx, g_batch_st.bs, g_batch_st.bf, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, g_batch_st.dss, g_batch_st.sref);

    /* Shaders, IA, texture, sampler */
    UINT stride = sizeof(ge_gpu_vertex), offset = 0;
    ID3D11DeviceContext_IASetInputLayout(ctx, g_il);
    ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &g_vb, &stride, &offset);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, g_batch_st.topo);
    ID3D11DeviceContext_VSSetShader(ctx, g_vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 1, &g_cb);
    ID3D11DeviceContext_PSSetShader(ctx, g_ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &g_cb);

    if (g_batch_st.tex_srv) {
        ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &g_batch_st.tex_srv);
        ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &g_samplers[g_batch_st.samp_idx]);
    }
    if (g_batch_st.use_absdiff) {
        ID3D11DeviceContext_PSSetShaderResources(ctx, 1, 1, &g_rtt_copy_srv);
    }

    ID3D11DeviceContext_Draw(ctx, draw_v, start_v);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 2, null_srvs);
}

static int batch_states_equal(const ge_batch_state *a, const ge_batch_state *b) {
    if (a->rt != b->rt ||
        a->tex_srv != b->tex_srv ||
        a->samp_idx != b->samp_idx ||
        a->use_absdiff != b->use_absdiff ||
        a->topo != b->topo ||
        a->bs != b->bs ||
        a->dss != b->dss ||
        a->sref != b->sref) {
        return 0;
    }
    if (a->scissor.left != b->scissor.left ||
        a->scissor.top != b->scissor.top ||
        a->scissor.right != b->scissor.right ||
        a->scissor.bottom != b->scissor.bottom) {
        return 0;
    }
    if (memcmp(a->bf, b->bf, sizeof(a->bf)) != 0) return 0;
    if (memcmp(&a->cb, &b->cb, sizeof(a->cb)) != 0) return 0;
    return 1;
}

static void gpu_draw(int prim, const psp_vertex *v, int count, const psp_draw_state *st) {
    if (!g_cur_fb_addr || !g_cur_fb_stride || count <= 0) return;

    if (g_batch_enabled < 0) {
        const char *e = getenv("PSP_NO_BATCH");
        g_batch_enabled = (e && e[0] && e[0] != '0') ? 0 : 1;
    }

    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    int max_verts = 0;
    switch (prim) {
    case PSP_PRIM_SPRITES:        max_verts = (count / 2) * 6; break;
    case PSP_PRIM_TRIANGLES:      max_verts = count; break;
    case PSP_PRIM_TRIANGLE_STRIP: max_verts = (count >= 3) ? (count - 2) * 3 : 0; break;
    case PSP_PRIM_TRIANGLE_FAN:   max_verts = (count >= 3) ? (count - 2) * 3 : 0; break;
    case PSP_PRIM_LINES:          topo = D3D11_PRIMITIVE_TOPOLOGY_LINELIST;  max_verts = count; break;
    case PSP_PRIM_LINE_STRIP:     topo = D3D11_PRIMITIVE_TOPOLOGY_LINELIST;  max_verts = (count >= 2) ? (count - 1) * 2 : 0; break;
    case PSP_PRIM_POINTS:         topo = D3D11_PRIMITIVE_TOPOLOGY_POINTLIST; max_verts = count; break;
    default: return;
    }
    if (max_verts <= 0) return;

    psp_d3d11_lock();
    ID3D11Device *dev = psp_d3d11_get_device();
    ID3D11DeviceContext *ctx = psp_d3d11_get_context();
    if (!dev || !ctx || ensure_gpu_init(dev) != 0) {
        psp_d3d11_unlock();
        return;
    }

    gpu_rt *rt = get_or_create_rt(dev, ctx, g_cur_fb_addr);
    if (!rt) {
        psp_d3d11_unlock();
        return;
    }

    D3D11_RECT sc;
    sc.left   = (LONG)(st->sc_x0 * g_res_scale);
    sc.top    = (LONG)(st->sc_y0 * g_res_scale);
    sc.right  = (LONG)((st->sc_x1 + 1) * g_res_scale);
    sc.bottom = (LONG)((st->sc_y1 + 1) * g_res_scale);
    if (sc.left < 0) sc.left = 0;
    if (sc.top < 0) sc.top = 0;
    if (sc.right > rt->w) sc.right = rt->w;
    if (sc.bottom > rt->h) sc.bottom = rt->h;
    if (sc.right <= sc.left || sc.bottom <= sc.top) {
        psp_d3d11_unlock();
        return;
    }

    /* Flush pending batch before sampling any RTT or switching RenderTarget */
    const int sampling_rtt = (!st->clear && st->tex_enable && find_rt_by_addr(st->tex_addr) != NULL) ? 1 : 0;
    if (g_batch_active && (g_batch_st.rt != rt || sampling_rtt)) {
        flush_batch_locked(ctx);
    }

    g_cur_rt = rt;
    rt->drawn_this_frame = 1;
    rt->drawn_ever = 1;

    /* Resolve texture if enabled */
    ID3D11ShaderResourceView *tex_srv = NULL;
    float inv_w = 1.0f, inv_h = 1.0f;
    if (!st->clear && st->tex_enable) {
        tex_srv = get_texture_srv(dev, ctx, st, &inv_w, &inv_h);
    }

    const int use_absdiff = (!st->clear && st->blend && st->blend_op == 5 &&
                             tex_srv != g_rtt_copy_srv && g_rtt_copy_tex && g_rtt_copy_srv) ? 1 : 0;

    ge_batch_state cur;
    ZeroMemory(&cur, sizeof(cur));
    cur.rt = rt;
    cur.tex_srv = tex_srv;
    cur.samp_idx = ((st->tex_filter_min || st->tex_filter_mag) ? 1 : 0) |
                   (st->tex_clamp_u ? 2 : 0) |
                   (st->tex_clamp_v ? 4 : 0);
    cur.use_absdiff = use_absdiff;
    cur.topo = topo;
    cur.scissor = sc;
    cur.bs = get_blend_state(dev, st, cur.bf);
    cur.dss = get_ds_state(dev, st);
    cur.sref = (st->clear && st->clear_alpha)
        ? ((v[0].rgba >> 24) & 0xFFu)
        : (UINT)(st->stest_ref & 0xFF);
    cur.cb.tex_info[0] = inv_w;
    cur.cb.tex_info[1] = inv_h;
    cur.cb.tex_info[2] = (!st->clear && st->tex_enable && tex_srv) ? 1.0f : 0.0f;
    cur.cb.tex_info[3] = st->clear ? 1.0f : 0.0f;
    cur.cb.tex_cfg[0]  = (uint32_t)st->tex_func;
    cur.cb.tex_cfg[1]  = (uint32_t)st->tex_alpha;
    cur.cb.tex_cfg[2]  = (uint32_t)st->tex_double;
    cur.cb.tex_cfg[3]  = (uint32_t)use_absdiff;
    cur.cb.tex_env[0]  = (float)(st->tex_env & 0xFFu) / 255.0f;
    cur.cb.tex_env[1]  = (float)((st->tex_env >> 8) & 0xFFu) / 255.0f;
    cur.cb.tex_env[2]  = (float)((st->tex_env >> 16) & 0xFFu) / 255.0f;
    cur.cb.tex_env[3]  = 1.0f;
    cur.cb.atest_cfg[0] = st->atest ? 1u : 0u;
    cur.cb.atest_cfg[1] = (uint32_t)st->atest_func;
    cur.cb.atest_cfg[2] = (uint32_t)(st->atest_ref & 0xFF);
    cur.cb.atest_cfg[3] = (uint32_t)(st->atest_mask & 0xFF);
    cur.cb.ctest_cfg[0] = st->ctest ? 1u : 0u;
    cur.cb.ctest_cfg[1] = (uint32_t)st->ctest_func;
    cur.cb.ctest_cfg[2] = st->ctest_ref & 0xFFFFFFu;
    cur.cb.ctest_cfg[3] = st->ctest_mask & 0xFFFFFFu;

    const int can_batch = g_batch_enabled &&
                          (topo == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) &&
                          !use_absdiff &&
                          (tex_srv != g_rtt_copy_srv);

    if (g_batch_active) {
        if (!can_batch || !batch_states_equal(&g_batch_st, &cur) || (g_vcount + max_verts > VB_MAX_VERTS)) {
            flush_batch_locked(ctx);
        }
    }
    if (!g_batch_active) {
        g_batch_st = cur;
        g_batch_active = 1;
        g_vcount = 0;
    }

    /* Assemble vertices directly into batch buffer g_vbuf */
    const int flat = !st->gouraud;
    switch (prim) {
    case PSP_PRIM_SPRITES:
        for (int i = 0; i + 1 < count; i += 2) {
            const psp_vertex *a = &v[i], *b = &v[i + 1];
            const uint32_t col = b->rgba;
            const float z = b->z;
            const float x0 = (float)a->x, y0 = (float)a->y;
            const float x1 = (float)b->x, y1 = (float)b->y;
            emit_v(x0, y0, z, col, a->u, a->v);
            emit_v(x1, y0, z, col, b->u, a->v);
            emit_v(x1, y1, z, col, b->u, b->v);
            emit_v(x0, y0, z, col, a->u, a->v);
            emit_v(x1, y1, z, col, b->u, b->v);
            emit_v(x0, y1, z, col, a->u, b->v);
        }
        break;
    case PSP_PRIM_TRIANGLES:
        for (int i = 0; i + 2 < count; i += 3) {
            const psp_vertex *a = &v[i], *b = &v[i + 1], *c = &v[i + 2];
            if (a->behind || b->behind || c->behind) continue;
            uint32_t ca = flat ? c->rgba : a->rgba;
            uint32_t cb = flat ? c->rgba : b->rgba;
            emit_v((float)a->x, (float)a->y, a->z, ca, a->u, a->v);
            emit_v((float)b->x, (float)b->y, b->z, cb, b->u, b->v);
            emit_v((float)c->x, (float)c->y, c->z, c->rgba, c->u, c->v);
        }
        break;
    case PSP_PRIM_TRIANGLE_STRIP:
        for (int i = 0; i + 2 < count; i++) {
            const psp_vertex *a = (i & 1) ? &v[i + 1] : &v[i];
            const psp_vertex *b = (i & 1) ? &v[i]     : &v[i + 1];
            const psp_vertex *c = &v[i + 2];
            if (a->behind || b->behind || c->behind) continue;
            uint32_t ca = flat ? c->rgba : a->rgba;
            uint32_t cb = flat ? c->rgba : b->rgba;
            emit_v((float)a->x, (float)a->y, a->z, ca, a->u, a->v);
            emit_v((float)b->x, (float)b->y, b->z, cb, b->u, b->v);
            emit_v((float)c->x, (float)c->y, c->z, c->rgba, c->u, c->v);
        }
        break;
    case PSP_PRIM_TRIANGLE_FAN:
        for (int i = 1; i + 1 < count; i++) {
            const psp_vertex *a = &v[0], *b = &v[i], *c = &v[i + 1];
            if (a->behind || b->behind || c->behind) continue;
            uint32_t ca = flat ? c->rgba : a->rgba;
            uint32_t cb = flat ? c->rgba : b->rgba;
            emit_v((float)a->x, (float)a->y, a->z, ca, a->u, a->v);
            emit_v((float)b->x, (float)b->y, b->z, cb, b->u, b->v);
            emit_v((float)c->x, (float)c->y, c->z, c->rgba, c->u, c->v);
        }
        break;
    case PSP_PRIM_LINES:
        for (int i = 0; i + 1 < count; i += 2) {
            const psp_vertex *a = &v[i], *b = &v[i + 1];
            uint32_t ca = flat ? b->rgba : a->rgba;
            emit_v((float)a->x + 0.5f, (float)a->y + 0.5f, a->z, ca, a->u, a->v);
            emit_v((float)b->x + 0.5f, (float)b->y + 0.5f, b->z, b->rgba, b->u, b->v);
        }
        break;
    case PSP_PRIM_LINE_STRIP:
        for (int i = 0; i + 1 < count; i++) {
            const psp_vertex *a = &v[i], *b = &v[i + 1];
            uint32_t ca = flat ? b->rgba : a->rgba;
            emit_v((float)a->x + 0.5f, (float)a->y + 0.5f, a->z, ca, a->u, a->v);
            emit_v((float)b->x + 0.5f, (float)b->y + 0.5f, b->z, b->rgba, b->u, b->v);
        }
        break;
    case PSP_PRIM_POINTS:
        for (int i = 0; i < count; i++) {
            emit_v((float)v[i].x + 0.5f, (float)v[i].y + 0.5f, v[i].z, v[i].rgba, v[i].u, v[i].v);
        }
        break;
    default:
        break;
    }

    if (!can_batch) {
        flush_batch_locked(ctx);
    }

    psp_d3d11_unlock();
}

static void gpu_finish(void) {
    psp_d3d11_lock();
    if (g_batch_active && g_vcount > 0) {
        ID3D11DeviceContext *ctx = psp_d3d11_get_context();
        if (ctx) flush_batch_locked(ctx);
    }
    g_list_gen++;
    psp_d3d11_unlock();
}

static void gpu_present(void) {
    /* Updated via psp_d3d11_gpu_on_present() from display.c */
}

/* ---- Bridge API used by display.c and window.c --------------------------- */

void psp_d3d11_gpu_on_present(uint32_t fb_addr) {
    if (psp_render_current() != &psp_render_d3d11) {
        g_front_srv = NULL;
        return;
    }
    psp_d3d11_lock();
    if (g_batch_active && g_vcount > 0) {
        ID3D11DeviceContext *ctx = psp_d3d11_get_context();
        if (ctx) flush_batch_locked(ctx);
    }
    gpu_rt *rt = find_rt_by_addr(fb_addr);
    if (rt && rt->drawn_this_frame) {
        g_front_srv = rt->srv;
        g_front_w = rt->w;
        g_front_h = rt->h;
        rt->drawn_this_frame = 0;
    } else if (rt && g_front_srv == rt->srv) {
        /* Static screen (no new GE draws yet, same front buffer): keep showing GPU RT */
    } else {
        /* CPU-written buffer (e.g. FMV or loading screen): fall back to CPU VRAM texture */
        g_front_srv = NULL;
    }
    psp_d3d11_unlock();
}

ID3D11ShaderResourceView *psp_d3d11_gpu_front_srv(int *out_w, int *out_h) {
    if (psp_render_current() != &psp_render_d3d11 || !g_front_srv) return NULL;
    if (out_w) *out_w = g_front_w;
    if (out_h) *out_h = g_front_h;
    return g_front_srv;
}

int psp_d3d11_gpu_has_front(void) {
    return (psp_render_current() == &psp_render_d3d11 && g_front_srv != NULL) ? 1 : 0;
}

int psp_d3d11_gpu_get_scale(void) {
    return g_res_scale;
}

void psp_d3d11_gpu_set_scale(int scale) {
    if (scale < 1) scale = 1;
    if (scale > 4) scale = 4;
    psp_d3d11_lock();
    if (scale != g_res_scale) {
        g_batch_active = 0;
        g_vcount = 0;
        g_last_tex_srv = NULL;
        g_last_tex_gen = 0;
        g_res_scale = scale;
        release_rts_and_depth();
        printf("[D3D11-GPU] Internal resolution scale set to %dx (%dx%d)\n",
               g_res_scale, PSP_W * g_res_scale, PSP_H * g_res_scale);
    }
    psp_d3d11_unlock();
}

const psp_render_backend psp_render_d3d11 = {
    "d3d11", gpu_init, gpu_shutdown, gpu_set_target, gpu_draw, gpu_finish, gpu_present
};

#endif /* _WIN32 */
