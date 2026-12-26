/* psprecomp — render backend selection, and the two backends that need no
 * external dependencies. See docs/RENDERER.md.
 *
 * The software backend is not a fallback. It is the reference: every other
 * backend is correct exactly insofar as it agrees with this one on the same
 * display list, and `tests/test_raster.c` pins its behaviour using synthetic
 * lists with no game data and no GPU. A GPU backend that cannot be diffed
 * against something is a backend whose bugs are indistinguishable from the
 * game's.
 *
 * Per pixel, in order: clear mode short-circuits everything; otherwise vertex
 * colour, texture function, alpha test, depth test, blend, write. Stencil,
 * fog, dithering, colour test and logic ops are not implemented.
 */

#include "psprecomp/render.h"
#include "psprecomp/mem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

/* ---- shared target state ------------------------------------------------- */

static uint32_t g_fb_addr, g_fb_stride;
static int      g_fb_fmt = 3;
static uint64_t g_pixels;
static uint64_t g_bad_texels;

uint64_t psp_render_pixels(void) { return g_pixels; }
void     psp_render_reset_pixels(void) { g_pixels = 0; g_bad_texels = 0; }
uint64_t psp_render_unsupported_texels(void) { return g_bad_texels; }

/* ---- colour helpers ------------------------------------------------------ */

#define R(c) ((c) & 0xFF)
#define G(c) (((c) >> 8) & 0xFF)
#define B(c) (((c) >> 16) & 0xFF)
#define A(c) ((c) >> 24)

static inline int div255(int v) {
    int t = v + 128;
    return (t + (t >> 8)) >> 8;
}

static inline int mul8(int a, int b) {
    return div255(a * b);
}

static inline uint32_t rgba(int r, int g, int b, int a) {
    if (!((r | g | b | a) & ~0xFF)) {
        return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
    }
    if (r > 255) r = 255; else if (r < 0) r = 0;
    if (g > 255) g = 255; else if (g < 0) g = 0;
    if (b > 255) b = 255; else if (b < 0) b = 0;
    if (a > 255) a = 255; else if (a < 0) a = 0;
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

uint32_t psp_color_expand(uint32_t px, int fmt) {
    uint32_t r, g, b, a;
    switch (fmt) {
    case 0:   /* 565 */
        r = px & 0x1F; g = (px >> 5) & 0x3F; b = (px >> 11) & 0x1F;
        return rgba((int)((r << 3) | (r >> 2)), (int)((g << 2) | (g >> 4)),
                    (int)((b << 3) | (b >> 2)), 255);
    case 1:   /* 5551 */
        r = px & 0x1F; g = (px >> 5) & 0x1F; b = (px >> 10) & 0x1F;
        return rgba((int)((r << 3) | (r >> 2)), (int)((g << 3) | (g >> 2)),
                    (int)((b << 3) | (b >> 2)), (px & 0x8000) ? 255 : 0);
    case 2:   /* 4444 */
        r = px & 0xF; g = (px >> 4) & 0xF; b = (px >> 8) & 0xF; a = (px >> 12) & 0xF;
        return rgba((int)((r << 4) | r), (int)((g << 4) | g), (int)((b << 4) | b),
                    (int)((a << 4) | a));
    default:  /* 8888 */
        return px;
    }
}

/* The inverse, for writing 16-bit framebuffers. */
static uint32_t color_pack(uint32_t c, int fmt) {
    switch (fmt) {
    case 0:  return (R(c) >> 3) | ((G(c) >> 2) << 5) | ((B(c) >> 3) << 11);
    case 1:  return (R(c) >> 3) | ((G(c) >> 3) << 5) | ((B(c) >> 3) << 10) | ((A(c) >> 7) << 15);
    case 2:  return (R(c) >> 4) | ((G(c) >> 4) << 4) | ((B(c) >> 4) << 8) | ((A(c) >> 4) << 12);
    default: return c;
    }
}

/* ---- textures ------------------------------------------------------------ */

static const int TEX_BPP[11] = { 16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8 };

/* Byte offset of texel byte column `xb` in row `y`. A swizzled texture is
 * stored as 16-byte x 8-row blocks, left to right, then top to bottom; that is
 * what makes a row of blocks one contiguous 128-byte run per block. */
static inline uint32_t tex_offset(const psp_draw_state *st, uint32_t xb, uint32_t y) {
    uint32_t rowb = (uint32_t)st->tex_bw * (uint32_t)TEX_BPP[st->tex_fmt] / 8;
    if (!st->tex_swizzle) return y * rowb + xb;
    uint32_t blocks = rowb >> 4;
    return ((y >> 3) * blocks + (xb >> 4)) * 128 + (y & 7) * 16 + (xb & 15);
}

static inline uint32_t clut_entry(const psp_draw_state *st, uint32_t idx) {
    uint32_t e = ((idx >> st->clut_shift) & (uint32_t)st->clut_mask) |
                 ((uint32_t)st->clut_start << 4);
    if (!st->clut) return 0;
    if (st->clut_fmt == 3) {
        e &= 0xFF;                              /* 256 entries in 1 KB CLUT */
        return *(const uint32_t *)(st->clut + e * 4);
    }
    e &= 0x1FF;                                 /* 512 entries in 1 KB CLUT */
    return psp_color_expand(*(const uint16_t *)(st->clut + e * 2), st->clut_fmt);
}

static inline int wrap(int c, int size, int clamp) {
    if (clamp) return c < 0 ? 0 : (c >= size ? size - 1 : c);
    return c & (size - 1);                      /* sizes are powers of two */
}

/* DXT1/3/5 (S3TC) endpoints use standard RGB565 (R in 11..15, B in 0..4),
 * opposite to PSP's native BGR565 pixel format. */
static inline uint32_t dxt_rgb565_expand(uint32_t px) {
    uint32_t r = (px >> 11) & 0x1F;
    uint32_t g = (px >> 5)  & 0x3F;
    uint32_t b = px & 0x1F;
    return rgba((int)((r << 3) | (r >> 2)), (int)((g << 2) | (g >> 4)),
                (int)((b << 3) | (b >> 2)), 255);
}

/* DXT1/3/5. The PSP lays a block out with its colour indices first -- one
 * byte per row, two bits per texel -- then the two RGB565 endpoint colours, the
 * reverse of the desktop order. DXT3 and DXT5 follow the colour half with
 * their alpha half. Blocks run left to right in rows of tex_bw / 4. */
static uint32_t dxt_texel(const psp_draw_state *st, uint32_t x, uint32_t y) {
    const uint32_t size = st->tex_fmt == PSP_TPSM_DXT1 ? 8u : 16u;
    const uint32_t blk = st->tex_addr + ((y >> 2) * ((uint32_t)st->tex_bw / 4) + (x >> 2)) * size;
    const uint32_t i = (y & 3) * 4 + (x & 3);

    const uint32_t c0 = psp_read16(blk + 4), c1 = psp_read16(blk + 6);
    const uint32_t a = dxt_rgb565_expand(c0), b = dxt_rgb565_expand(c1);
    uint32_t out;
    switch ((psp_read32(blk) >> (2 * i)) & 3) {
    case 0:  out = a; break;
    case 1:  out = b; break;
    case 2:
        out = c0 > c1 || st->tex_fmt != PSP_TPSM_DXT1
            ? rgba((2 * R(a) + R(b)) / 3, (2 * G(a) + G(b)) / 3, (2 * B(a) + B(b)) / 3, 255)
            : rgba((R(a) + R(b)) / 2, (G(a) + G(b)) / 2, (B(a) + B(b)) / 2, 255);
        break;
    default:
        out = c0 > c1 || st->tex_fmt != PSP_TPSM_DXT1
            ? rgba((R(a) + 2 * R(b)) / 3, (G(a) + 2 * G(b)) / 3, (B(a) + 2 * B(b)) / 3, 255)
            : 0;                                /* DXT1 three-colour mode: transparent */
        break;
    }
    if (st->tex_fmt == PSP_TPSM_DXT3) {
        const uint32_t al = (psp_read16(blk + 8 + (y & 3) * 2) >> ((x & 3) * 4)) & 0xF;
        out = (out & 0x00FFFFFFu) | ((al * 17) << 24);
    } else if (st->tex_fmt == PSP_TPSM_DXT5) {
        const uint64_t bits = (uint64_t)psp_read32(blk + 8) | ((uint64_t)psp_read16(blk + 12) << 32);
        const int a0 = psp_read8(blk + 14), a1 = psp_read8(blk + 15);
        const int k = (int)(bits >> (3 * i)) & 7;
        int al;
        if (k == 0) al = a0;
        else if (k == 1) al = a1;
        else if (a0 > a1) al = ((8 - k) * a0 + (k - 1) * a1) / 7;
        else if (k < 6) al = ((6 - k) * a0 + (k - 1) * a1) / 5;
        else al = k == 6 ? 0 : 255;
        out = (out & 0x00FFFFFFu) | ((uint32_t)al << 24);
    }
    return out;
}

static inline uint32_t dxt_texel_ptr(const psp_draw_state *st, const uint8_t *tex_ptr, uint32_t x, uint32_t y) {
    const uint32_t size = st->tex_fmt == PSP_TPSM_DXT1 ? 8u : 16u;
    const uint8_t *bp = tex_ptr + ((y >> 2) * ((uint32_t)st->tex_bw / 4u) + (x >> 2)) * size;
    const uint32_t i = (y & 3u) * 4u + (x & 3u);

    const uint32_t c0 = *(const uint16_t *)(bp + 4), c1 = *(const uint16_t *)(bp + 6);
    const uint32_t a = dxt_rgb565_expand(c0), b = dxt_rgb565_expand(c1);
    uint32_t out;
    switch ((*(const uint32_t *)bp >> (2u * i)) & 3u) {
    case 0:  out = a; break;
    case 1:  out = b; break;
    case 2:
        out = c0 > c1 || st->tex_fmt != PSP_TPSM_DXT1
            ? rgba((2 * R(a) + R(b)) / 3, (2 * G(a) + G(b)) / 3, (2 * B(a) + B(b)) / 3, 255)
            : rgba((R(a) + R(b)) >> 1, (G(a) + G(b)) >> 1, (B(a) + B(b)) >> 1, 255);
        break;
    default:
        out = c0 > c1 || st->tex_fmt != PSP_TPSM_DXT1
            ? rgba((R(a) + 2 * R(b)) / 3, (G(a) + 2 * G(b)) / 3, (B(a) + 2 * B(b)) / 3, 255)
            : 0;
        break;
    }
    if (st->tex_fmt == PSP_TPSM_DXT3) {
        const uint32_t al = (*(const uint16_t *)(bp + 8 + (y & 3u) * 2u) >> ((x & 3u) * 4u)) & 0xFu;
        out = (out & 0x00FFFFFFu) | ((al * 17u) << 24);
    } else if (st->tex_fmt == PSP_TPSM_DXT5) {
        const uint64_t bits = (uint64_t)(*(const uint32_t *)(bp + 8)) | ((uint64_t)(*(const uint16_t *)(bp + 12)) << 32);
        const int a0 = bp[14], a1 = bp[15];
        const int k = (int)(bits >> (3u * i)) & 7;
        int al;
        if (k == 0) al = a0;
        else if (k == 1) al = a1;
        else if (a0 > a1) al = ((8 - k) * a0 + (k - 1) * a1) / 7;
        else if (k < 6) al = ((6 - k) * a0 + (k - 1) * a1) / 5;
        else al = k == 6 ? 0 : 255;
        out = (out & 0x00FFFFFFu) | ((uint32_t)al << 24);
    }
    return out;
}

uint32_t psp_tex_fetch(const psp_draw_state *st, int x, int y) {
    if (st->tex_fmt > PSP_TPSM_DXT5 || st->tex_w <= 0 || st->tex_h <= 0 || st->tex_bw <= 0) {
        g_bad_texels++;
        return 0xFFFF00FFu;                     /* nonsense: loud magenta */
    }
    x = wrap(x, st->tex_w, st->tex_clamp_u);
    y = wrap(y, st->tex_h, st->tex_clamp_v);
    if (st->tex_fmt >= PSP_TPSM_DXT1) return dxt_texel(st, (uint32_t)x, (uint32_t)y);

    const int bpp = TEX_BPP[st->tex_fmt];
    const uint32_t at = st->tex_addr + tex_offset(st, (uint32_t)x * (uint32_t)bpp / 8, (uint32_t)y);
    switch (st->tex_fmt) {
    case PSP_TPSM_565: case PSP_TPSM_5551: case PSP_TPSM_4444:
        return psp_color_expand(psp_read16(at), st->tex_fmt);
    case PSP_TPSM_8888:
        return psp_read32(at);
    case PSP_TPSM_T4:
        return clut_entry(st, (psp_read8(at) >> ((x & 1) * 4)) & 0xF);
    case PSP_TPSM_T8:
        return clut_entry(st, psp_read8(at));
    case PSP_TPSM_T16:
        return clut_entry(st, psp_read16(at));
    default:  /* T32 */
        return clut_entry(st, psp_read32(at));
    }
}

/* The texture function combines the texel `t` with the fragment colour `c`. */
static inline uint32_t tex_combine(const psp_draw_state *st, uint32_t t, uint32_t c) {
    if (c == 0xFFFFFFFFu && st->tex_func == 0 && !st->tex_double) {
        return st->tex_alpha ? t : (t | 0xFF000000u);
    }
    int r, g, b, a;
    const int ta = st->tex_alpha;
    switch (st->tex_func) {
    case 0:   /* modulate */
        r = mul8(R(t), R(c)); g = mul8(G(t), G(c)); b = mul8(B(t), B(c));
        a = ta ? mul8(A(t), A(c)) : (int)A(c);
        break;
    case 1:   /* decal */
        if (ta) {
            int at = (int)A(t);
            int inv = 255 - at;
            r = div255(R(t) * at + R(c) * inv);
            g = div255(G(t) * at + G(c) * inv);
            b = div255(B(t) * at + B(c) * inv);
        } else { r = R(t); g = G(t); b = B(t); }
        a = (int)A(c);
        break;
    case 2: { /* blend: towards the environment colour by the texel */
        uint32_t e = st->tex_env;
        int rt = (int)R(t);
        int inv = 255 - rt;
        r = div255(R(c) * inv + R(e) * rt);
        g = div255(G(c) * inv + G(e) * rt);
        b = div255(B(c) * inv + B(e) * rt);
        a = ta ? mul8(A(t), A(c)) : (int)A(c);
        break;
    }
    case 3:   /* replace */
        r = R(t); g = G(t); b = B(t);
        a = ta ? (int)A(t) : (int)A(c);
        break;
    default:  /* 4: add */
        r = R(t) + R(c); g = G(t) + G(c); b = B(t) + B(c);
        a = ta ? mul8(A(t), A(c)) : (int)A(c);
        break;
    }
    if (st->tex_double) { r <<= 1; g <<= 1; b <<= 1; }
    return rgba(r, g, b, a);
}

static inline int alpha_pass(const psp_draw_state *st, uint32_t c) {
    int a = (int)A(c) & st->atest_mask, ref = st->atest_ref & st->atest_mask;
    switch (st->atest_func) {
    case 0:  return 0;
    case 1:  return 1;
    case 2:  return a == ref;
    case 3:  return a != ref;
    case 4:  return a < ref;
    case 5:  return a <= ref;
    case 6:  return a > ref;
    default: return a >= ref;
    }
}

static inline int color_pass(const psp_draw_state *st, uint32_t c) {
    switch (st->ctest_func) {
    case 0:  return 0;
    case 1:  return 1;
    case 2:  return (c & st->ctest_mask) == (st->ctest_ref & st->ctest_mask);
    default: return (c & st->ctest_mask) != (st->ctest_ref & st->ctest_mask);
    }
}

static inline int stencil_pass(const psp_draw_state *st, int dst_a) {
    int ref = st->stest_ref & st->stest_mask;
    int da  = dst_a & st->stest_mask;
    switch (st->stest_func) {
    case 0:  return 0;
    case 1:  return 1;
    case 2:  return ref == da;
    case 3:  return ref != da;
    case 4:  return ref < da;
    case 5:  return ref <= da;
    case 6:  return ref > da;
    default: return ref >= da;
    }
}

static inline int stencil_apply(int op, int dst_a, int ref) {
    switch (op) {
    case 0:  return dst_a;
    case 1:  return 0;
    case 2:  return ref;
    case 3:  return (~dst_a) & 0xFF;
    case 4:  return dst_a < 255 ? dst_a + 1 : 255;
    case 5:  return dst_a > 0 ? dst_a - 1 : 0;
    default: return dst_a;
    }
}

/* Blend factor for one channel. Codes 0 and 1 name the *other* colour: as a
 * source factor they are the destination colour, as a destination factor the
 * source colour. Codes 2-9 are alpha-based for both, and 10 is SFIX/DFIX. */
static inline int factor(int code, int is_src, int ch, uint32_t s, uint32_t d, uint32_t fix) {
    int other = is_src ? (int)((d >> (ch * 8)) & 0xFF) : (int)((s >> (ch * 8)) & 0xFF);
    switch (code) {
    case 0:  return other;
    case 1:  return 255 - other;
    case 2:  return (int)A(s);
    case 3:  return 255 - (int)A(s);
    case 4:  return (int)A(d);
    case 5:  return 255 - (int)A(d);
    case 6:  return 2 * (int)A(s) > 255 ? 255 : 2 * (int)A(s);
    case 7:  return 255 - 2 * (int)A(s) < 0 ? 0 : 255 - 2 * (int)A(s);
    case 8:  return 2 * (int)A(d) > 255 ? 255 : 2 * (int)A(d);
    case 9:  return 255 - 2 * (int)A(d) < 0 ? 0 : 255 - 2 * (int)A(d);
    default: return (int)((fix >> (ch * 8)) & 0xFF);
    }
}

static inline uint32_t blend(const psp_draw_state *st, uint32_t s, uint32_t d) {
    int as = (int)A(s);
    if (st->blend_op == 0 && st->blend_src == 2 && st->blend_dst == 3) {
        /* Standard alpha blending: SrcAlpha + InvSrcAlpha */
        if (as == 255) return s;
        if (as == 0)   return d & 0x00FFFFFFu;
        int inv = 255 - as;
        int r = div255(R(s) * as + R(d) * inv);
        int g = div255(G(s) * as + G(d) * inv);
        int b = div255(B(s) * as + B(d) * inv);
        return rgba(r, g, b, as);
    }
    if (st->blend_op == 0 && st->blend_src == 2 && st->blend_dst == 10 &&
        (st->blend_dfix & 0x00FFFFFFu) == 0x00FFFFFFu) {
        /* Additive alpha blending: SrcAlpha + One */
        if (as == 0) return d & 0x00FFFFFFu;
        int r = mul8(R(s), as) + (int)R(d);
        int g = mul8(G(s), as) + (int)G(d);
        int b = mul8(B(s), as) + (int)B(d);
        return rgba(r, g, b, as);
    }
    if (st->blend_op == 0 && st->blend_src == 10 && st->blend_dst == 10) {
        /* SFIX + DFIX */
        int r = mul8(R(s), R(st->blend_sfix)) + mul8(R(d), R(st->blend_dfix));
        int g = mul8(G(s), G(st->blend_sfix)) + mul8(G(d), G(st->blend_dfix));
        int b = mul8(B(s), B(st->blend_sfix)) + mul8(B(d), B(st->blend_dfix));
        return rgba(r, g, b, as);
    }

    int out[3];
    for (int ch = 0; ch < 3; ch++) {
        int sc = (int)((s >> (ch * 8)) & 0xFF), dc = (int)((d >> (ch * 8)) & 0xFF);
        int sv = mul8(sc, factor(st->blend_src, 1, ch, s, d, st->blend_sfix));
        int dv = mul8(dc, factor(st->blend_dst, 0, ch, s, d, st->blend_dfix));
        switch (st->blend_op) {
        case 0:  out[ch] = sv + dv; break;
        case 1:  out[ch] = sv - dv; break;
        case 2:  out[ch] = dv - sv; break;
        case 3:  out[ch] = sc < dc ? sc : dc; break;
        case 4:  out[ch] = sc > dc ? sc : dc; break;
        default: out[ch] = sc > dc ? sc - dc : dc - sc; break;
        }
    }
    /* ponytail: the framebuffer's alpha byte is stencil on hardware; the
     * source alpha is written instead until stencil exists. */
    return rgba(out[0], out[1], out[2], as);
}

/* ---- software backend ---------------------------------------------------- */

static uint8_t *g_fb_ptr;
static uint32_t g_fb_max_h = 272;

static inline void add_pixels(uint64_t n) {
#ifdef _WIN32
    InterlockedAdd64((volatile LONG64 *)&g_pixels, (LONG64)n);
#else
    g_pixels += n;
#endif
}

#ifdef _WIN32
static int g_sw_pool_ready = 0;
static void sw_pool_init(void);
static void sw_finish(void);
#endif

static void sw_target(uint32_t addr, uint32_t stride, int fmt) {
#ifdef _WIN32
    if (!g_sw_pool_ready) sw_pool_init();
    else if (addr != g_fb_addr || stride != g_fb_stride || fmt != g_fb_fmt) sw_finish();
#endif
    g_fb_addr = addr;
    g_fb_stride = stride;
    g_fb_fmt = fmt;
    const uint32_t bytes = (fmt == 3) ? 4u : 2u;
    const uint32_t row_bytes = stride * bytes;
    uint32_t max_h = 272;
    if (addr && row_bytes) {
        uint32_t a = addr & PSP_ADDR_MASK;
        uint32_t remain = 0;
        if (a >= PSP_VRAM_BASE && a < PSP_VRAM_BASE + PSP_VRAM_SIZE) {
            remain = (PSP_VRAM_BASE + PSP_VRAM_SIZE) - a;
        } else if (a >= PSP_RAM_BASE && a < PSP_RAM_BASE + PSP_RAM_SIZE) {
            remain = (PSP_RAM_BASE + PSP_RAM_SIZE) - a;
        }
        if (remain >= row_bytes) {
            max_h = remain / row_bytes;
            if (max_h > 1024) max_h = 1024;
        }
    }
    g_fb_max_h = max_h;
    g_fb_ptr = (addr && row_bytes && max_h) ? (uint8_t *)psp_mem_ptr(addr, max_h * row_bytes) : NULL;
}

static inline uint32_t fb_read_px(uint32_t at, uint32_t offset) {
    if (g_fb_ptr) {
        return (g_fb_fmt == 3) ? *(const uint32_t *)(g_fb_ptr + offset)
                               : psp_color_expand(*(const uint16_t *)(g_fb_ptr + offset), g_fb_fmt);
    }
    return g_fb_fmt == 3 ? psp_read32(at) : psp_color_expand(psp_read16(at), g_fb_fmt);
}

static int depth_pass(int func, int z, int d) {
    switch (func) {
    case 0:  return 0;
    case 1:  return 1;
    case 2:  return z == d;
    case 3:  return z != d;
    case 4:  return z < d;
    case 5:  return z <= d;
    case 6:  return z > d;
    default: return z >= d;
    }
}

/* One fragment through the pipeline. `c` is the interpolated vertex colour,
 * `zf` its depth. */
typedef struct {
    const uint8_t  *tex_ptr;
    uint16_t       *z_ptr;
    uint32_t        tex_rowb;
    uint32_t        tex_blocks;
    const uint32_t *clut_lut;
    int             have_clut_lut;
} sw_ctx;

static void sw_ctx_init_base(sw_ctx *ctx, const psp_draw_state *st) {
    ctx->tex_ptr = NULL;
    ctx->z_ptr = NULL;
    ctx->tex_rowb = 0;
    ctx->tex_blocks = 0;
    ctx->clut_lut = NULL;
    ctx->have_clut_lut = 0;

    if (!st->clear && st->tex_enable &&
        st->tex_fmt <= PSP_TPSM_DXT5 && st->tex_w > 0 && st->tex_h > 0 && st->tex_bw > 0) {
        uint32_t rowb = (uint32_t)st->tex_bw * (uint32_t)TEX_BPP[st->tex_fmt] / 8u;
        uint32_t max_h = (uint32_t)st->tex_h;
        if (st->tex_fmt >= PSP_TPSM_DXT1) {
            max_h = (max_h + 3u) & ~3u;
        } else if (st->tex_swizzle) {
            max_h = (max_h + 7u) & ~7u;
        }
        ctx->tex_rowb = rowb;
        ctx->tex_blocks = rowb >> 4;
        ctx->tex_ptr = (const uint8_t *)psp_mem_ptr(st->tex_addr, max_h * rowb);
    }

    if (st->zaddr && st->zbw > 0 &&
        ((st->clear && st->clear_depth) || (!st->clear && st->ztest))) {
        ctx->z_ptr = (uint16_t *)psp_mem_ptr(st->zaddr, (uint32_t)g_fb_max_h * (uint32_t)st->zbw * 2u);
    }
}

static void sw_ctx_init(sw_ctx *ctx, const psp_draw_state *st, uint32_t *local_lut, int allow_t8_lut) {
    sw_ctx_init_base(ctx, st);
    if (ctx->tex_ptr) {
        if (st->tex_fmt == PSP_TPSM_T4) {
            for (uint32_t i = 0; i < 16; i++) local_lut[i] = clut_entry(st, i);
            ctx->clut_lut = local_lut;
            ctx->have_clut_lut = 1;
        } else if (allow_t8_lut && st->tex_fmt == PSP_TPSM_T8) {
            for (uint32_t i = 0; i < 256; i++) local_lut[i] = clut_entry(st, i);
            ctx->clut_lut = local_lut;
            ctx->have_clut_lut = 1;
        }
    }
}

static inline uint32_t tex_fetch_fast(const psp_draw_state *st, const sw_ctx *ctx, int x, int y) {
    if (!ctx->tex_ptr) {
        return psp_tex_fetch(st, x, y);
    }
    x = wrap(x, st->tex_w, st->tex_clamp_u);
    y = wrap(y, st->tex_h, st->tex_clamp_v);
    if (st->tex_fmt >= PSP_TPSM_DXT1) {
        return dxt_texel_ptr(st, ctx->tex_ptr, (uint32_t)x, (uint32_t)y);
    }
    const uint32_t xb = (uint32_t)x * (uint32_t)TEX_BPP[st->tex_fmt] / 8u;
    const uint32_t off = st->tex_swizzle
        ? (((uint32_t)y >> 3) * ctx->tex_blocks + (xb >> 4)) * 128u + ((uint32_t)y & 7u) * 16u + (xb & 15u)
        : (uint32_t)y * ctx->tex_rowb + xb;
    const uint8_t *p = ctx->tex_ptr + off;
    switch (st->tex_fmt) {
    case PSP_TPSM_565: case PSP_TPSM_5551: case PSP_TPSM_4444:
        return psp_color_expand(*(const uint16_t *)p, st->tex_fmt);
    case PSP_TPSM_8888:
        return *(const uint32_t *)p;
    case PSP_TPSM_T4: {
        uint32_t idx = (*p >> ((x & 1) * 4)) & 0xF;
        return ctx->have_clut_lut ? ctx->clut_lut[idx] : clut_entry(st, idx);
    }
    case PSP_TPSM_T8: {
        uint32_t idx = *p;
        return ctx->have_clut_lut ? ctx->clut_lut[idx] : clut_entry(st, idx);
    }
    case PSP_TPSM_T16:
        return clut_entry(st, *(const uint16_t *)p);
    default:
        return clut_entry(st, *(const uint32_t *)p);
    }
}

static inline uint32_t tex_bilerp(uint32_t t00, uint32_t t10,
                                  uint32_t t01, uint32_t t11,
                                  int fx, int fy) {
    const int ix = 256 - fx, iy = 256 - fy;
    const int w00 = ix * iy;
    const int w10 = fx * iy;
    const int w01 = ix * fy;
    const int w11 = fx * fy;
    const int r = ((int)R(t00) * w00 + (int)R(t10) * w10 + (int)R(t01) * w01 + (int)R(t11) * w11 + 32768) >> 16;
    const int g = ((int)G(t00) * w00 + (int)G(t10) * w10 + (int)G(t01) * w01 + (int)G(t11) * w11 + 32768) >> 16;
    const int b = ((int)B(t00) * w00 + (int)B(t10) * w10 + (int)B(t01) * w01 + (int)B(t11) * w11 + 32768) >> 16;
    const int a = ((int)A(t00) * w00 + (int)A(t10) * w10 + (int)A(t01) * w01 + (int)A(t11) * w11 + 32768) >> 16;
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

static inline int tex_filter_override(void) {
    static int cached = -2;
    if (cached == -2) {
        const char *env = getenv("PSP_TEX_FILTER");
        if (env && strcmp(env, "nearest") == 0) cached = 0;
        else if (env && strcmp(env, "linear") == 0) cached = 1;
        else cached = -1;
    }
    return cached;
}

static inline int tex_use_linear(int game_flag) {
    int ov = tex_filter_override();
    return (ov >= 0) ? ov : game_flag;
}

static inline uint32_t tex_fetch_bilinear_f(const psp_draw_state *st, const sw_ctx *ctx, float u, float v) {
    const float uf = u - 0.5f;
    const float vf = v - 0.5f;
    int tx0 = (int)uf, ty0 = (int)vf;
    if (uf < 0.0f && (float)tx0 != uf) tx0--;
    if (vf < 0.0f && (float)ty0 != vf) ty0--;
    int fx = (int)((uf - (float)tx0) * 256.0f + 0.5f);
    int fy = (int)((vf - (float)ty0) * 256.0f + 0.5f);
    if (fx >= 256) { tx0++; fx = 0; }
    if (fy >= 256) { ty0++; fy = 0; }
    if (fx == 0 && fy == 0) {
        return tex_fetch_fast(st, ctx, tx0, ty0);
    }
    const uint32_t t00 = tex_fetch_fast(st, ctx, tx0,     ty0);
    const uint32_t t10 = tex_fetch_fast(st, ctx, tx0 + 1, ty0);
    const uint32_t t01 = tex_fetch_fast(st, ctx, tx0,     ty0 + 1);
    const uint32_t t11 = tex_fetch_fast(st, ctx, tx0 + 1, ty0 + 1);
    return tex_bilerp(t00, t10, t01, t11, fx, fy);
}

static inline uint32_t tex_fetch_bilinear_fx(const psp_draw_state *st, const sw_ctx *ctx,
                                             int32_t u_fx, int32_t v_fx) {
    const int tx0 = u_fx >> 16;
    const int ty0 = v_fx >> 16;
    const int fx = (u_fx >> 8) & 0xFF;
    const int fy = (v_fx >> 8) & 0xFF;
    if (fx == 0 && fy == 0) {
        return tex_fetch_fast(st, ctx, tx0, ty0);
    }
    const uint32_t t00 = tex_fetch_fast(st, ctx, tx0,     ty0);
    const uint32_t t10 = tex_fetch_fast(st, ctx, tx0 + 1, ty0);
    const uint32_t t01 = tex_fetch_fast(st, ctx, tx0,     ty0 + 1);
    const uint32_t t11 = tex_fetch_fast(st, ctx, tx0 + 1, ty0 + 1);
    return tex_bilerp(t00, t10, t01, t11, fx, fy);
}

static inline int fragment_spec(const psp_draw_state *st, const sw_ctx *ctx,
                                int x, int y, uint32_t c, float u, float v, float zf,
                                int has_tex, int has_atest, int has_ztest, int has_blend) {
    const uint32_t bytes = g_fb_fmt == 3 ? 4u : 2u;
    const uint32_t offset = (uint32_t)(y * (int)g_fb_stride + x) * bytes;
    const uint32_t at = g_fb_addr + offset;
    const int z = zf < 0.0f ? 0 : (zf > 65535.0f ? 65535 : (int)(zf + 0.5f));
    const uint32_t zidx = (uint32_t)(y * st->zbw + x);
    const uint32_t zat = st->zaddr + zidx * 2u;
    const int have_z = st->zaddr && st->zbw > 0;

    if (has_tex) {
        uint32_t t;
        if (tex_use_linear(st->tex_filter_min || st->tex_filter_mag)) {
            t = tex_fetch_bilinear_f(st, ctx, u, v);
        } else {
            int tx = (int)u, ty = (int)v;
            if (u < 0 && (float)tx != u) tx--;
            if (v < 0 && (float)ty != v) ty--;
            t = tex_fetch_fast(st, ctx, tx, ty);
        }
        c = tex_combine(st, t, c);
    }
    if (has_atest && !alpha_pass(st, c)) return 0;
    if (st->ctest && !color_pass(st, c)) return 0;

    uint32_t dst_px = 0;
    int have_dst = 0, new_stencil = -1;
    if (st->stest) {
        dst_px = fb_read_px(at, offset);
        have_dst = 1;
        int da = (int)A(dst_px);
        if (!stencil_pass(st, da)) {
            int na = stencil_apply(st->sop_sfail, da, st->stest_ref);
            if (na != da) {
                uint32_t sc = (dst_px & 0x00FFFFFFu) | ((uint32_t)na << 24);
                if (g_fb_ptr) {
                    if (bytes == 4) *(uint32_t *)(g_fb_ptr + offset) = sc;
                    else            *(uint16_t *)(g_fb_ptr + offset) = (uint16_t)color_pack(sc, g_fb_fmt);
                } else {
                    if (bytes == 4) psp_write32(at, sc);
                    else            psp_write16(at, (uint16_t)color_pack(sc, g_fb_fmt));
                }
            }
            return 0;
        }
    }
    if (has_ztest && have_z) {
        int dz = ctx->z_ptr ? (int)ctx->z_ptr[zidx] : psp_read16(zat);
        if (!depth_pass(st->zfunc, z, dz)) {
            if (st->stest) {
                int da = (int)A(dst_px);
                int na = stencil_apply(st->sop_zfail, da, st->stest_ref);
                if (na != da) {
                    uint32_t sc = (dst_px & 0x00FFFFFFu) | ((uint32_t)na << 24);
                    if (g_fb_ptr) {
                        if (bytes == 4) *(uint32_t *)(g_fb_ptr + offset) = sc;
                        else            *(uint16_t *)(g_fb_ptr + offset) = (uint16_t)color_pack(sc, g_fb_fmt);
                    } else {
                        if (bytes == 4) psp_write32(at, sc);
                        else            psp_write16(at, (uint16_t)color_pack(sc, g_fb_fmt));
                    }
                }
            }
            return 0;
        }
        if (st->zwrite) {
            if (ctx->z_ptr) ctx->z_ptr[zidx] = (uint16_t)z;
            else psp_write16(zat, (uint16_t)z);
        }
    }
    if (st->stest) {
        new_stencil = stencil_apply(st->sop_zpass, (int)A(dst_px), st->stest_ref);
    }
    if (has_blend) {
        if (!have_dst) dst_px = fb_read_px(at, offset);
        c = blend(st, c, dst_px);
    }
    if (new_stencil >= 0) {
        c = (c & 0x00FFFFFFu) | ((uint32_t)new_stencil << 24);
    }

    if (g_fb_ptr) {
        if (bytes == 4) *(uint32_t *)(g_fb_ptr + offset) = c;
        else            *(uint16_t *)(g_fb_ptr + offset) = (uint16_t)color_pack(c, g_fb_fmt);
    } else {
        if (bytes == 4) psp_write32(at, c);
        else            psp_write16(at, (uint16_t)color_pack(c, g_fb_fmt));
    }
    return 1;
}

static inline void fragment_fast(const psp_draw_state *st, const sw_ctx *ctx,
                                 int x, int y, uint32_t c, float u, float v, float zf) {
    if (st->clear) {
        const uint32_t bytes = g_fb_fmt == 3 ? 4u : 2u;
        const uint32_t offset = (uint32_t)(y * (int)g_fb_stride + x) * bytes;
        const uint32_t at = g_fb_addr + offset;
        const int z = zf < 0.0f ? 0 : (zf > 65535.0f ? 65535 : (int)(zf + 0.5f));
        const uint32_t zidx = (uint32_t)(y * st->zbw + x);
        const uint32_t zat = st->zaddr + zidx * 2u;
        const int have_z = st->zaddr && st->zbw > 0;
        if (st->clear_depth && have_z) {
            if (ctx->z_ptr) ctx->z_ptr[zidx] = (uint16_t)z;
            else psp_write16(zat, (uint16_t)z);
        }
        if (!st->clear_color && !st->clear_alpha) return;
        if (!st->clear_color || !st->clear_alpha) {
            uint32_t d = fb_read_px(at, offset);
            c = st->clear_color ? (c & 0x00FFFFFFu) | (d & 0xFF000000u)
                                : (d & 0x00FFFFFFu) | (c & 0xFF000000u);
        }
        if (g_fb_ptr) {
            if (bytes == 4) *(uint32_t *)(g_fb_ptr + offset) = c;
            else            *(uint16_t *)(g_fb_ptr + offset) = (uint16_t)color_pack(c, g_fb_fmt);
        } else {
            if (bytes == 4) psp_write32(at, c);
            else            psp_write16(at, (uint16_t)color_pack(c, g_fb_fmt));
        }
        g_pixels++;
        return;
    }
    if (fragment_spec(st, ctx, x, y, c, u, v, zf,
                      st->tex_enable, st->atest, st->ztest, st->blend)) {
        g_pixels++;
    }
}

static int edge(const psp_vertex *p, const psp_vertex *q, int x, int y) {
    return (q->x - p->x) * (y - p->y) - (q->y - p->y) * (x - p->x);
}

static inline void sw_tri_loop(const psp_vertex *a, const psp_vertex *b, const psp_vertex *c,
                               const psp_draw_state *st, const sw_ctx *ctx,
                               int minx, int maxx, int y_start, int y_end, int area,
                               int gouraud, int has_tex, int has_atest, int has_ztest, int has_blend) {
    const float inv = 1.0f / (float)area;
    const float h0 = 0.5f * (float)((b->x - a->x) - (b->y - a->y));
    const float h1 = 0.5f * (float)((c->x - b->x) - (c->y - b->y));
    const float h2 = 0.5f * (float)((a->x - c->x) - (a->y - c->y));

    const int dx0 = -(b->y - a->y), dy0 = (b->x - a->x);
    const int dx1 = -(c->y - b->y), dy1 = (c->x - b->x);
    const int dx2 = -(a->y - c->y), dy2 = (a->x - c->x);

    const float d_la = (float)dx1 * inv;
    const float d_lb = (float)dx2 * inv;
    const float d_lc = (float)dx0 * inv;
    const float du_dx = a->u * d_la + b->u * d_lb + c->u * d_lc;
    const float dv_dx = a->v * d_la + b->v * d_lb + c->v * d_lc;
    const float dz_dx = a->z * d_la + b->z * d_lb + c->z * d_lc;
    const float d_la_y = (float)dy1 * inv;
    const float d_lb_y = (float)dy2 * inv;
    const float d_lc_y = (float)dy0 * inv;
    const float du_dy = a->u * d_la_y + b->u * d_lb_y + c->u * d_lc_y;
    const float dv_dy = a->v * d_la_y + b->v * d_lb_y + c->v * d_lc_y;
    const int tri_is_mag = (du_dx * du_dx + dv_dx * dv_dx) < 1.0f || (du_dy * du_dy + dv_dy * dv_dy) < 1.0f;
    const int tri_linear = has_tex ? tex_use_linear(tri_is_mag ? st->tex_filter_mag : st->tex_filter_min) : 0;

    const int use_fx = (g_fb_ptr &&
                        (!has_tex || (ctx->tex_ptr && st->tex_fmt < PSP_TPSM_DXT1 &&
                                      a->u > -16384.0f && a->u < 16384.0f &&
                                      b->u > -16384.0f && b->u < 16384.0f &&
                                      c->u > -16384.0f && c->u < 16384.0f &&
                                      a->v > -16384.0f && a->v < 16384.0f &&
                                      b->v > -16384.0f && b->v < 16384.0f &&
                                      c->v > -16384.0f && c->v < 16384.0f)));
    const int32_t du_fx = use_fx ? (int32_t)(du_dx * 65536.0f) : 0;
    const int32_t dv_fx = use_fx ? (int32_t)(dv_dx * 65536.0f) : 0;
    const uint32_t bytes = g_fb_fmt == 3 ? 4u : 2u;
    const int have_z = st->zaddr && st->zbw > 0;
    const int tw = st->tex_w, th = st->tex_h;
    const int clamp_u = st->tex_clamp_u, clamp_v = st->tex_clamp_v;
    const int bpp = has_tex ? TEX_BPP[st->tex_fmt] : 0;
    const int fmt = st->tex_fmt;
    const int swz = st->tex_swizzle;
    const uint32_t blocks = ctx->tex_blocks;
    const uint32_t rowb = ctx->tex_rowb;

    int w0_row = edge(a, b, minx, y_start);
    int w1_row = edge(b, c, minx, y_start);
    int w2_row = edge(c, a, minx, y_start);
    const int tl0 = area > 0 ? ((b->y < a->y) || (b->y == a->y && b->x > a->x))
                             : ((b->y > a->y) || (b->y == a->y && b->x < a->x));
    const int tl1 = area > 0 ? ((c->y < b->y) || (c->y == b->y && c->x > b->x))
                             : ((c->y > b->y) || (c->y == b->y && c->x < b->x));
    const int tl2 = area > 0 ? ((a->y < c->y) || (a->y == c->y && a->x > c->x))
                             : ((a->y > c->y) || (a->y == c->y && a->x < c->x));
    const int lim0 = area > 0 ? (tl0 ? 0 : 1) : (tl0 ? 0 : -1);
    const int lim1 = area > 0 ? (tl1 ? 0 : 1) : (tl1 ? 0 : -1);
    const int lim2 = area > 0 ? (tl2 ? 0 : 1) : (tl2 ? 0 : -1);
    const uint32_t c_flat = c->rgba;
    uint64_t local_px = 0;

    for (int y = y_start; y <= y_end; y++) {
        int w0 = w0_row, w1 = w1_row, w2 = w2_row;
        int x = minx;
        if (area > 0) {
            while (x <= maxx && (w0 < lim0 || w1 < lim1 || w2 < lim2)) {
                w0 += dx0; w1 += dx1; w2 += dx2; x++;
            }
        } else {
            while (x <= maxx && (w0 > lim0 || w1 > lim1 || w2 > lim2)) {
                w0 += dx0; w1 += dx1; w2 += dx2; x++;
            }
        }
        if (x <= maxx) {
            float la = ((float)w1 + h1) * inv, lb = ((float)w2 + h2) * inv, lc = ((float)w0 + h0) * inv;
            float u = a->u * la + b->u * lb + c->u * lc;
            float v = a->v * la + b->v * lb + c->v * lc;
            float zf = a->z * la + b->z * lb + c->z * lc;

            if (use_fx) {
                int32_t u_fx = (int32_t)(u >= 0.0f ? (u * 65536.0f) : (u * 65536.0f - 0.999f));
                int32_t v_fx = (int32_t)(v >= 0.0f ? (v * 65536.0f) : (v * 65536.0f - 0.999f));
                if (tri_linear) {
                    u_fx -= 32768;
                    v_fx -= 32768;
                }
                int32_t r_fx = 0, g_fx = 0, b_fx = 0, a_fx = 0;
                int32_t dr_fx = 0, dg_fx = 0, db_fx = 0, da_fx = 0;
                if (gouraud) {
                    float rf = R(a->rgba) * la + R(b->rgba) * lb + R(c->rgba) * lc + 0.5f;
                    float gf = G(a->rgba) * la + G(b->rgba) * lb + G(c->rgba) * lc + 0.5f;
                    float bf = B(a->rgba) * la + B(b->rgba) * lb + B(c->rgba) * lc + 0.5f;
                    float af = A(a->rgba) * la + A(b->rgba) * lb + A(c->rgba) * lc + 0.5f;
                    r_fx = (int32_t)(rf * 65536.0f);
                    g_fx = (int32_t)(gf * 65536.0f);
                    b_fx = (int32_t)(bf * 65536.0f);
                    a_fx = (int32_t)(af * 65536.0f);
                    dr_fx = (int32_t)((R(a->rgba) * d_la + R(b->rgba) * d_lb + R(c->rgba) * d_lc) * 65536.0f);
                    dg_fx = (int32_t)((G(a->rgba) * d_la + G(b->rgba) * d_lb + G(c->rgba) * d_lc) * 65536.0f);
                    db_fx = (int32_t)((B(a->rgba) * d_la + B(b->rgba) * d_lb + B(c->rgba) * d_lc) * 65536.0f);
                    da_fx = (int32_t)((A(a->rgba) * d_la + A(b->rgba) * d_lb + A(c->rgba) * d_lc) * 65536.0f);
                }
                uint8_t *fb_row = g_fb_ptr + (uint32_t)(y * (int)g_fb_stride) * bytes;
                uint16_t *z_row = (has_ztest && have_z && ctx->z_ptr) ? (ctx->z_ptr + (uint32_t)(y * st->zbw)) : NULL;

                while (x <= maxx && (area > 0 ? (w0 >= lim0 && w1 >= lim1 && w2 >= lim2) : (w0 <= lim0 && w1 <= lim1 && w2 <= lim2))) {
                    int tx = u_fx >> 16;
                    int ty = v_fx >> 16;
                    u_fx += du_fx;
                    v_fx += dv_fx;
                    uint32_t c_in = c_flat;
                    if (gouraud) {
                        c_in = rgba(r_fx >> 16, g_fx >> 16, b_fx >> 16, a_fx >> 16);
                        r_fx += dr_fx; g_fx += dg_fx; b_fx += db_fx; a_fx += da_fx;
                    }
                    uint32_t col = c_in;
                    if (has_tex) {
                        uint32_t t;
                        if (tri_linear) {
                            t = tex_fetch_bilinear_fx(st, ctx, u_fx - du_fx, v_fx - dv_fx);
                        } else {
                            int xw = wrap(tx, tw, clamp_u);
                            int yw = wrap(ty, th, clamp_v);
                            uint32_t xb = (uint32_t)xw * (uint32_t)bpp / 8u;
                            uint32_t off = swz
                                ? (((uint32_t)yw >> 3) * blocks + (xb >> 4)) * 128u + ((uint32_t)yw & 7u) * 16u + (xb & 15u)
                                : (uint32_t)yw * rowb + xb;
                            const uint8_t *tp = ctx->tex_ptr + off;
                            switch (fmt) {
                            case PSP_TPSM_565: case PSP_TPSM_5551: case PSP_TPSM_4444:
                                t = psp_color_expand(*(const uint16_t *)tp, fmt); break;
                            case PSP_TPSM_8888:
                                t = *(const uint32_t *)tp; break;
                            case PSP_TPSM_T4: {
                                uint32_t idx = (*tp >> ((xw & 1) * 4)) & 0xF;
                                t = ctx->have_clut_lut ? ctx->clut_lut[idx] : clut_entry(st, idx);
                                break;
                            }
                            case PSP_TPSM_T8: {
                                uint32_t idx = *tp;
                                t = ctx->have_clut_lut ? ctx->clut_lut[idx] : clut_entry(st, idx);
                                break;
                            }
                            case PSP_TPSM_T16:
                                t = clut_entry(st, *(const uint16_t *)tp); break;
                            default:
                                t = clut_entry(st, *(const uint32_t *)tp); break;
                            }
                        }
                        col = tex_combine(st, t, c_in);
                    }
                    int pass = 1;
                    if (has_atest && !alpha_pass(st, col)) pass = 0;
                    if (pass && st->ctest && !color_pass(st, col)) pass = 0;
                    uint32_t xoff = (uint32_t)x * bytes;
                    uint32_t dst_px = 0;
                    int have_dst = 0, new_stencil = -1;
                    if (pass && st->stest) {
                        dst_px = (g_fb_fmt == 3) ? *(const uint32_t *)(fb_row + xoff)
                                                 : psp_color_expand(*(const uint16_t *)(fb_row + xoff), g_fb_fmt);
                        have_dst = 1;
                        int da = (int)A(dst_px);
                        if (!stencil_pass(st, da)) {
                            int na = stencil_apply(st->sop_sfail, da, st->stest_ref);
                            if (na != da) {
                                uint32_t sc = (dst_px & 0x00FFFFFFu) | ((uint32_t)na << 24);
                                if (bytes == 4) *(uint32_t *)(fb_row + xoff) = sc;
                                else            *(uint16_t *)(fb_row + xoff) = (uint16_t)color_pack(sc, g_fb_fmt);
                            }
                            pass = 0;
                        }
                    }
                    if (pass && has_ztest && have_z) {
                        int z = zf < 0.0f ? 0 : (zf > 65535.0f ? 65535 : (int)(zf + 0.5f));
                        int dz = z_row ? (int)z_row[x] : psp_read16(st->zaddr + (uint32_t)(y * st->zbw + x) * 2u);
                        if (!depth_pass(st->zfunc, z, dz)) {
                            if (st->stest) {
                                int da = (int)A(dst_px);
                                int na = stencil_apply(st->sop_zfail, da, st->stest_ref);
                                if (na != da) {
                                    uint32_t sc = (dst_px & 0x00FFFFFFu) | ((uint32_t)na << 24);
                                    if (bytes == 4) *(uint32_t *)(fb_row + xoff) = sc;
                                    else            *(uint16_t *)(fb_row + xoff) = (uint16_t)color_pack(sc, g_fb_fmt);
                                }
                            }
                            pass = 0;
                        } else if (st->zwrite) {
                            if (z_row) z_row[x] = (uint16_t)z;
                            else psp_write16(st->zaddr + (uint32_t)(y * st->zbw + x) * 2u, (uint16_t)z);
                        }
                    }
                    if (pass) {
                        if (st->stest) new_stencil = stencil_apply(st->sop_zpass, (int)A(dst_px), st->stest_ref);
                        if (has_blend) {
                            uint32_t d = have_dst ? dst_px
                                                  : ((g_fb_fmt == 3) ? *(const uint32_t *)(fb_row + xoff)
                                                                     : psp_color_expand(*(const uint16_t *)(fb_row + xoff), g_fb_fmt));
                            col = blend(st, col, d);
                        }
                        if (new_stencil >= 0) col = (col & 0x00FFFFFFu) | ((uint32_t)new_stencil << 24);
                        if (bytes == 4) *(uint32_t *)(fb_row + xoff) = col;
                        else            *(uint16_t *)(fb_row + xoff) = (uint16_t)color_pack(col, g_fb_fmt);
                        local_px++;
                    }
                    w0 += dx0; w1 += dx1; w2 += dx2;
                    zf += dz_dx;
                    x++;
                }
            } else {
                while (x <= maxx && (area > 0 ? (w0 >= lim0 && w1 >= lim1 && w2 >= lim2) : (w0 <= lim0 && w1 <= lim1 && w2 <= lim2))) {
                    uint32_t col = c_flat;
                    if (gouraud) {
                        float gla = ((float)w1 + h1) * inv, glb = ((float)w2 + h2) * inv, glc = ((float)w0 + h0) * inv;
                        col = rgba((int)(R(a->rgba) * gla + R(b->rgba) * glb + R(c->rgba) * glc + 0.5f),
                                   (int)(G(a->rgba) * gla + G(b->rgba) * glb + G(c->rgba) * glc + 0.5f),
                                   (int)(B(a->rgba) * gla + B(b->rgba) * glb + B(c->rgba) * glc + 0.5f),
                                   (int)(A(a->rgba) * gla + A(b->rgba) * glb + A(c->rgba) * glc + 0.5f));
                    }
                    local_px += (uint64_t)fragment_spec(st, ctx, x, y, col, u, v, zf,
                                                        has_tex, has_atest, has_ztest, has_blend);
                    w0 += dx0; w1 += dx1; w2 += dx2;
                    u += du_dx; v += dv_dx; zf += dz_dx;
                    x++;
                }
            }
        }
        w0_row += dy0; w1_row += dy1; w2_row += dy2;
    }
    if (local_px) add_pixels(local_px);
}

static void sw_tri_dispatch(const psp_vertex *a, const psp_vertex *b, const psp_vertex *c,
                            const psp_draw_state *st, const sw_ctx *ctx,
                            int minx, int maxx, int y_start, int y_end, int area) {
    const int g = (st->gouraud && (a->rgba != b->rgba || b->rgba != c->rgba)) ? 1 : 0;
    const int tx = st->tex_enable ? 1 : 0;
    const int at = st->atest ? 1 : 0;
    const int zt = st->ztest ? 1 : 0;
    const int bl = st->blend ? 1 : 0;
    if (!g && tx && at && !zt && bl) { sw_tri_loop(a,b,c,st,ctx,minx,maxx,y_start,y_end,area,0,1,1,0,1); return; }
    if (!g && tx && !at && !zt && bl) { sw_tri_loop(a,b,c,st,ctx,minx,maxx,y_start,y_end,area,0,1,0,0,1); return; }
    if (!g && tx && at && zt && bl) { sw_tri_loop(a,b,c,st,ctx,minx,maxx,y_start,y_end,area,0,1,1,1,1); return; }
    if (g && tx && !at && !zt && bl) { sw_tri_loop(a,b,c,st,ctx,minx,maxx,y_start,y_end,area,1,1,0,0,1); return; }
    if (g && tx && at && !zt && bl) { sw_tri_loop(a,b,c,st,ctx,minx,maxx,y_start,y_end,area,1,1,1,0,1); return; }
    sw_tri_loop(a,b,c,st,ctx,minx,maxx,y_start,y_end,area,g,tx,at,zt,bl);
}

static inline void sw_sprite_loop(const psp_vertex *a, const psp_vertex *b,
                                  const psp_draw_state *st, const sw_ctx *ctx,
                                  int clip_x0, int clip_x1, int clip_y0, int clip_y1,
                                  int has_tex, int has_atest, int has_ztest, int has_blend);

static void sw_sprite_dispatch(const psp_vertex *a, const psp_vertex *b,
                               const psp_draw_state *st, const sw_ctx *ctx,
                               int clip_x0, int clip_x1, int clip_y0, int clip_y1) {
    const int tx = st->tex_enable ? 1 : 0;
    const int at = st->atest ? 1 : 0;
    const int zt = st->ztest ? 1 : 0;
    const int bl = st->blend ? 1 : 0;
    if (tx && at && !zt && bl) { sw_sprite_loop(a,b,st,ctx,clip_x0,clip_x1,clip_y0,clip_y1,1,1,0,1); return; }
    if (tx && !at && !zt && bl) { sw_sprite_loop(a,b,st,ctx,clip_x0,clip_x1,clip_y0,clip_y1,1,0,0,1); return; }
    if (tx && !at && !zt && !bl) { sw_sprite_loop(a,b,st,ctx,clip_x0,clip_x1,clip_y0,clip_y1,1,0,0,0); return; }
    if (tx && at && zt && bl) { sw_sprite_loop(a,b,st,ctx,clip_x0,clip_x1,clip_y0,clip_y1,1,1,1,1); return; }
    sw_sprite_loop(a,b,st,ctx,clip_x0,clip_x1,clip_y0,clip_y1,tx,at,zt,bl);
}

#ifdef _WIN32
#define SW_WORKERS 5
#define SW_THREADS (SW_WORKERS + 1)
#define SW_BATCH_CMDS  4096
#define SW_BATCH_VERTS 65536
#define SW_CLUT_POOL   512
#define SW_RAW_CLUT_POOL 64
#define SW_STRIP_H     16

typedef struct {
    int prim, v_off, count;
    int16_t y0, y1;
    psp_draw_state st;
    sw_ctx ctx;
} sw_batch_item;

static sw_batch_item g_batch_cmds[SW_BATCH_CMDS];
static psp_vertex    g_batch_verts[SW_BATCH_VERTS];
static uint32_t      g_batch_clut_luts[SW_CLUT_POOL][256];
static uint8_t       g_batch_raw_cluts[SW_RAW_CLUT_POOL][1024];
static int           g_batch_n = 0;
static int           g_batch_vn = 0;
static int           g_batch_clut_n = 0;
static int           g_batch_raw_clut_n = 0;
static int           g_batch_ymin = 0x7FFFFFFF;
static int           g_batch_ymax = -1;

/* Cache key for avoiding redundant CLUT LUT rebuilds across consecutive draws */
static uint8_t       g_last_clut_bytes[1024];
static int           g_last_clut_fmt = -1, g_last_clut_shift = -1, g_last_clut_mask = -1, g_last_clut_start = -1, g_last_tex_fmt = -1;
static int           g_last_clut_idx = -1;

typedef struct {
    int mode; /* 3 = batch */
    int y_base, y_limit, num_strips;
} sw_job_t;

static sw_job_t g_sw_job;
static HANDLE g_sw_threads[SW_WORKERS];
static HANDLE g_sw_sem[SW_WORKERS];
static HANDLE g_sw_done;
static volatile LONG g_sw_rem = 0;
static volatile LONG g_sw_next_strip = 0;
static volatile int g_sw_stop = 0;

static void sw_tri_band(const psp_vertex *a, const psp_vertex *b, const psp_vertex *c,
                        const psp_draw_state *st, const sw_ctx *ctx, int band_y0, int band_y1);
static void sw_sprite_band(const psp_vertex *a, const psp_vertex *b,
                           const psp_draw_state *st, const sw_ctx *ctx, int band_y0, int band_y1);
static void sw_line_band(const psp_vertex *a, const psp_vertex *b,
                         const psp_draw_state *st, const sw_ctx *ctx, int band_y0, int band_y1);
static void sw_point_band(const psp_vertex *a,
                          const psp_draw_state *st, const sw_ctx *ctx, int band_y0, int band_y1);

static void sw_draw_range(int prim, const psp_vertex *v, int count,
                          const psp_draw_state *st, const sw_ctx *ctx,
                          int band_y0, int band_y1) {
    switch (prim) {
    case PSP_PRIM_POINTS:
        for (int i = 0; i < count; i++) sw_point_band(&v[i], st, ctx, band_y0, band_y1);
        break;
    case PSP_PRIM_LINES:
        for (int i = 0; i + 1 < count; i += 2) sw_line_band(&v[i], &v[i + 1], st, ctx, band_y0, band_y1);
        break;
    case PSP_PRIM_LINE_STRIP:
        for (int i = 0; i + 1 < count; i++) sw_line_band(&v[i], &v[i + 1], st, ctx, band_y0, band_y1);
        break;
    case PSP_PRIM_SPRITES:
        for (int i = 0; i + 1 < count; i += 2) sw_sprite_band(&v[i], &v[i + 1], st, ctx, band_y0, band_y1);
        break;
    case PSP_PRIM_TRIANGLES:
        for (int i = 0; i + 2 < count; i += 3) sw_tri_band(&v[i], &v[i + 1], &v[i + 2], st, ctx, band_y0, band_y1);
        break;
    case PSP_PRIM_TRIANGLE_STRIP:
        for (int i = 0; i + 2 < count; i++) {
            if (i & 1) sw_tri_band(&v[i + 1], &v[i], &v[i + 2], st, ctx, band_y0, band_y1);
            else       sw_tri_band(&v[i], &v[i + 1], &v[i + 2], st, ctx, band_y0, band_y1);
        }
        break;
    case PSP_PRIM_TRIANGLE_FAN:
        for (int i = 1; i + 1 < count; i++) sw_tri_band(&v[0], &v[i], &v[i + 1], st, ctx, band_y0, band_y1);
        break;
    default:
        break;
    }
}

static void sw_exec_band(int id) {
    (void)id;
    const sw_job_t *j = &g_sw_job;
    for (;;) {
        LONG s = InterlockedIncrement(&g_sw_next_strip) - 1;
        if (s >= j->num_strips) break;
        int by0 = j->y_base + (int)s * SW_STRIP_H;
        int by1 = by0 + SW_STRIP_H - 1;
        if (by1 > j->y_limit) by1 = j->y_limit;
        for (int idx = 0; idx < g_batch_n; idx++) {
            const sw_batch_item *it = &g_batch_cmds[idx];
            if (by1 < it->y0 || by0 > it->y1) continue;
            sw_draw_range(it->prim, &g_batch_verts[it->v_off], it->count, &it->st, &it->ctx, by0, by1);
        }
    }
}

static void sw_finish(void) {
    if (!g_batch_n) return;
    int ymin = g_batch_ymin < 0 ? 0 : g_batch_ymin;
    int ymax = g_batch_ymax >= (int)g_fb_max_h ? (int)g_fb_max_h - 1 : g_batch_ymax;
    if (ymin <= ymax) {
        int h = ymax - ymin + 1;
        int strips = (h + SW_STRIP_H - 1) / SW_STRIP_H;
        if (g_sw_pool_ready && strips >= 2 && g_batch_n >= 4) {
            g_sw_job.mode = 3;
            g_sw_job.y_base = ymin;
            g_sw_job.y_limit = ymax;
            g_sw_job.num_strips = strips;
            g_sw_next_strip = 0;
            g_sw_rem = SW_WORKERS;
            for (int i = 0; i < SW_WORKERS; i++) ReleaseSemaphore(g_sw_sem[i], 1, NULL);
            sw_exec_band(0);
            WaitForSingleObject(g_sw_done, INFINITE);
        } else {
            for (int idx = 0; idx < g_batch_n; idx++) {
                const sw_batch_item *it = &g_batch_cmds[idx];
                sw_draw_range(it->prim, &g_batch_verts[it->v_off], it->count, &it->st, &it->ctx, ymin, ymax);
            }
        }
    }
    g_batch_n = 0;
    g_batch_vn = 0;
    g_batch_clut_n = 0;
    g_batch_raw_clut_n = 0;
    g_last_clut_idx = -1;
    g_batch_ymin = 0x7FFFFFFF;
    g_batch_ymax = -1;
}

static DWORD WINAPI sw_worker_proc(LPVOID arg) {
    int id = (int)(intptr_t)arg;
    while (!g_sw_stop) {
        if (WaitForSingleObject(g_sw_sem[id - 1], 100) != WAIT_OBJECT_0) continue;
        if (g_sw_stop) break;
        sw_exec_band(id);
        if (InterlockedDecrement(&g_sw_rem) == 0) SetEvent(g_sw_done);
    }
    return 0;
}

static void sw_pool_init(void) {
    if (g_sw_pool_ready) return;
    g_sw_stop = 0;
    g_sw_done = CreateEventA(NULL, FALSE, FALSE, NULL);
    for (int i = 0; i < SW_WORKERS; i++) {
        g_sw_sem[i] = CreateSemaphoreA(NULL, 0, 1, NULL);
        g_sw_threads[i] = CreateThread(NULL, 0, sw_worker_proc, (LPVOID)(intptr_t)(i + 1), 0, NULL);
    }
    g_sw_pool_ready = 1;
}

static int sw_init(int w, int h) { (void)w; (void)h; sw_pool_init(); return 0; }

static void sw_shutdown(void) {
    if (!g_sw_pool_ready) return;
    g_sw_stop = 1;
    for (int i = 0; i < SW_WORKERS; i++) {
        if (g_sw_sem[i]) ReleaseSemaphore(g_sw_sem[i], 1, NULL);
    }
    WaitForMultipleObjects(SW_WORKERS, g_sw_threads, TRUE, 1000);
    for (int i = 0; i < SW_WORKERS; i++) {
        if (g_sw_threads[i]) CloseHandle(g_sw_threads[i]);
        if (g_sw_sem[i]) CloseHandle(g_sw_sem[i]);
    }
    if (g_sw_done) CloseHandle(g_sw_done);
    g_sw_pool_ready = 0;
}
#else
static int sw_init(int w, int h) { (void)w; (void)h; return 0; }
static void sw_shutdown(void) { }
#endif

static void sw_tri_band(const psp_vertex *a, const psp_vertex *b, const psp_vertex *c,
                        const psp_draw_state *st, const sw_ctx *ctx, int band_y0, int band_y1) {
    int minx = a->x < b->x ? (a->x < c->x ? a->x : c->x) : (b->x < c->x ? b->x : c->x);
    int maxx = a->x > b->x ? (a->x > c->x ? a->x : c->x) : (b->x > c->x ? b->x : c->x);
    int miny = a->y < b->y ? (a->y < c->y ? a->y : c->y) : (b->y < c->y ? b->y : c->y);
    int maxy = a->y > b->y ? (a->y > c->y ? a->y : c->y) : (b->y > c->y ? b->y : c->y);

    if (a->behind || b->behind || c->behind) return;
    if (minx < 0) minx = 0;
    if (miny < band_y0) miny = band_y0;
    if (maxx >= (int)g_fb_stride) maxx = (int)g_fb_stride - 1;
    if (maxy > band_y1) maxy = band_y1;
    if (minx < st->sc_x0) minx = st->sc_x0;
    if (miny < st->sc_y0) miny = st->sc_y0;
    if (maxx > st->sc_x1) maxx = st->sc_x1;
    if (maxy > st->sc_y1) maxy = st->sc_y1;
    if (minx > maxx || miny > maxy) return;

    const int area = edge(a, b, c->x, c->y);
    if (area == 0) return;

    if (!st->clear) {
        sw_tri_dispatch(a, b, c, st, ctx, minx, maxx, miny, maxy, area);
        return;
    }

    const float inv = 1.0f / (float)area;
    const float h0 = 0.5f * (float)((b->x - a->x) - (b->y - a->y));
    const float h1 = 0.5f * (float)((c->x - b->x) - (c->y - b->y));
    const float h2 = 0.5f * (float)((a->x - c->x) - (a->y - c->y));
    const int dx0 = -(b->y - a->y), dy0 = (b->x - a->x);
    const int dx1 = -(c->y - b->y), dy1 = (c->x - b->x);
    const int dx2 = -(a->y - c->y), dy2 = (a->x - c->x);
    int w0_row = edge(a, b, minx, miny);
    int w1_row = edge(b, c, minx, miny);
    int w2_row = edge(c, a, minx, miny);
    for (int y = miny; y <= maxy; y++) {
        int w0 = w0_row, w1 = w1_row, w2 = w2_row;
        for (int x = minx; x <= maxx; x++) {
            if ((w0 >= 0 && w1 >= 0 && w2 >= 0) || (w0 <= 0 && w1 <= 0 && w2 <= 0)) {
                float la = ((float)w1 + h1) * inv, lb = ((float)w2 + h2) * inv, lc = ((float)w0 + h0) * inv;
                fragment_fast(st, ctx, x, y, c->rgba,
                              a->u * la + b->u * lb + c->u * lc,
                              a->v * la + b->v * lb + c->v * lc,
                              a->z * la + b->z * lb + c->z * lc);
            }
            w0 += dx0; w1 += dx1; w2 += dx2;
        }
        w0_row += dy0; w1_row += dy1; w2_row += dy2;
    }
}

static void sw_tri(const psp_vertex *a, const psp_vertex *b, const psp_vertex *c,
                   const psp_draw_state *st, const sw_ctx *ctx) {
    int minx = a->x < b->x ? (a->x < c->x ? a->x : c->x) : (b->x < c->x ? b->x : c->x);
    int maxx = a->x > b->x ? (a->x > c->x ? a->x : c->x) : (b->x > c->x ? b->x : c->x);
    int miny = a->y < b->y ? (a->y < c->y ? a->y : c->y) : (b->y < c->y ? b->y : c->y);
    int maxy = a->y > b->y ? (a->y > c->y ? a->y : c->y) : (b->y > c->y ? b->y : c->y);

    if (a->behind || b->behind || c->behind) return;
    if (minx < 0) minx = 0;
    if (miny < 0) miny = 0;
    if (maxx >= (int)g_fb_stride) maxx = (int)g_fb_stride - 1;
    if (maxy >= (int)g_fb_max_h)  maxy = (int)g_fb_max_h - 1;
    if (minx < st->sc_x0) minx = st->sc_x0;
    if (miny < st->sc_y0) miny = st->sc_y0;
    if (maxx > st->sc_x1) maxx = st->sc_x1;
    if (maxy > st->sc_y1) maxy = st->sc_y1;
    if (minx > maxx || miny > maxy) return;

    const int area = edge(a, b, c->x, c->y);
    if (area == 0) return;

    if (!st->clear) {
        sw_tri_dispatch(a, b, c, st, ctx, minx, maxx, miny, maxy, area);
        return;
    }

    const float inv = 1.0f / (float)area;
    const float h0 = 0.5f * (float)((b->x - a->x) - (b->y - a->y));
    const float h1 = 0.5f * (float)((c->x - b->x) - (c->y - b->y));
    const float h2 = 0.5f * (float)((a->x - c->x) - (a->y - c->y));
    const int dx0 = -(b->y - a->y), dy0 = (b->x - a->x);
    const int dx1 = -(c->y - b->y), dy1 = (c->x - b->x);
    const int dx2 = -(a->y - c->y), dy2 = (a->x - c->x);
    int w0_row = edge(a, b, minx, miny);
    int w1_row = edge(b, c, minx, miny);
    int w2_row = edge(c, a, minx, miny);
    for (int y = miny; y <= maxy; y++) {
        int w0 = w0_row, w1 = w1_row, w2 = w2_row;
        for (int x = minx; x <= maxx; x++) {
            if ((w0 >= 0 && w1 >= 0 && w2 >= 0) || (w0 <= 0 && w1 <= 0 && w2 <= 0)) {
                float la = ((float)w1 + h1) * inv, lb = ((float)w2 + h2) * inv, lc = ((float)w0 + h0) * inv;
                fragment_fast(st, ctx, x, y, c->rgba,
                              a->u * la + b->u * lb + c->u * lc,
                              a->v * la + b->v * lb + c->v * lc,
                              a->z * la + b->z * lb + c->z * lc);
            }
            w0 += dx0; w1 += dx1; w2 += dx2;
        }
        w0_row += dy0; w1_row += dy1; w2_row += dy2;
    }
}

static inline void sw_sprite_loop(const psp_vertex *a, const psp_vertex *b,
                                  const psp_draw_state *st, const sw_ctx *ctx,
                                  int clip_x0, int clip_x1, int clip_y0, int clip_y1,
                                  int has_tex, int has_atest, int has_ztest, int has_blend) {
    const float du = (b->u - a->u) / (float)(b->x - a->x);
    const float dv = (b->v - a->v) / (float)(b->y - a->y);
    const int fast_tex = (has_tex && ctx->tex_ptr && st->tex_fmt < PSP_TPSM_DXT1);
    const int use_fx = (a->u > -16384.0f && a->u < 16384.0f && b->u > -16384.0f && b->u < 16384.0f);
    const float u0_f = a->u + ((float)(clip_x0 - a->x) + 0.5f) * du;
    const int32_t u0_fx = use_fx ? (int32_t)(u0_f >= 0.0f ? (u0_f * 65536.0f) : (u0_f * 65536.0f - 0.999f)) : 0;
    const int32_t du_fx = use_fx ? (int32_t)(du * 65536.0f) : 0;

    if (fast_tex && g_fb_ptr && use_fx) {
        const int sprite_is_mag = (du > -1.0f && du < 1.0f) || (dv > -1.0f && dv < 1.0f);
        const int sprite_linear = tex_use_linear(sprite_is_mag ? st->tex_filter_mag : st->tex_filter_min);
        const uint32_t bytes = g_fb_fmt == 3 ? 4u : 2u;
        const int have_z = st->zaddr && st->zbw > 0;
        const int z = b->z < 0.0f ? 0 : (b->z > 65535.0f ? 65535 : (int)(b->z + 0.5f));
        const int bpp = TEX_BPP[st->tex_fmt];
        const int tw = st->tex_w, th = st->tex_h;
        const int clamp_u = st->tex_clamp_u, clamp_v = st->tex_clamp_v;
        const int fmt = st->tex_fmt;
        const int swz = st->tex_swizzle;
        const uint32_t blocks = ctx->tex_blocks;
        const uint32_t rowb = ctx->tex_rowb;
        const uint32_t c_vert = b->rgba;
        uint64_t local_px = 0;

        for (int y = clip_y0; y < clip_y1; y++) {
            float vf = a->v + ((float)(y - a->y) + 0.5f) * dv;
            if (sprite_linear) {
                vf -= 0.5f;
            }
            int ty = (int)vf;
            if (vf < 0.0f && (float)ty != vf) ty--;
            int fy = 0;
            if (sprite_linear) {
                fy = (int)((vf - (float)ty) * 256.0f + 0.5f);
                if (fy >= 256) { ty++; fy = 0; }
            }
            int yw = wrap(ty, th, clamp_v);
            const uint8_t *tex_row = ctx->tex_ptr + (swz
                ? (((uint32_t)yw >> 3) * blocks * 128u + ((uint32_t)yw & 7u) * 16u)
                : ((uint32_t)yw * rowb));
            uint8_t *fb_row = g_fb_ptr + (uint32_t)(y * (int)g_fb_stride) * bytes;
            uint16_t *z_row = (has_ztest && have_z && ctx->z_ptr) ? (ctx->z_ptr + (uint32_t)(y * st->zbw)) : NULL;
            int32_t u_fx = sprite_linear ? (u0_fx - 32768) : u0_fx;

            for (int x = clip_x0; x < clip_x1; x++) {
                uint32_t t;
                if (sprite_linear) {
                    const int tx0 = u_fx >> 16;
                    const int fx = (u_fx >> 8) & 0xFF;
                    u_fx += du_fx;
                    if (fx == 0 && fy == 0) {
                        t = tex_fetch_fast(st, ctx, tx0, ty);
                    } else {
                        const uint32_t t00 = tex_fetch_fast(st, ctx, tx0,     ty);
                        const uint32_t t10 = tex_fetch_fast(st, ctx, tx0 + 1, ty);
                        const uint32_t t01 = tex_fetch_fast(st, ctx, tx0,     ty + 1);
                        const uint32_t t11 = tex_fetch_fast(st, ctx, tx0 + 1, ty + 1);
                        t = tex_bilerp(t00, t10, t01, t11, fx, fy);
                    }
                } else {
                    int tx = u_fx >> 16;
                    u_fx += du_fx;
                    int xw = wrap(tx, tw, clamp_u);
                    uint32_t xb = (uint32_t)xw * (uint32_t)bpp / 8u;
                    const uint8_t *tp = tex_row + (swz ? ((xb >> 4) * 128u + (xb & 15u)) : xb);
                    switch (fmt) {
                    case PSP_TPSM_565: case PSP_TPSM_5551: case PSP_TPSM_4444:
                        t = psp_color_expand(*(const uint16_t *)tp, fmt); break;
                    case PSP_TPSM_8888:
                        t = *(const uint32_t *)tp; break;
                    case PSP_TPSM_T4: {
                        uint32_t idx = (*tp >> ((xw & 1) * 4)) & 0xF;
                        t = ctx->have_clut_lut ? ctx->clut_lut[idx] : clut_entry(st, idx);
                        break;
                    }
                    case PSP_TPSM_T8: {
                        uint32_t idx = *tp;
                        t = ctx->have_clut_lut ? ctx->clut_lut[idx] : clut_entry(st, idx);
                        break;
                    }
                    case PSP_TPSM_T16:
                        t = clut_entry(st, *(const uint16_t *)tp); break;
                    default:
                        t = clut_entry(st, *(const uint32_t *)tp); break;
                    }
                }
                uint32_t c = tex_combine(st, t, c_vert);
                if (has_atest && !alpha_pass(st, c)) continue;
                if (st->ctest && !color_pass(st, c)) continue;
                uint32_t xoff = (uint32_t)x * bytes;
                uint32_t dst_px = 0;
                int have_dst = 0, new_stencil = -1;
                if (st->stest) {
                    dst_px = (g_fb_fmt == 3) ? *(const uint32_t *)(fb_row + xoff)
                                             : psp_color_expand(*(const uint16_t *)(fb_row + xoff), g_fb_fmt);
                    have_dst = 1;
                    int da = (int)A(dst_px);
                    if (!stencil_pass(st, da)) {
                        int na = stencil_apply(st->sop_sfail, da, st->stest_ref);
                        if (na != da) {
                            uint32_t sc = (dst_px & 0x00FFFFFFu) | ((uint32_t)na << 24);
                            if (bytes == 4) *(uint32_t *)(fb_row + xoff) = sc;
                            else            *(uint16_t *)(fb_row + xoff) = (uint16_t)color_pack(sc, g_fb_fmt);
                        }
                        continue;
                    }
                }
                if (has_ztest && have_z) {
                    int dz = z_row ? (int)z_row[x] : psp_read16(st->zaddr + (uint32_t)(y * st->zbw + x) * 2u);
                    if (!depth_pass(st->zfunc, z, dz)) {
                        if (st->stest) {
                            int da = (int)A(dst_px);
                            int na = stencil_apply(st->sop_zfail, da, st->stest_ref);
                            if (na != da) {
                                uint32_t sc = (dst_px & 0x00FFFFFFu) | ((uint32_t)na << 24);
                                if (bytes == 4) *(uint32_t *)(fb_row + xoff) = sc;
                                else            *(uint16_t *)(fb_row + xoff) = (uint16_t)color_pack(sc, g_fb_fmt);
                            }
                        }
                        continue;
                    }
                    if (st->zwrite) {
                        if (z_row) z_row[x] = (uint16_t)z;
                        else psp_write16(st->zaddr + (uint32_t)(y * st->zbw + x) * 2u, (uint16_t)z);
                    }
                }
                if (st->stest) new_stencil = stencil_apply(st->sop_zpass, (int)A(dst_px), st->stest_ref);
                if (has_blend) {
                    uint32_t d = have_dst ? dst_px
                                          : ((g_fb_fmt == 3) ? *(const uint32_t *)(fb_row + xoff)
                                                             : psp_color_expand(*(const uint16_t *)(fb_row + xoff), g_fb_fmt));
                    c = blend(st, c, d);
                }
                if (new_stencil >= 0) c = (c & 0x00FFFFFFu) | ((uint32_t)new_stencil << 24);
                if (bytes == 4) *(uint32_t *)(fb_row + xoff) = c;
                else            *(uint16_t *)(fb_row + xoff) = (uint16_t)color_pack(c, g_fb_fmt);
                local_px++;
            }
        }
        if (local_px) add_pixels(local_px);
        return;
    }

    uint64_t local_px = 0;
    for (int y = clip_y0; y < clip_y1; y++) {
        float v = a->v + ((float)(y - a->y) + 0.5f) * dv;
        for (int x = clip_x0; x < clip_x1; x++) {
            float u = a->u + ((float)(x - a->x) + 0.5f) * du;
            local_px += (uint64_t)fragment_spec(st, ctx, x, y, b->rgba, u, v, b->z,
                                                has_tex, has_atest, has_ztest, has_blend);
        }
    }
    if (local_px) add_pixels(local_px);
}

static void sw_sprite_band(const psp_vertex *a, const psp_vertex *b,
                           const psp_draw_state *st, const sw_ctx *ctx, int band_y0, int band_y1) {
    int x0 = a->x < b->x ? a->x : b->x, x1 = a->x > b->x ? a->x : b->x;
    int y0 = a->y < b->y ? a->y : b->y, y1 = a->y > b->y ? a->y : b->y;
    if (x0 == x1 || y0 == y1) return;

    int min_x = 0 > st->sc_x0 ? 0 : st->sc_x0;
    int max_x = (int)g_fb_stride < (st->sc_x1 + 1) ? (int)g_fb_stride : (st->sc_x1 + 1);
    int min_y = band_y0 > st->sc_y0 ? band_y0 : st->sc_y0;
    int max_y = (band_y1 + 1) < (st->sc_y1 + 1) ? (band_y1 + 1) : (st->sc_y1 + 1);

    int clip_x0 = x0 < min_x ? min_x : x0;
    int clip_x1 = x1 > max_x ? max_x : x1;
    int clip_y0 = y0 < min_y ? min_y : y0;
    int clip_y1 = y1 > max_y ? max_y : y1;
    if (clip_x0 >= clip_x1 || clip_y0 >= clip_y1) return;

    if (!st->clear) {
        sw_sprite_dispatch(a, b, st, ctx, clip_x0, clip_x1, clip_y0, clip_y1);
        return;
    }

    const float du = (b->u - a->u) / (float)(b->x - a->x);
    const float dv = (b->v - a->v) / (float)(b->y - a->y);
    for (int y = clip_y0; y < clip_y1; y++) {
        float v = a->v + ((float)(y - a->y) + 0.5f) * dv;
        for (int x = clip_x0; x < clip_x1; x++) {
            float u = a->u + ((float)(x - a->x) + 0.5f) * du;
            fragment_fast(st, ctx, x, y, b->rgba, u, v, b->z);
        }
    }
}

static void sw_sprite(const psp_vertex *a, const psp_vertex *b,
                      const psp_draw_state *st, const sw_ctx *ctx) {
    int x0 = a->x < b->x ? a->x : b->x, x1 = a->x > b->x ? a->x : b->x;
    int y0 = a->y < b->y ? a->y : b->y, y1 = a->y > b->y ? a->y : b->y;
    if (x0 == x1 || y0 == y1) return;

    int min_x = 0 > st->sc_x0 ? 0 : st->sc_x0;
    int max_x = (int)g_fb_stride < (st->sc_x1 + 1) ? (int)g_fb_stride : (st->sc_x1 + 1);
    int min_y = 0 > st->sc_y0 ? 0 : st->sc_y0;
    int max_y = (int)g_fb_max_h < (st->sc_y1 + 1) ? (int)g_fb_max_h : (st->sc_y1 + 1);

    int clip_x0 = x0 < min_x ? min_x : x0;
    int clip_x1 = x1 > max_x ? max_x : x1;
    int clip_y0 = y0 < min_y ? min_y : y0;
    int clip_y1 = y1 > max_y ? max_y : y1;
    if (clip_x0 >= clip_x1 || clip_y0 >= clip_y1) return;

    if (!st->clear) {
        sw_sprite_dispatch(a, b, st, ctx, clip_x0, clip_x1, clip_y0, clip_y1);
        return;
    }

    const float du = (b->u - a->u) / (float)(b->x - a->x);
    const float dv = (b->v - a->v) / (float)(b->y - a->y);
    for (int y = clip_y0; y < clip_y1; y++) {
        float v = a->v + ((float)(y - a->y) + 0.5f) * dv;
        for (int x = clip_x0; x < clip_x1; x++) {
            float u = a->u + ((float)(x - a->x) + 0.5f) * du;
            fragment_fast(st, ctx, x, y, b->rgba, u, v, b->z);
        }
    }
}

static void sw_point_band(const psp_vertex *a,
                          const psp_draw_state *st, const sw_ctx *ctx, int band_y0, int band_y1) {
    if (a->behind) return;
    int clip_x0 = 0 > st->sc_x0 ? 0 : st->sc_x0;
    int clip_x1 = ((int)g_fb_stride - 1) < st->sc_x1 ? ((int)g_fb_stride - 1) : st->sc_x1;
    int clip_y0 = band_y0 > st->sc_y0 ? band_y0 : st->sc_y0;
    int clip_y1 = band_y1 < st->sc_y1 ? band_y1 : st->sc_y1;
    if (a->x < clip_x0 || a->x > clip_x1 || a->y < clip_y0 || a->y > clip_y1) return;

    if (st->clear) {
        fragment_fast(st, ctx, a->x, a->y, a->rgba, a->u, a->v, a->z);
    } else if (fragment_spec(st, ctx, a->x, a->y, a->rgba, a->u, a->v, a->z,
                             st->tex_enable, st->atest, st->ztest, st->blend)) {
        add_pixels(1);
    }
}

static void sw_line_band(const psp_vertex *a, const psp_vertex *b,
                         const psp_draw_state *st, const sw_ctx *ctx, int band_y0, int band_y1) {
    if (a->behind || b->behind) return;

    int clip_x0 = 0 > st->sc_x0 ? 0 : st->sc_x0;
    int clip_x1 = ((int)g_fb_stride - 1) < st->sc_x1 ? ((int)g_fb_stride - 1) : st->sc_x1;
    int clip_y0 = band_y0 > st->sc_y0 ? band_y0 : st->sc_y0;
    int clip_y1 = band_y1 < st->sc_y1 ? band_y1 : st->sc_y1;
    if (clip_x0 > clip_x1 || clip_y0 > clip_y1) return;

    int x0 = a->x, y0 = a->y;
    int x1 = b->x, y1 = b->y;
    int minx = x0 < x1 ? x0 : x1, maxx = x0 > x1 ? x0 : x1;
    int miny = y0 < y1 ? y0 : y1, maxy = y0 > y1 ? y0 : y1;
    if (maxx < clip_x0 || minx > clip_x1 || maxy < clip_y0 || miny > clip_y1) return;

    int dx = x1 - x0; if (dx < 0) dx = -dx;
    int dy = y1 - y0; if (dy < 0) dy = -dy;
    int sx = x0 < x1 ? 1 : -1;
    int sy = y0 < y1 ? 1 : -1;
    int err = dx - dy;
    int steps = dx > dy ? dx : dy;
    int gouraud = (st->gouraud && a->rgba != b->rgba) ? 1 : 0;
    uint64_t local_px = 0;

    for (int step = 0; ; step++) {
        if (x0 >= clip_x0 && x0 <= clip_x1 && y0 >= clip_y0 && y0 <= clip_y1) {
            float t = steps > 0 ? (float)step / (float)steps : 1.0f;
            float u = a->u + (b->u - a->u) * t;
            float v = a->v + (b->v - a->v) * t;
            float z = a->z + (b->z - a->z) * t;
            uint32_t col = b->rgba;
            if (gouraud) {
                col = rgba((int)(R(a->rgba) + (float)((int)R(b->rgba) - (int)R(a->rgba)) * t + 0.5f),
                           (int)(G(a->rgba) + (float)((int)G(b->rgba) - (int)G(a->rgba)) * t + 0.5f),
                           (int)(B(a->rgba) + (float)((int)B(b->rgba) - (int)B(a->rgba)) * t + 0.5f),
                           (int)(A(a->rgba) + (float)((int)A(b->rgba) - (int)A(a->rgba)) * t + 0.5f));
            }
            if (st->clear) {
                fragment_fast(st, ctx, x0, y0, col, u, v, z);
            } else {
                local_px += (uint64_t)fragment_spec(st, ctx, x0, y0, col, u, v, z,
                                                    st->tex_enable, st->atest, st->ztest, st->blend);
            }
        }
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 <  dx) { err += dx; y0 += sy; }
    }
    if (local_px) add_pixels(local_px);
}

static void sw_draw(int prim, const psp_vertex *v, int count, const psp_draw_state *st) {
    if (!g_fb_addr || !g_fb_stride || count <= 0) return;
#ifdef _WIN32
    if (g_sw_pool_ready && !st->clear && count <= SW_BATCH_VERTS) {
        int item_y0 = v[0].y, item_y1 = v[0].y;
        for (int i = 1; i < count; i++) {
            if (v[i].y < item_y0) item_y0 = v[i].y;
            if (v[i].y > item_y1) item_y1 = v[i].y;
        }
        if (item_y0 < st->sc_y0) item_y0 = st->sc_y0;
        if (item_y1 > st->sc_y1) item_y1 = st->sc_y1;
        if (item_y0 < 0) item_y0 = 0;
        if (item_y1 >= (int)g_fb_max_h) item_y1 = (int)g_fb_max_h - 1;
        if (item_y0 > item_y1) return;

        if (st->tex_enable && st->tex_addr == g_fb_addr) {
            sw_finish();
        }
        if (g_batch_n >= SW_BATCH_CMDS || g_batch_vn + count > SW_BATCH_VERTS) {
            sw_finish();
        }

        int need_clut_lut = (st->tex_enable && (st->tex_fmt == PSP_TPSM_T4 || st->tex_fmt == PSP_TPSM_T8) && st->clut);
        int need_raw_clut = (st->tex_enable && (st->tex_fmt == PSP_TPSM_T16 || st->tex_fmt == PSP_TPSM_T32) && st->clut);

        if (need_clut_lut) {
            int same = (g_last_clut_idx >= 0 &&
                        g_last_tex_fmt == st->tex_fmt &&
                        g_last_clut_fmt == st->clut_fmt &&
                        g_last_clut_shift == st->clut_shift &&
                        g_last_clut_mask == st->clut_mask &&
                        g_last_clut_start == st->clut_start &&
                        memcmp(g_last_clut_bytes, st->clut, 1024) == 0);
            if (!same && g_batch_clut_n >= SW_CLUT_POOL) {
                sw_finish();
            }
        }
        if (need_raw_clut && g_batch_raw_clut_n >= SW_RAW_CLUT_POOL) {
            sw_finish();
        }

        sw_batch_item *it = &g_batch_cmds[g_batch_n++];
        it->prim = prim;
        it->v_off = g_batch_vn;
        it->count = count;
        it->y0 = (int16_t)item_y0;
        it->y1 = (int16_t)item_y1;
        it->st = *st;
        memcpy(&g_batch_verts[g_batch_vn], v, (size_t)count * sizeof(psp_vertex));
        g_batch_vn += count;
        if (item_y0 < g_batch_ymin) g_batch_ymin = item_y0;
        if (item_y1 > g_batch_ymax) g_batch_ymax = item_y1;
        sw_ctx_init_base(&it->ctx, &it->st);

        if (need_clut_lut && it->ctx.tex_ptr) {
            int same = (g_last_clut_idx >= 0 &&
                        g_last_tex_fmt == st->tex_fmt &&
                        g_last_clut_fmt == st->clut_fmt &&
                        g_last_clut_shift == st->clut_shift &&
                        g_last_clut_mask == st->clut_mask &&
                        g_last_clut_start == st->clut_start &&
                        memcmp(g_last_clut_bytes, st->clut, 1024) == 0);
            if (!same) {
                int idx = g_batch_clut_n++;
                uint32_t n_ent = (st->tex_fmt == PSP_TPSM_T4) ? 16u : 256u;
                for (uint32_t i = 0; i < n_ent; i++) {
                    g_batch_clut_luts[idx][i] = clut_entry(st, i);
                }
                memcpy(g_last_clut_bytes, st->clut, 1024);
                g_last_tex_fmt = st->tex_fmt;
                g_last_clut_fmt = st->clut_fmt;
                g_last_clut_shift = st->clut_shift;
                g_last_clut_mask = st->clut_mask;
                g_last_clut_start = st->clut_start;
                g_last_clut_idx = idx;
            }
            it->ctx.clut_lut = g_batch_clut_luts[g_last_clut_idx];
            it->ctx.have_clut_lut = 1;
        } else if (need_raw_clut && it->ctx.tex_ptr) {
            int ridx = g_batch_raw_clut_n++;
            memcpy(g_batch_raw_cluts[ridx], st->clut, 1024);
            it->st.clut = g_batch_raw_cluts[ridx];
        }
        return;
    }
    if (g_batch_n) sw_finish();
#endif
    int allow_t8_lut = (count >= 12);
    if (!allow_t8_lut && count >= 2) {
        int dx = v[1].x - v[0].x; if (dx < 0) dx = -dx;
        int dy = v[1].y - v[0].y; if (dy < 0) dy = -dy;
        if (dx * dy >= 512) allow_t8_lut = 1;
    }
    sw_ctx ctx;
    uint32_t local_lut[256];
    sw_ctx_init(&ctx, st, local_lut, allow_t8_lut);
    const int max_y = (int)g_fb_max_h - 1;
    switch (prim) {
    case PSP_PRIM_POINTS:
        for (int i = 0; i < count; i++) sw_point_band(&v[i], st, &ctx, 0, max_y);
        break;
    case PSP_PRIM_LINES:
        for (int i = 0; i + 1 < count; i += 2) sw_line_band(&v[i], &v[i + 1], st, &ctx, 0, max_y);
        break;
    case PSP_PRIM_LINE_STRIP:
        for (int i = 0; i + 1 < count; i++) sw_line_band(&v[i], &v[i + 1], st, &ctx, 0, max_y);
        break;
    case PSP_PRIM_SPRITES:
        for (int i = 0; i + 1 < count; i += 2) sw_sprite(&v[i], &v[i + 1], st, &ctx);
        break;
    case PSP_PRIM_TRIANGLES:
        for (int i = 0; i + 2 < count; i += 3) sw_tri(&v[i], &v[i + 1], &v[i + 2], st, &ctx);
        break;
    case PSP_PRIM_TRIANGLE_STRIP:
        for (int i = 0; i + 2 < count; i++) {
            if (i & 1) sw_tri(&v[i + 1], &v[i], &v[i + 2], st, &ctx);
            else       sw_tri(&v[i], &v[i + 1], &v[i + 2], st, &ctx);
        }
        break;
    case PSP_PRIM_TRIANGLE_FAN:
        for (int i = 1; i + 1 < count; i++) sw_tri(&v[0], &v[i], &v[i + 1], st, &ctx);
        break;
    default:
        break;
    }
}

#ifndef _WIN32
static void sw_finish(void) { }
#endif
static void sw_noop(void) { }

const psp_render_backend psp_render_software = {
    "software", sw_init, sw_shutdown, sw_target, sw_draw, sw_finish, sw_noop
};

/* ---- null backend -------------------------------------------------------- */

/* Draws nothing, and that is the point. During bring-up the question is
 * usually "did the game ask to draw" rather than "does it look right", and the
 * answer is clearer without pixels in the way. */

static int null_init(int w, int h) { (void)w; (void)h; return 0; }
static void null_target(uint32_t a, uint32_t s, int f) { (void)a; (void)s; (void)f; }
static void null_draw(int p, const psp_vertex *v, int n, const psp_draw_state *st) {
    (void)p; (void)v; (void)n; (void)st;
}
static void null_noop(void) { }

const psp_render_backend psp_render_null = {
    "null", null_init, null_noop, null_target, null_draw, null_noop, null_noop
};

/* ---- selection ----------------------------------------------------------- */

static const psp_render_backend *g_backend = &psp_render_software;

const psp_render_backend *psp_render_current(void) { return g_backend; }

int psp_render_select(const char *name) {
    static const psp_render_backend *const all[] = {
        &psp_render_software, &psp_render_null
#ifdef _WIN32
        , &psp_render_d3d11
#endif
    };
    if (!name) return -1;
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
        if (strcmp(all[i]->name, name) == 0) { g_backend = all[i]; return 0; }
    }
    return -1;                       /* unknown: keep the current backend */
}
