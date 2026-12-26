/* psprecomp — sceGe_user.
 *
 * The GE is the PSP's GPU. It is not driven by function calls: user code builds
 * a **display list** — an array of 32-bit words, each an 8-bit command and 24
 * bits of argument — and hands the GE a pointer plus a *stall address*. The GE
 * consumes commands up to the stall, and the CPU moves the stall forward as it
 * writes more. That producer/consumer arrangement is the whole API.
 *
 * So `sceGu*` (the list-building library) is ordinary user code and gets
 * recompiled like anything else. Only list *execution* is emulated, and that is
 * this file.
 *
 * ## What this does and does not do
 *
 * It walks the list, follows control flow (JUMP/CALL/RET/END/FINISH), tracks
 * the state commands that matter, decodes and transforms vertices, and hands
 * assembled primitives plus a psp_draw_state to the render backend, which
 * rasterizes them (src/render.c). See the rasterizer section below for what
 * is and is not decoded.
 *
 * psp_ge_dump_stats() reports what the game asked for, including every
 * command not decoded, by opcode, with the last argument it carried. During
 * bring-up that census answers "what is the game drawing, and with what state"
 * before any pixel is trusted.
 */

#include "psprecomp/hle.h"
#include "psprecomp/mem.h"
#include "psprecomp/render.h"
#include "psprecomp/window.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

/* Display-list opcodes. Only the ones the walk needs to be correct about are
 * named; everything else is counted rather than guessed at, because a
 * misidentified state command silently changes rendering. */
#define GE_NOP 0x00
#define GE_VADDR 0x01
#define GE_IADDR 0x02
#define GE_PRIM 0x04
#define GE_BEZIER 0x05
#define GE_SPLINE 0x06
#define GE_JUMP 0x08
#define GE_BJUMP 0x09
#define GE_CALL 0x0A
#define GE_RET 0x0B
#define GE_END 0x0C
#define GE_SIGNAL 0x0E
#define GE_FINISH 0x0F
#define GE_BASE 0x10
#define GE_VTYPE 0x12
#define GE_OFFSET_ADDR 0x13
#define GE_ORIGIN_ADDR 0x14
#define GE_REGION1 0x15
#define GE_REGION2 0x16
#define GE_TME 0x1E
#define GE_LTE 0x17
#define GE_CTE 0x27
#define GE_ABE 0x21
#define GE_ATE 0x22
#define GE_ZTE 0x23
#define GE_STE 0x24
#define GE_ZSCALE 0x44
#define GE_ZPOS 0x47
#define GE_RNORM 0x51
#define GE_CMAT 0x53
#define GE_EMC 0x54
#define GE_DMC 0x56
#define GE_SMC 0x57
#define GE_SPOW 0x5B
#define GE_ALC 0x5C
#define GE_ALA 0x5D
#define GE_ZBP 0x9E
#define GE_ZBW 0x9F
#define GE_ZTST 0xDE
#define GE_ZMSK 0xE7
#define GE_WMS 0x3A
#define GE_WORLD 0x3B
#define GE_VMS 0x3C
#define GE_VIEW 0x3D
#define GE_PMS 0x3E
#define GE_PROJ 0x3F
#define GE_XSCALE 0x42
#define GE_YSCALE 0x43
#define GE_XPOS 0x45
#define GE_YPOS 0x46
#define GE_USCALE 0x48
#define GE_VSCALE 0x49
#define GE_UOFFSET 0x4A
#define GE_VOFFSET 0x4B
#define GE_OFFSETX 0x4C
#define GE_OFFSETY 0x4D
#define GE_SHADE 0x50
#define GE_AMC 0x55
#define GE_AMA 0x58
#define GE_FBP 0x9C
#define GE_FBW 0x9D
#define GE_TBP0 0xA0
#define GE_TBW0 0xA8
#define GE_CBP 0xB0
#define GE_CBPH 0xB1
#define GE_TRXSBP 0xB2
#define GE_TRXSBW 0xB3
#define GE_TRXDBP 0xB4
#define GE_TRXDBW 0xB5
#define GE_TSIZE0 0xB8
#define GE_TMODE 0xC2
#define GE_TPSM 0xC3
#define GE_CLOAD 0xC4
#define GE_CMODE 0xC5
#define GE_TFILT 0xC6
#define GE_TWRAP 0xC7
#define GE_TFUNC 0xC9
#define GE_TEC 0xCA
#define GE_PSM 0xD2
#define GE_CLEAR 0xD3
#define GE_SCISSOR1 0xD4
#define GE_SCISSOR2 0xD5
#define GE_CTST 0xD8
#define GE_CREF 0xD9
#define GE_CMSK 0xDA
#define GE_ATST 0xDB
#define GE_STST 0xDC
#define GE_SOP 0xDD
#define GE_ALPHA 0xDF
#define GE_SFIX 0xE0
#define GE_DFIX 0xE1
#define GE_TRXSTART 0xEA
#define GE_TRXPOS 0xEB
#define GE_TRXDST 0xEC
#define GE_TRXSIZE 0xEE

#define MAX_QUEUES 32
#define GE_STACK 8

/* Primitive types, from the PRIM argument's type field. */
static const char *const PRIM_NAME[8] = {
    "points",         "lines",        "line-strip", "triangles",
    "triangle-strip", "triangle-fan", "sprites",    "?"};

typedef struct {
  uint32_t id;
  uint32_t list;  /* current read pointer */
  uint32_t stall; /* stop before this address; 0 means "no stall" */
  uint32_t base;  /* GE_BASE: high bits for addresses */
  uint32_t
      offset; /* GE_OFFSET_ADDR / GE_ORIGIN_ADDR: offset added to addresses */
  volatile int used;
  volatile int done;
  volatile int in_progress;
} ge_queue;

static ge_queue g_queue[MAX_QUEUES];
static uint32_t g_next_id;
static int g_q_head;
static int g_q_tail;

#ifdef _WIN32
static CRITICAL_SECTION g_ge_cs;
static HANDLE g_ge_work_sem = NULL;
static HANDLE g_ge_idle_event = NULL;
static HANDLE g_ge_stall_event = NULL;
static HANDLE g_ge_thread = NULL;
static volatile LONG g_jobs_in_flight = 0;
static volatile LONG g_ge_shutdown_flag = 0;
static int g_async_ge = 0;
#endif

static uint64_t g_unsupported; /* vertices in a format we do not read */

/* Draw state handed to the backend with every primitive, and the raw words it
 * is decoded from where one value spans two commands. */
static psp_draw_state g_ds;
static uint32_t g_tbp, g_tbw, g_cbp, g_psm;
static int g_reg_x0, g_reg_y0, g_reg_x1, g_reg_y1;
static int g_sc_x0, g_sc_y0, g_sc_x1, g_sc_y1;
static void update_scissor_region(void) {
  g_ds.sc_x0 = g_sc_x0 > g_reg_x0 ? g_sc_x0 : g_reg_x0;
  g_ds.sc_y0 = g_sc_y0 > g_reg_y0 ? g_sc_y0 : g_reg_y0;
  g_ds.sc_x1 = g_sc_x1 < g_reg_x1 ? g_sc_x1 : g_reg_x1;
  g_ds.sc_y1 = g_sc_y1 < g_reg_y1 ? g_sc_y1 : g_reg_y1;
}
static struct {
  uint32_t sbp, sbw, dbp, dbw;
  uint32_t sx, sy, dx, dy, w, h;
} g_trx;
static uint8_t g_clut[1024]; /* the GE's CLUT cache, filled by CLOAD */
/* A vertex with no colour takes the material colour: AMC's RGB, AMA's alpha. */
static uint32_t g_material = 0xFFFFFFFFu;

/* Lighting. Up to four lights, in world space like the normals they are
 * compared with. CMAT says which material colours the vertex colour stands in
 * for: bit 0 ambient, 1 diffuse, 2 specular. */
static struct {
  int enable, on[4], type[4], comp[4], cmat, rnorm;
  uint32_t emissive, diffuse, specular; /* EMC, DMC, SMC */
  uint32_t ambient;                     /* ALC | ALA << 24 */
  float spow;
  float pos[4][3], dir[4][3], att[4][3], spot_exp[4], spot_cut[4];
  uint32_t col[4][3]; /* ambient, diffuse, specular */
} g_lt;
static uint32_t g_zbp, g_zbw;

/* The transform pipeline. Matrices are uploaded one float per command, column
 * by column: world and view are 4x3 (the last column is the translation),
 * projection is 4x4. The viewport maps clip space into the GE's 4096-wide
 * drawing space, and the offset moves the screen's top-left within it. */
static struct {
  float world[12], view[12], proj[16];
  int wi, vi, pi;
  float xscale, yscale, xpos, ypos;
  float offx, offy; /* pixels */
  float uscale, vscale, uoff, voff;
  float zscale, zpos;
  uint64_t behind; /* vertices behind the eye */
} g_xf;

/* GE floats are the top 24 bits of an IEEE single. */
static float f24(uint32_t arg) {
  union {
    uint32_t u;
    float f;
  } c;
  c.u = arg << 8;
  return c.f;
}

static void xf_reset(void) {
  memset(&g_xf, 0, sizeof g_xf);
  g_xf.world[0] = g_xf.world[4] = g_xf.world[8] = 1;
  g_xf.view[0] = g_xf.view[4] = g_xf.view[8] = 1;
  g_xf.proj[0] = g_xf.proj[5] = g_xf.proj[10] = g_xf.proj[15] = 1;
  g_xf.uscale = g_xf.vscale = 1;
}

/* Model space to screen pixels. Returns 0 for a point behind the eye.
 * ponytail: no near-plane clipping, so a primitive with any vertex behind the
 * eye is dropped whole; add clipping when 3D scenes lose triangles. */
static int transform(const float p[3], float *sx, float *sy, float *sz) {
  const float *W = g_xf.world, *V = g_xf.view, *P = g_xf.proj;
  float w[3], v[3], c[4];
  for (int r = 0; r < 3; r++)
    w[r] = W[r] * p[0] + W[3 + r] * p[1] + W[6 + r] * p[2] + W[9 + r];
  for (int r = 0; r < 3; r++)
    v[r] = V[r] * w[0] + V[3 + r] * w[1] + V[6 + r] * w[2] + V[9 + r];
  for (int r = 0; r < 4; r++)
    c[r] = P[r] * v[0] + P[4 + r] * v[1] + P[8 + r] * v[2] + P[12 + r];
  if (c[3] <= 0)
    return 0;
  *sx = c[0] / c[3] * g_xf.xscale + g_xf.xpos - g_xf.offx;
  *sy = c[1] / c[3] * g_xf.yscale + g_xf.ypos - g_xf.offy;
  *sz = c[2] / c[3] * g_xf.zscale + g_xf.zpos;
  return 1;
}

/* ---- lighting ------------------------------------------------------------ */

static void unpack(uint32_t c, float out[4]) {
  for (int i = 0; i < 4; i++)
    out[i] = (float)((c >> (8 * i)) & 0xFF);
}

static float norm3(float v[3]) {
  const float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
  if (l > 0)
    for (int i = 0; i < 3; i++)
      v[i] /= l;
  return l;
}

/* The lit colour of a vertex at model-space `p` with normal `n`, in world
 * space: emissive + ambient light x ambient material, plus for each enabled
 * light its ambient, its diffuse by N.L, and its specular by (N.H)^SPOW with
 * the viewer along +z, all scaled by distance attenuation and the spot cone.
 * Alpha is the ambient material's. */
static uint32_t light_vertex(const float p[3], const float n[3],
                             uint32_t vcol) {
  const float *W = g_xf.world;
  float wp[3], wn[3];
  for (int r = 0; r < 3; r++) {
    wp[r] = W[r] * p[0] + W[3 + r] * p[1] + W[6 + r] * p[2] + W[9 + r];
    wn[r] = W[r] * n[0] + W[3 + r] * n[1] + W[6 + r] * n[2];
  }
  if (g_lt.rnorm)
    for (int r = 0; r < 3; r++)
      wn[r] = -wn[r];
  norm3(wn);

  float ma[4], md[4], ms[4], e[4], al[4], out[4];
  unpack(g_lt.cmat & 1 ? vcol : g_material, ma);
  unpack(g_lt.cmat & 2 ? vcol : g_lt.diffuse, md);
  unpack(g_lt.cmat & 4 ? vcol : g_lt.specular, ms);
  unpack(g_lt.emissive, e);
  unpack(g_lt.ambient, al);
  for (int k = 0; k < 3; k++)
    out[k] = e[k] + al[k] * ma[k] / 255.0f;

  for (int i = 0; i < 4; i++) {
    if (!g_lt.on[i])
      continue;
    float L[3], att = 1.0f;
    if (g_lt.type[i] == 0) { /* directional: pos is the direction */
      for (int r = 0; r < 3; r++)
        L[r] = g_lt.pos[i][r];
      norm3(L);
    } else {
      for (int r = 0; r < 3; r++)
        L[r] = g_lt.pos[i][r] - wp[r];
      const float d = norm3(L);
      const float den =
          g_lt.att[i][0] + g_lt.att[i][1] * d + g_lt.att[i][2] * d * d;
      att = den > 0 ? 1.0f / den : 1.0f;
      if (att > 1.0f)
        att = 1.0f;
      if (g_lt.type[i] == 2) { /* spot */
        float D[3] = {g_lt.dir[i][0], g_lt.dir[i][1], g_lt.dir[i][2]};
        norm3(D);
        const float cs = -(L[0] * D[0] + L[1] * D[1] + L[2] * D[2]);
        att *= cs > g_lt.spot_cut[i] ? powf(cs, g_lt.spot_exp[i]) : 0.0f;
      }
    }
    float la[4], ld[4], ls[4];
    unpack(g_lt.col[i][0], la);
    unpack(g_lt.col[i][1], ld);
    unpack(g_lt.col[i][2], ls);
    float ndl = wn[0] * L[0] + wn[1] * L[1] + wn[2] * L[2];
    if (ndl < 0)
      ndl = 0;
    if (g_lt.comp[i] == 2)
      ndl = powf(ndl, g_lt.spow);
    float spec = 0;
    if (g_lt.comp[i] == 1 && ndl > 0) {
      float H[3] = {L[0], L[1], L[2] + 1.0f};
      norm3(H);
      const float ndh = wn[0] * H[0] + wn[1] * H[1] + wn[2] * H[2];
      if (ndh > 0)
        spec = powf(ndh, g_lt.spow);
    }
    for (int k = 0; k < 3; k++)
      out[k] += att *
                (la[k] * ma[k] + ld[k] * md[k] * ndl + ls[k] * ms[k] * spec) /
                255.0f;
  }
  uint32_t c = (uint32_t)ma[3] << 24;
  for (int k = 0; k < 3; k++) {
    const int v = out[k] > 255.0f ? 255 : (int)out[k];
    c |= (uint32_t)v << (8 * k);
  }
  return c;
}

/* Light and material commands, which come in blocks of three or four. */
static int light_cmd(uint32_t cmd, uint32_t arg) {
  if (cmd >= 0x18 && cmd <= 0x1B) {
    g_lt.on[cmd - 0x18] = arg & 1;
    return 1;
  }
  if (cmd >= 0x5F && cmd <= 0x62) {
    g_lt.comp[cmd - 0x5F] = (int)(arg & 3);
    g_lt.type[cmd - 0x5F] = (int)((arg >> 8) & 3);
    return 1;
  }
  if (cmd >= 0x63 && cmd <= 0x6E) {
    g_lt.pos[(cmd - 0x63) / 3][(cmd - 0x63) % 3] = f24(arg);
    return 1;
  }
  if (cmd >= 0x6F && cmd <= 0x7A) {
    g_lt.dir[(cmd - 0x6F) / 3][(cmd - 0x6F) % 3] = f24(arg);
    return 1;
  }
  if (cmd >= 0x7B && cmd <= 0x86) {
    g_lt.att[(cmd - 0x7B) / 3][(cmd - 0x7B) % 3] = f24(arg);
    return 1;
  }
  if (cmd >= 0x87 && cmd <= 0x8A) {
    g_lt.spot_exp[cmd - 0x87] = f24(arg);
    return 1;
  }
  if (cmd >= 0x8B && cmd <= 0x8E) {
    g_lt.spot_cut[cmd - 0x8B] = f24(arg);
    return 1;
  }
  if (cmd >= 0x8F && cmd <= 0x9A) {
    g_lt.col[(cmd - 0x8F) / 3][(cmd - 0x8F) % 3] = arg;
    return 1;
  }
  switch (cmd) {
  case GE_LTE:
    g_lt.enable = arg & 1;
    return 1;
  case GE_RNORM:
    g_lt.rnorm = arg & 1;
    return 1;
  case GE_CMAT:
    g_lt.cmat = (int)(arg & 7);
    return 1;
  case GE_EMC:
    g_lt.emissive = arg;
    return 1;
  case GE_DMC:
    g_lt.diffuse = arg;
    return 1;
  case GE_SMC:
    g_lt.specular = arg;
    return 1;
  case GE_SPOW:
    g_lt.spow = f24(arg);
    return 1;
  case GE_ALC:
    g_lt.ambient = (g_lt.ambient & 0xFF000000u) | arg;
    return 1;
  case GE_ALA:
    g_lt.ambient = (g_lt.ambient & 0x00FFFFFFu) | ((arg & 0xFF) << 24);
    return 1;
  default:
    return 0;
  }
}

/* Tracked state, and the counters that make the report worth reading. */
static struct {
  uint32_t fbp, fbw, vtype, vaddr, iaddr;
  uint64_t commands;
  uint64_t prims[8];
  uint64_t vertices;
  uint64_t unknown;
  uint64_t lists;
  uint64_t finishes;
  uint64_t op_count[256]; /* undecoded commands, by opcode */
  uint32_t op_last[256];  /* and the last argument each one carried */
} g_ge;

void psp_ge_wait_idle(void);

void psp_ge_reset(void) {
  psp_ge_wait_idle();
#ifdef _WIN32
  if (g_async_ge)
    EnterCriticalSection(&g_ge_cs);
#endif
  memset(g_queue, 0, sizeof g_queue);
  g_q_head = 0;
  g_q_tail = 0;
#ifdef _WIN32
  g_jobs_in_flight = 0;
  if (g_ge_idle_event)
    SetEvent(g_ge_idle_event);
  if (g_async_ge)
    LeaveCriticalSection(&g_ge_cs);
#endif
  memset(&g_ge, 0, sizeof g_ge);
  memset(&g_ds, 0, sizeof g_ds);
  memset(g_clut, 0, sizeof g_clut);
  memset(&g_trx, 0, sizeof g_trx);
  g_tbp = g_tbw = g_cbp = 0;
  g_psm = 3;
  g_material = 0xFFFFFFFFu;
  g_ds.clut = g_clut;
  g_ds.clut_mask = 0xFF;
  g_ds.atest_func = 1;
  g_ds.atest_mask = 0xFF;
  g_ds.ctest_func = 1;
  g_ds.ctest_mask = 0xFFFFFFu;
  g_ds.stest_func = 1;
  g_ds.stest_mask = 0xFF;
  g_ds.tex_w = g_ds.tex_h = 1;
  g_ds.tex_alpha = 1;
  g_reg_x0 = g_reg_y0 = 0;
  g_reg_x1 = 479;
  g_reg_y1 = 271;
  g_sc_x0 = g_sc_y0 = 0;
  g_sc_x1 = 479;
  g_sc_y1 = 271;
  update_scissor_region();
  g_ds.zwrite = 1;
  memset(&g_lt, 0, sizeof g_lt);
  g_zbp = g_zbw = 0;
  xf_reset();
  psp_render_reset_pixels();
  g_unsupported = 0;
  g_next_id = 0x00080000u;
}

#ifdef _WIN32
static DWORD WINAPI ge_worker_thread(LPVOID arg);
#endif

void psp_ge_init(void) {
  psp_ge_reset();
#ifdef _WIN32
  char env_buf[64];
  DWORD ret =
      GetEnvironmentVariableA("SRWZ2_SYNC_GE", env_buf, sizeof(env_buf));
  int force_sync =
      ((ret > 0 && ret < sizeof(env_buf) && atoi(env_buf) > 0) ||
       (getenv("SRWZ2_SYNC_GE") && atoi(getenv("SRWZ2_SYNC_GE")) > 0));
  if (force_sync) {
    g_async_ge = 0;
  } else {
    if (!g_ge_thread) {
      InitializeCriticalSection(&g_ge_cs);
      g_ge_work_sem = CreateSemaphoreA(NULL, 0, MAX_QUEUES, NULL);
      g_ge_idle_event = CreateEventA(NULL, TRUE, TRUE, NULL);
      g_ge_stall_event = CreateEventA(NULL, FALSE, FALSE, NULL);
      g_jobs_in_flight = 0;
      g_ge_shutdown_flag = 0;
      g_q_head = 0;
      g_q_tail = 0;
      g_ge_thread = CreateThread(NULL, 0, ge_worker_thread, NULL, 0, NULL);
      if (g_ge_thread) {
        SetThreadPriority(g_ge_thread, THREAD_PRIORITY_ABOVE_NORMAL);
        g_async_ge = 1;
      }
    }
  }
#endif
}

void psp_ge_dump_stats(FILE *out) {
  psp_ge_wait_idle();
  fprintf(out, "GE: %llu lists, %llu commands, %llu finishes\n",
          (unsigned long long)g_ge.lists, (unsigned long long)g_ge.commands,
          (unsigned long long)g_ge.finishes);
  fprintf(out, "    framebuffer 0x%08X stride %u, vertex type 0x%06X\n",
          g_ge.fbp, g_ge.fbw, g_ge.vtype);
  fprintf(out, "    vertices submitted: %llu\n",
          (unsigned long long)g_ge.vertices);
  for (int i = 0; i < 8; i++)
    if (g_ge.prims[i])
      fprintf(out, "    %-15s %llu\n", PRIM_NAME[i],
              (unsigned long long)g_ge.prims[i]);
  if (g_ge.unknown) {
    fprintf(out, "    %llu commands not individually decoded:\n",
            (unsigned long long)g_ge.unknown);
    for (int i = 0; i < 256; i++)
      if (g_ge.op_count[i])
        fprintf(out, "      0x%02X x%-8llu last arg 0x%06X\n", i,
                (unsigned long long)g_ge.op_count[i], g_ge.op_last[i]);
  }
  fprintf(out, "    pixels written: %llu\n",
          (unsigned long long)psp_render_pixels());
  if (g_xf.behind)
    fprintf(out,
            "    %llu vertices behind the eye; their triangles dropped (no "
            "clipping)\n",
            (unsigned long long)g_xf.behind);
  if (psp_render_unsupported_texels())
    fprintf(out,
            "    %llu texels in an undecoded format (DXT), drawn magenta\n",
            (unsigned long long)psp_render_unsupported_texels());
  if (g_unsupported)
    fprintf(out,
            "    %llu vertices in an unsupported format (skinned, or no "
            "position)\n",
            (unsigned long long)g_unsupported);
}

uint64_t psp_ge_command_count(void) { return g_ge.commands; }
uint64_t psp_ge_vertex_count(void) { return g_ge.vertices; }

/* ---- rasterizer ----------------------------------------------------------
 *
 * Enough of the GE to put pixels in the framebuffer. Deliberately narrow:
 *
 *  - "through" mode (VTYPE bit 23), where vertex coordinates are already in
 *    screen space and texture coordinates are texels, and transformed mode,
 *    where positions go through world, view and projection and the viewport,
 *    and texture coordinates are normalised and scaled by UV scale/offset.
 *    Transformed vertices are lit (four lights, per vertex) and get a depth.
 *    Skinning, morphing, the texture matrix and near-plane clipping are not
 *    done.
 *  - Position, normal and texture coordinates as 8- or 16-bit or float;
 *    colour as 8888, the 16-bit formats, or none; 8- or 16-bit indices.
 *  - Textures, CLUTs, the texture function, alpha test, depth test, blending,
 *    clear mode and scissor are decoded into psp_draw_state for the backend.
 *
 * The point is to close the loop from display list to visible pixels so the
 * rest can be measured against something. Everything omitted is omitted
 * loudly: unsupported vertex formats are counted, not guessed at.
 */

/* VTYPE field extraction. */
#define VT_TEX(v) ((v) & 3)
#define VT_COLOR(v) (((v) >> 2) & 7)
#define VT_NORMAL(v) (((v) >> 5) & 3)
#define VT_POS(v) (((v) >> 7) & 3)
#define VT_WEIGHT(v) (((v) >> 9) & 3)
#define VT_INDEX(v) (((v) >> 11) & 3)
#define VT_THROUGH(v) (((v) >> 23) & 1)

uint64_t psp_ge_pixels(void) { return psp_render_pixels(); }

/* Size of one vertex in bytes, and the offsets within it. Components appear in
 * a fixed order (weights, texture, colour, normal, position) and each is
 * aligned to its own size, which is what makes the stride awkward enough to be
 * worth computing rather than assuming. */
static int vertex_layout(uint32_t vtype, int *tex_off, int *col_off,
                         int *nrm_off, int *pos_off) {
  static const int tex_sz[4] = {0, 1, 2, 4};
  static const int col_sz[8] = {0, 0, 0, 0, 2, 2, 2, 4};
  static const int norm_sz[4] = {0, 1, 2, 4};
  static const int pos_sz[4] = {0, 1, 2, 4};

  int off = 0, align = 1;
  int t = tex_sz[VT_TEX(vtype)] * 2;
  int c = col_sz[VT_COLOR(vtype)];
  int n = norm_sz[VT_NORMAL(vtype)] * 3;
  int p = pos_sz[VT_POS(vtype)] * 3;

  if (VT_WEIGHT(vtype))
    return 0; /* skinning: not handled */

  int ts = tex_sz[VT_TEX(vtype)];
  if (ts) {
    off = (off + ts - 1) & ~(ts - 1);
    *tex_off = off;
    off += t;
    if (ts > align)
      align = ts;
  } else
    *tex_off = -1;
  int cs = col_sz[VT_COLOR(vtype)];
  if (cs) {
    off = (off + cs - 1) & ~(cs - 1);
    *col_off = off;
    off += c;
    if (cs > align)
      align = cs;
  } else
    *col_off = -1;
  int ns = norm_sz[VT_NORMAL(vtype)];
  if (ns) {
    off = (off + ns - 1) & ~(ns - 1);
    *nrm_off = off;
    off += n;
    if (ns > align)
      align = ns;
  } else
    *nrm_off = -1;
  int ps = pos_sz[VT_POS(vtype)];
  if (!ps)
    return 0; /* no position: nothing to draw */
  off = (off + ps - 1) & ~(ps - 1);
  *pos_off = off;
  off += p;
  if (ps > align)
    align = ps;

  return (off + align - 1) & ~(align - 1); /* stride */
}

/* Three components of 8 or 16 bits or float, as fixed point unless `raw`. */
static void read3(uint32_t a, int fmt, int raw, float v[3]) {
  for (int i = 0; i < 3; i++) {
    switch (fmt) {
    case 1:
      v[i] = (float)(int8_t)psp_read8(a + (uint32_t)i);
      if (!raw)
        v[i] /= 128.0f;
      break;
    case 2:
      v[i] = (float)(int16_t)psp_read16(a + (uint32_t)i * 2);
      if (!raw)
        v[i] /= 32768.0f;
      break;
    default:
      v[i] = psp_read_f32(a + (uint32_t)i * 4);
      break;
    }
  }
}

static int read_vertex(uint32_t addr, uint32_t vtype, int tex_off, int col_off,
                       int nrm_off, int pos_off, psp_vertex *out) {
  float pos[3];
  /* Through mode reads 8/16-bit values as integers; transformed mode reads
   * them as fixed point, signed for positions. */
  const int through = (int)VT_THROUGH(vtype);
  out->rgba = g_material;
  if (col_off >= 0) {
    if (VT_COLOR(vtype) == 7)
      out->rgba = psp_read32(addr + (uint32_t)col_off);
    else /* 4, 5, 6: 565, 5551, 4444 -- the texture formats, numbered from 4 */
      out->rgba = psp_color_expand(psp_read16(addr + (uint32_t)col_off),
                                   (int)VT_COLOR(vtype) - 4);
  }

  out->u = out->v = 0;
  if (tex_off >= 0) {
    uint32_t t = addr + (uint32_t)tex_off;
    switch (VT_TEX(vtype)) {
    case 1:
      out->u = psp_read8(t);
      out->v = psp_read8(t + 1);
      if (!through) {
        out->u /= 128.0f;
        out->v /= 128.0f;
      }
      break;
    case 2:
      out->u = psp_read16(t);
      out->v = psp_read16(t + 2);
      if (!through) {
        out->u /= 32768.0f;
        out->v /= 32768.0f;
      }
      break;
    default:
      out->u = psp_read_f32(t);
      out->v = psp_read_f32(t + 4);
      break;
    }
    if (!through) { /* normalised, scaled, then in texels */
      out->u = (out->u * g_xf.uscale + g_xf.uoff) * (float)g_ds.tex_w;
      out->v = (out->v * g_xf.vscale + g_xf.voff) * (float)g_ds.tex_h;
    }
  }

  if (!VT_POS(vtype))
    return 0;
  read3(addr + (uint32_t)pos_off, (int)VT_POS(vtype), through, pos);
  out->behind = 0;
  if (through) {
    /* Through mode's depth is an unsigned 16-bit value. */
    out->x = (int)pos[0];
    out->y = (int)pos[1];
    out->z = VT_POS(vtype) == 2
                 ? (float)psp_read16(addr + (uint32_t)pos_off + 4)
                 : pos[2];
    return 1;
  }
  if (g_lt.enable) {
    float n[3] = {0, 0, 1};
    if (nrm_off >= 0)
      read3(addr + (uint32_t)nrm_off, (int)VT_NORMAL(vtype), 0, n);
    out->rgba = light_vertex(pos, n, out->rgba);
  }
  float sx, sy, sz;
  if (!transform(pos, &sx, &sy, &sz)) {
    out->behind = 1;
    g_xf.behind++;
    return 1;
  }
  out->x = (int)floorf(sx);
  out->y = (int)floorf(sy);
  out->z = sz;
  return 1;
}

#ifdef _WIN32
#include <windows.h>
#endif

/* PSPRECOMP_TRACE_GE=<frame> or <start>-<end> logs primitives drawn during
 * those vblanks */
static int trace_frame(void) {
  static long f0 = -2, f1 = -2;
  static int trace_demo = -1;
  static int any_trace = -1;
  static long last_vb = -1;
  static int demo_frames = 0;

  if (any_trace == 0)
    return 0;

  if (trace_demo == -1) {
    char buf[64];
    const char *e = NULL;
#ifdef _WIN32
    DWORD ret =
        GetEnvironmentVariableA("PSPRECOMP_TRACE_DEMO", buf, sizeof(buf));
    if (ret > 0 && ret < sizeof(buf))
      e = buf;
#endif
    if (!e)
      e = getenv("PSPRECOMP_TRACE_DEMO");
    trace_demo = (e && atoi(e) > 0) ? 1 : 0;
  }

  if (trace_demo) {
    uint32_t state = psp_read32(0x08DE0000 + 27580);
    long vb = (long)psp_display_vblanks();
    if (state == 31 || state == 28) {
      if (vb != last_vb) {
        last_vb = vb;
        demo_frames++;
        if (demo_frames == 180 || demo_frames == 240) {
          fprintf(stderr,
                  "[TRACE_DEMO] Active at State %u frame %d (vblank %ld)\n",
                  state, demo_frames, vb);
        }
      }
      if (demo_frames == 180 || demo_frames == 240)
        return 1;
    }
    return 0;
  }

  if (f0 == -2) {
    char buf[64];
    const char *e = NULL;
#ifdef _WIN32
    DWORD ret = GetEnvironmentVariableA("PSPRECOMP_TRACE_GE", buf, sizeof(buf));
    if (ret > 0 && ret < sizeof(buf))
      e = buf;
#endif
    if (!e)
      e = getenv("PSPRECOMP_TRACE_GE");
    if (e && *e) {
      if (sscanf(e, "%ld-%ld", &f0, &f1) == 2) {
      } else {
        f0 = f1 = atol(e);
      }
    } else {
      f0 = f1 = -1;
    }
    any_trace = (trace_demo || f0 >= 0) ? 1 : 0;
    if (!any_trace)
      return 0;
  }
  long vb = (long)psp_display_vblanks();
  return f0 >= 0 && vb >= f0 && vb <= f1;
}

static double g_perf_draw_ms = 0.0;
static double g_perf_stall_ms = 0.0;
static int    g_perf_prims = 0;
static int    g_perf_on = 0;
static LARGE_INTEGER g_perf_freq;

static void draw_prim(uint32_t type, uint32_t count) {
  if (trace_frame())
    fprintf(
        stderr,
        "[vb %ld st %u] GE prim %u x%u vtype %06X vaddr %08X tex %d fmt %d %dx%d bw %d at "
        "%08X sw %d func %d ta %d wrap %d/%d clut fmt %d blend %d(%d/%d/%d) atest %d(%d/%d/%02X) "
        "ctest %d(%d) stest %d(%d/%02X) clear %d z %d/%d/%d "
        "sc [%d,%d,%d,%d] xf_off [%.1f,%.1f] vp [%.1f,%.1f,%.1f,%.1f]\n",
        (long)psp_display_vblanks(), psp_read32(0x08DE0000 + 27580),
        type, count, g_ge.vtype, g_ge.vaddr, g_ds.tex_enable, g_ds.tex_fmt,
        g_ds.tex_w, g_ds.tex_h, g_ds.tex_bw, g_ds.tex_addr, g_ds.tex_swizzle,
        g_ds.tex_func, g_ds.tex_alpha, g_ds.tex_clamp_u, g_ds.tex_clamp_v,
        g_ds.clut_fmt, g_ds.blend, g_ds.blend_op, g_ds.blend_src, g_ds.blend_dst,
        g_ds.atest, g_ds.atest_func, g_ds.atest_ref, g_ds.atest_mask,
        g_ds.ctest, g_ds.ctest_func, g_ds.stest, g_ds.stest_func, g_ds.stest_ref,
        g_ds.clear, g_ds.ztest, g_ds.zfunc, g_ds.zwrite, g_ds.sc_x0, g_ds.sc_y0,
        g_ds.sc_x1, g_ds.sc_y1, g_xf.offx, g_xf.offy, g_xf.xscale, g_xf.yscale,
        g_xf.xpos, g_xf.ypos);
  if (!g_ge.vaddr) {
    g_unsupported += count;
    return;
  }

  int tex_off = -1, col_off = -1, nrm_off = -1, pos_off = 0;
  int stride =
      vertex_layout(g_ge.vtype, &tex_off, &col_off, &nrm_off, &pos_off);
  if (!stride) {
    g_unsupported += count;
    return;
  }

  /* Indexed: the vertices are vaddr[index[i]], with 8- or 16-bit indices.
   * Format decoding stays here rather than in each backend: the stride
   * arithmetic and component alignment are fiddly, and duplicating them per
   * backend means every backend is wrong in its own way. */
  static const int ISZ[4] = {0, 1, 2, 4};
  const int isz = ISZ[VT_INDEX(g_ge.vtype)];
  if (isz && !g_ge.iaddr) {
    g_unsupported += count;
    return;
  }

  static psp_vertex v[65536];
  uint32_t n = 0;
  for (; n < count; n++) {
    uint32_t idx = n;
    if (isz == 1)
      idx = psp_read8(g_ge.iaddr + n);
    else if (isz == 2)
      idx = psp_read16(g_ge.iaddr + n * 2);
    else if (isz == 4)
      idx = psp_read32(g_ge.iaddr + n * 4);
    if (!read_vertex(g_ge.vaddr + idx * (uint32_t)stride, g_ge.vtype, tex_off,
                     col_off, nrm_off, pos_off, &v[n]))
      break;
  }
  /* The GE leaves its read pointer after what a primitive consumed, so the
   * next PRIM continues from there without a new VADDR (or IADDR). */
  if (isz)
    g_ge.iaddr += count * (uint32_t)isz;
  else
    g_ge.vaddr += count * (uint32_t)stride;

  psp_draw_state ds_draw = g_ds;

  if (trace_frame()) {
    uint32_t orig_vaddr = g_ge.vaddr - count * (uint32_t)stride;
    if (orig_vaddr == 0x08CE7040) {
      fprintf(stderr, "  [DUMP 08CE7040]: ");
      for (int b = 0; b < 20; b++)
        fprintf(stderr, "%02X ", psp_read8(0x08CE7040 + b));
      fprintf(stderr, "\n");
    }
    fprintf(stderr, "  mat %08X cbp %08X lt %d tex0 %08X\n", g_material, g_cbp,
            g_lt.enable, psp_read32(g_ds.tex_addr));
    for (uint32_t k = 0; k < n && k < 16; k++)
      fprintf(stderr, "  v%u (%d,%d,%.0f) b=%d rgba %08X uv %.1f %.1f texel %08X\n",
              k, v[k].x, v[k].y, (double)v[k].z, v[k].behind, v[k].rgba, v[k].u, v[k].v,
              psp_tex_fetch(&g_ds, (int)v[k].u, (int)v[k].v));
    if (g_ds.tex_enable && g_ds.tex_w == 512 && g_ds.tex_h == 256 && (g_ge.vtype & 0xFFFFFFu) == 0x800102u) {
      static uint32_t dumped[16];
      static int ndumped = 0;
      int seen = 0;
      for (int di = 0; di < ndumped; di++) if (dumped[di] == g_ds.tex_addr) { seen = 1; break; }
      if (!seen && ndumped < 16) {
        dumped[ndumped++] = g_ds.tex_addr;
        char tpath[128];
        snprintf(tpath, sizeof tpath, "scratch/tex_%08X.ppm", g_ds.tex_addr);
        FILE *tf = fopen(tpath, "wb");
        if (tf) {
          fprintf(tf, "P6\n512 256\n255\n");
          for (int ty = 0; ty < 256; ty++) {
            for (int tx = 0; tx < 512; tx++) {
              uint32_t px = psp_tex_fetch(&g_ds, tx, ty);
              uint8_t rgb[3] = { (uint8_t)(px & 0xFF), (uint8_t)((px >> 8) & 0xFF), (uint8_t)((px >> 16) & 0xFF) };
              fwrite(rgb, 1, 3, tf);
            }
          }
          fclose(tf);
          fprintf(stderr, "  [DUMPED_TEX] %s fmt=%d sw=%d bw=%d cbp=%08X\n", tpath, g_ds.tex_fmt, g_ds.tex_swizzle, g_ds.tex_bw, g_cbp);
        }
      }
    }
  }


  if (n) {
    if (!ds_draw.clear) {
      uint32_t fb = PSP_VRAM_BASE | (g_ge.fbp & (PSP_VRAM_SIZE - 1));
      /* Only record 2D UI quads drawn to the main display buffers (not offscreen RTTs) */
      if (fb == 0x04000000u || fb == 0x04088000u) {
        uint32_t taddr = ds_draw.tex_enable ? ds_draw.tex_addr : 0u;
        if ((int)type == PSP_PRIM_SPRITES) {
          for (uint32_t i = 0; i + 1 < n; i += 2) {
            psp_ui_sprites_add((float)v[i].x, (float)v[i].y,
                               (float)v[i + 1].x, (float)v[i + 1].y,
                               v[i].u, v[i].v,
                               taddr, v[i + 1].rgba);
          }
        } else if (((int)type == PSP_PRIM_TRIANGLE_STRIP || (int)type == PSP_PRIM_TRIANGLE_FAN) && n == 4) {
          int min_x = v[0].x, max_x = v[0].x;
          int min_y = v[0].y, max_y = v[0].y;
          for (int i = 1; i < 4; i++) {
            if (v[i].x < min_x) min_x = v[i].x;
            if (v[i].x > max_x) max_x = v[i].x;
            if (v[i].y < min_y) min_y = v[i].y;
            if (v[i].y > max_y) max_y = v[i].y;
          }
          psp_ui_sprites_add((float)min_x, (float)min_y,
                             (float)max_x, (float)max_y,
                             v[0].u, v[0].v,
                             taddr, v[0].rgba);
        }
      }
    }
    if (g_perf_on) {
      LARGE_INTEGER d0, d1;
      QueryPerformanceCounter(&d0);
      psp_render_current()->draw((int)type, v, (int)n, &ds_draw);
      QueryPerformanceCounter(&d1);
      g_perf_draw_ms += (double)(d1.QuadPart - d0.QuadPart) * 1000.0 / (double)g_perf_freq.QuadPart;
      g_perf_prims++;
    } else {
      psp_render_current()->draw((int)type, v, (int)n, &ds_draw);
    }
  }
}

/* The framebuffer is always in eDRAM. Games send FBP relative to it, so a high
 * byte of 0 is the norm, and an absolute 0x04xxxxxx folds to the same place.
 * Taken literally, 0x88000 is main RAM: for a vaddr-0 module, its own code. */
static uint32_t fb_vram(void) {
  return PSP_VRAM_BASE | (g_ge.fbp & (PSP_VRAM_SIZE - 1));
}

/* Walk a list until END/FINISH, the stall address, or a step budget.
 *
 * The budget is not paranoia: a list whose JUMP forms a cycle is a normal
 * intermediate state while the CPU is still writing, and without a bound a
 * malformed or partially-written list hangs the host with no diagnostic. */
static void run_list(ge_queue *q) {
  struct {
    uint32_t list;
    uint32_t offset;
  } stack[GE_STACK];
  int sp = 0;
  uint64_t budget = 1u << 22;

  g_ge.lists++;

  {
    uint32_t state = psp_read32(0x08DE0000 + 27580);
    static uint32_t s_last_battle_state = 0;
    if ((state == 31 || state == 29) && s_last_battle_state != 31 &&
        s_last_battle_state != 29) {
      if (psp_mem.vram)
        memset(psp_mem.vram, 0, PSP_VRAM_SIZE);
    }
    s_last_battle_state = state;
  }

  while (budget--) {
    while (q->stall && q->list == q->stall) {
#ifdef _WIN32
      if (g_async_ge) {
        LARGE_INTEGER s0, s1;
        if (g_perf_on) QueryPerformanceCounter(&s0);
        DWORD w = WaitForSingleObject(g_ge_stall_event, 50);
        if (g_perf_on) {
          QueryPerformanceCounter(&s1);
          g_perf_stall_ms += (double)(s1.QuadPart - s0.QuadPart) * 1000.0 / (double)g_perf_freq.QuadPart;
        }
        if (g_ge_shutdown_flag)
          return;
        if (!q->stall || q->list != q->stall) {
          break;
        }
        continue;
      }
#endif
      return; /* caught up to the CPU in sync mode */
    }

    uint32_t word = psp_read32(q->list);
    uint32_t cmd = word >> 24;
    uint32_t arg = word & 0x00FFFFFF;
    q->list += 4;
    g_ge.commands++;
    if (trace_frame())
      fprintf(stderr, "GE @%08X %02X %06X\n", q->list - 4, cmd, arg);

    switch (cmd) {
    case GE_NOP:
      break;

    case GE_PRIM: {
      uint32_t type = (arg >> 16) & 7;
      uint32_t count = arg & 0xFFFF;
      g_ge.prims[type]++;
      g_ge.vertices += count;
      draw_prim(type, count);
      break;
    }
    case GE_BEZIER:
    case GE_SPLINE:
      /* Patches expand to triangles on hardware; counted as their own
       * thing rather than folded into the triangle count. */
      g_ge.prims[3]++;
      break;

    case GE_JUMP:
      q->list = ((q->base | (arg & 0xFFFFFC)) + q->offset) & ~3u;
      break;
    case GE_CALL:
      if (sp < GE_STACK) {
        stack[sp].list = q->list;
        stack[sp].offset = q->offset;
        sp++;
      }
      q->list = ((q->base | (arg & 0xFFFFFC)) + q->offset) & ~3u;
      break;
    case GE_RET:
      if (sp > 0) {
        --sp;
        q->list = stack[sp].list;
        q->offset = stack[sp].offset;
      }
      break;
    case GE_BJUMP:
      /* Conditional on the bounding-box test, which needs geometry we do
       * not process. Not taking it means we walk the enclosed commands
       * rather than skipping them -- the conservative direction, since
       * skipping would under-report what the game drew. */
      break;

    case GE_END:
    case GE_FINISH:
      if (cmd == GE_FINISH)
        g_ge.finishes++;
      /* A finished list gives its slot back. Keeping it used meant the
       * ninth enqueue failed, and WTF then dropped 3,870 of 3,885
       * frames while running at full speed. */
      q->done = 1;
      q->used = 0;
      return;

    case GE_SIGNAL:
      /* Raises a callback on hardware. Callbacks are not delivered yet
       * (no scheduler), so this is recorded and ignored. */
      break;

    case GE_BASE:
      q->base = (arg & 0xFF0000) << 8;
      break;
    case GE_ORIGIN_ADDR:
      q->offset = q->list - 4;
      break;
    case GE_OFFSET_ADDR:
      q->offset = arg << 8;
      break;

    case GE_VTYPE:
      g_ge.vtype = arg;
      break;
    case GE_FBP:
      g_ge.fbp = (g_ge.fbp & 0xFF000000u) | arg;
      psp_render_current()->set_target(fb_vram(), g_ge.fbw, (int)g_psm);
      break;
    case GE_FBW:
      g_ge.fbw = arg & 0xFFFF;
      g_ge.fbp = (g_ge.fbp & 0x00FFFFFFu) | ((arg & 0xFF0000) << 8);
      psp_render_current()->set_target(fb_vram(), g_ge.fbw, (int)g_psm);
      break;

    case GE_PSM:
      g_psm = arg & 3;
      psp_render_current()->set_target(fb_vram(), g_ge.fbw, (int)g_psm);
      break;

    case GE_WMS:
      g_xf.wi = (int)(arg & 0xF);
      break;
    case GE_WORLD:
      if (g_xf.wi < 12)
        g_xf.world[g_xf.wi++] = f24(arg);
      break;
    case GE_VMS:
      g_xf.vi = (int)(arg & 0xF);
      break;
    case GE_VIEW:
      if (g_xf.vi < 12)
        g_xf.view[g_xf.vi++] = f24(arg);
      break;
    case GE_PMS:
      g_xf.pi = (int)(arg & 0xF);
      break;
    case GE_PROJ:
      if (g_xf.pi < 16)
        g_xf.proj[g_xf.pi++] = f24(arg);
      break;
    case GE_XSCALE:
      g_xf.xscale = f24(arg);
      break;
    case GE_YSCALE:
      g_xf.yscale = f24(arg);
      break;
    case GE_XPOS:
      g_xf.xpos = f24(arg);
      break;
    case GE_YPOS:
      g_xf.ypos = f24(arg);
      break;
    case GE_USCALE:
      g_xf.uscale = f24(arg);
      break;
    case GE_VSCALE:
      g_xf.vscale = f24(arg);
      break;
    case GE_UOFFSET:
      g_xf.uoff = f24(arg);
      break;
    case GE_VOFFSET:
      g_xf.voff = f24(arg);
      break;
    case GE_OFFSETX:
      g_xf.offx = (float)(arg & 0xFFFF) / 16.0f;
      break; /* 12.4 */
    case GE_OFFSETY:
      g_xf.offy = (float)(arg & 0xFFFF) / 16.0f;
      break;

    case GE_TME:
      g_ds.tex_enable = arg & 1;
      break;
    case GE_CTE:
      g_ds.ctest = arg & 1;
      break;
    case GE_ABE:
      g_ds.blend = arg & 1;
      break;
    case GE_ATE:
      g_ds.atest = arg & 1;
      break;
    case GE_STE:
      g_ds.stest = arg & 1;
      break;
    case GE_REGION1:
      g_reg_x0 = (int)(arg & 0x3FF);
      g_reg_y0 = (int)((arg >> 10) & 0x3FF);
      update_scissor_region();
      break;
    case GE_REGION2:
      g_reg_x1 = (int)(arg & 0x3FF);
      g_reg_y1 = (int)((arg >> 10) & 0x3FF);
      update_scissor_region();
      break;
    case GE_SHADE:
      g_ds.gouraud = arg & 1;
      break;
    case GE_AMC:
      g_material = (g_material & 0xFF000000u) | arg;
      break;
    case GE_AMA:
      g_material = (g_material & 0x00FFFFFFu) | ((arg & 0xFF) << 24);
      break;
    case GE_CLEAR:
      g_ds.clear = arg & 1;
      g_ds.clear_color = (arg >> 8) & 1;
      g_ds.clear_alpha = (arg >> 9) & 1;
      g_ds.clear_depth = (arg >> 10) & 1;
      break;

    /* Depth. The buffer is 16 bits per pixel in VRAM; ZBW carries the
     * address's high byte like FBW does. */
    case GE_ZTE:
      g_ds.ztest = arg & 1;
      break;
    case GE_ZTST:
      g_ds.zfunc = (int)(arg & 7);
      break;
    case GE_ZMSK:
      g_ds.zwrite = !(arg & 1);
      break;
    case GE_ZSCALE:
      g_xf.zscale = f24(arg);
      break;
    case GE_ZPOS:
      g_xf.zpos = f24(arg);
      break;
    case GE_ZBP:
    case GE_ZBW:
      if (cmd == GE_ZBP)
        g_zbp = arg;
      else
        g_zbw = arg;
      g_ds.zaddr = PSP_VRAM_BASE |
                   ((((g_zbw & 0xFF0000u) << 8) | g_zbp) & (PSP_VRAM_SIZE - 1));
      g_ds.zbw = (int)(g_zbw & 0xFFFF);
      break;

    /* TBP0 carries the low 24 bits and TBW0 bits 24-31 in its top byte. */
    case GE_TBP0:
      g_tbp = arg;
      g_ds.tex_addr = ((g_tbw & 0xFF0000u) << 8) | g_tbp;
      break;
    case GE_TBW0:
      g_tbw = arg;
      g_ds.tex_bw = (int)(arg & 0xFFFF);
      g_ds.tex_addr = ((g_tbw & 0xFF0000u) << 8) | g_tbp;
      break;
    case GE_TSIZE0:
      g_ds.tex_w = 1 << (arg & 0xF);
      g_ds.tex_h = 1 << ((arg >> 8) & 0xF);
      break;
    case GE_TMODE:
      g_ds.tex_swizzle = arg & 1;
      break;
    case GE_TPSM:
      g_ds.tex_fmt = (int)(arg & 0xF);
      break;
    case GE_TFILT:
      g_ds.tex_filter_min = arg & 1;
      g_ds.tex_filter_mag = (arg >> 8) & 1;
      break;
    case GE_TWRAP:
      g_ds.tex_clamp_u = arg & 1;
      g_ds.tex_clamp_v = (arg >> 8) & 1;
      break;
    case GE_TFUNC:
      g_ds.tex_func = (int)(arg & 7);
      g_ds.tex_alpha = (arg >> 8) & 1;
      g_ds.tex_double = (arg >> 16) & 1;
      break;
    case GE_TEC:
      g_ds.tex_env = arg;
      break;

    /* The CLUT is copied into the GE when CLOAD runs, so a game may
     * rewrite the memory afterwards. CBPH carries bits 24-27. */
    case GE_CBP:
      g_cbp = (g_cbp & 0xFF000000u) | arg;
      break;
    case GE_CBPH:
      g_cbp = (g_cbp & 0x00FFFFFFu) | ((arg & 0x0F0000u) << 8);
      break;
    case GE_CLOAD: {
      uint32_t n = (arg & 0x3F) * 32u;
      if (n > sizeof g_clut)
        n = sizeof g_clut;
      for (uint32_t i = 0; i < n; i++)
        g_clut[i] = psp_read8(g_cbp + i);
      break;
    }
    case GE_CMODE:
      g_ds.clut_fmt = (int)(arg & 3);
      g_ds.clut_shift = (int)((arg >> 2) & 0x1F);
      g_ds.clut_mask = (int)((arg >> 8) & 0xFF);
      g_ds.clut_start = (int)((arg >> 16) & 0x1F);
      break;

    case GE_SCISSOR1:
      g_sc_x0 = (int)(arg & 0x3FF);
      g_sc_y0 = (int)((arg >> 10) & 0x3FF);
      update_scissor_region();
      break;
    case GE_SCISSOR2:
      g_sc_x1 = (int)(arg & 0x3FF);
      g_sc_y1 = (int)((arg >> 10) & 0x3FF);
      update_scissor_region();
      break;

    case GE_STST:
      g_ds.stest_func = (int)(arg & 7);
      g_ds.stest_ref = (int)((arg >> 8) & 0xFF);
      g_ds.stest_mask = (int)((arg >> 16) & 0xFF);
      break;
    case GE_SOP:
      g_ds.sop_sfail = (int)(arg & 7);
      g_ds.sop_zfail = (int)((arg >> 8) & 7);
      g_ds.sop_zpass = (int)((arg >> 16) & 7);
      break;

    case GE_CTST:
      g_ds.ctest_func = (int)(arg & 3);
      break;
    case GE_CREF:
      g_ds.ctest_ref = arg & 0xFFFFFFu;
      break;
    case GE_CMSK:
      g_ds.ctest_mask = arg & 0xFFFFFFu;
      break;

    case GE_ATST:
      g_ds.atest_func = (int)(arg & 7);
      g_ds.atest_ref = (int)((arg >> 8) & 0xFF);
      g_ds.atest_mask = (int)((arg >> 16) & 0xFF);
      break;
    case GE_ALPHA:
      g_ds.blend_src = (int)(arg & 0xF);
      g_ds.blend_dst = (int)((arg >> 4) & 0xF);
      g_ds.blend_op = (int)((arg >> 8) & 0xF);
      break;
    case GE_SFIX:
      g_ds.blend_sfix = arg;
      break;
    case GE_DFIX:
      g_ds.blend_dfix = arg;
      break;

    case GE_TRXSBP:
      g_trx.sbp = (g_trx.sbp & 0xFF000000u) | arg;
      break;
    case GE_TRXSBW:
      g_trx.sbw = arg & 0xFFFFu;
      g_trx.sbp = (g_trx.sbp & 0x00FFFFFFu) | ((arg & 0xFF0000u) << 8);
      break;
    case GE_TRXDBP:
      g_trx.dbp = (g_trx.dbp & 0xFF000000u) | arg;
      break;
    case GE_TRXDBW:
      g_trx.dbw = arg & 0xFFFFu;
      g_trx.dbp = (g_trx.dbp & 0x00FFFFFFu) | ((arg & 0xFF0000u) << 8);
      break;
    case GE_TRXPOS:
      g_trx.sx = arg & 0x3FFu;
      g_trx.sy = (arg >> 10) & 0x3FFu;
      break;
    case GE_TRXDST:
      g_trx.dx = arg & 0x3FFu;
      g_trx.dy = (arg >> 10) & 0x3FFu;
      break;
    case GE_TRXSIZE:
      g_trx.w = (arg & 0x3FFu) + 1u;
      g_trx.h = ((arg >> 10) & 0x3FFu) + 1u;
      break;
    case GE_TRXSTART: {
      psp_render_current()->finish();
      const uint32_t bpp = (arg & 1u) ? 4u : 2u;
      const uint32_t row_bytes = g_trx.w * bpp;
      if (g_trx.sbp && g_trx.dbp && g_trx.w > 0 && g_trx.h > 0) {
        for (uint32_t y = 0; y < g_trx.h; y++) {
          uint32_t sa = g_trx.sbp + ((g_trx.sy + y) * g_trx.sbw + g_trx.sx) * bpp;
          uint32_t da = g_trx.dbp + ((g_trx.dy + y) * g_trx.dbw + g_trx.dx) * bpp;
          const void *sp_ptr = psp_mem_ptr(sa, row_bytes);
          void *dp_ptr = psp_mem_ptr(da, row_bytes);
          if (sp_ptr && dp_ptr) {
            memmove(dp_ptr, sp_ptr, row_bytes);
          } else if (bpp == 4u) {
            for (uint32_t x = 0; x < g_trx.w; x++)
              psp_write32(da + x * 4u, psp_read32(sa + x * 4u));
          } else {
            for (uint32_t x = 0; x < g_trx.w; x++)
              psp_write16(da + x * 2u, psp_read16(sa + x * 2u));
          }
        }
      }
      break;
    }

    case GE_VADDR:
      g_ge.vaddr = (q->base | (arg & 0xFFFFFF)) + q->offset;
      break;
    case GE_IADDR:
      g_ge.iaddr = (q->base | (arg & 0xFFFFFF)) + q->offset;
      break;

    default:
      if (light_cmd(cmd, arg))
        break;
      /* A real state command we do not decode individually. Counted --
       * and, for the first few, named. "240 commands not individually
       * decoded" hides whether the game is configuring a draw or just
       * poking state, which is the difference between a rendering bug
       * and a game that has not asked to render yet. */
      g_ge.unknown++;
      g_ge.op_count[cmd]++;
      g_ge.op_last[cmd] = arg;
      break;
    }
  }
}

/* ---- the calls ----------------------------------------------------------- */

#ifdef _WIN32
static DWORD WINAPI ge_worker_thread(LPVOID arg) {
  (void)arg;
  const char *pe = getenv("PSPRECOMP_PERF");
  int perf_on = (pe && pe[0] == '1');
  g_perf_on = perf_on;
  LARGE_INTEGER freq, last_rep;
  double acc_run_ms = 0.0;
  int acc_lists = 0;
  if (perf_on) {
    QueryPerformanceFrequency(&freq);
    g_perf_freq = freq;
    QueryPerformanceCounter(&last_rep);
  }
  while (!g_ge_shutdown_flag) {
    DWORD wait = WaitForSingleObject(g_ge_work_sem, 100);
    if (g_ge_shutdown_flag)
      break;
    if (wait != WAIT_OBJECT_0)
      continue;

    ge_queue *q = NULL;
    EnterCriticalSection(&g_ge_cs);
    if (g_queue[g_q_tail].used && !g_queue[g_q_tail].done) {
      q = &g_queue[g_q_tail];
      q->in_progress = 1;
    }
    LeaveCriticalSection(&g_ge_cs);

    if (!q)
      continue;

    LARGE_INTEGER t0, t1;
    if (perf_on) QueryPerformanceCounter(&t0);
    run_list(q);
    if (psp_render_current()->finish)
      psp_render_current()->finish();
    if (perf_on) {
      QueryPerformanceCounter(&t1);
      acc_run_ms += (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
      acc_lists++;
      double el = (double)(t1.QuadPart - last_rep.QuadPart) * 1000.0 / (double)freq.QuadPart;
      if (el >= 2000.0) {
        fprintf(stderr, "[GE_PERF] lists=%d prims=%d | ge_run=%.1fms (%.1f%%) | draw=%.1fms | stall=%.1fms\n",
                acc_lists, g_perf_prims, acc_run_ms, acc_run_ms * 100.0 / el,
                g_perf_draw_ms, g_perf_stall_ms);
        acc_run_ms = g_perf_draw_ms = g_perf_stall_ms = 0.0;
        acc_lists = g_perf_prims = 0;
        last_rep = t1;
      }
    }

    EnterCriticalSection(&g_ge_cs);
    q->done = 1;
    q->in_progress = 0;
    q->used = 0;
    g_q_tail = (g_q_tail + 1) % MAX_QUEUES;
    LONG remaining = InterlockedDecrement(&g_jobs_in_flight);
    if (remaining <= 0) {
      SetEvent(g_ge_idle_event);
    }
    LeaveCriticalSection(&g_ge_cs);
  }
  return 0;
}

void psp_ge_wait_idle(void) {
  if (g_async_ge && g_ge_idle_event) {
    WaitForSingleObject(g_ge_idle_event, INFINITE);
  }
}

void psp_ge_shutdown(void) {
  if (g_async_ge && g_ge_thread) {
    g_ge_shutdown_flag = 1;
    if (g_ge_work_sem)
      ReleaseSemaphore(g_ge_work_sem, 1, NULL);
    if (g_ge_stall_event)
      SetEvent(g_ge_stall_event);
    WaitForSingleObject(g_ge_thread, 1000);
    CloseHandle(g_ge_thread);
    CloseHandle(g_ge_work_sem);
    CloseHandle(g_ge_idle_event);
    CloseHandle(g_ge_stall_event);
    DeleteCriticalSection(&g_ge_cs);
    g_ge_thread = NULL;
    g_async_ge = 0;
  }
}
#else
void psp_ge_wait_idle(void) {}
void psp_ge_shutdown(void) {}
#endif

static ge_queue *find_queue(uint32_t id) {
  for (int i = 0; i < MAX_QUEUES; i++)
    if (g_queue[i].used && g_queue[i].id == id)
      return &g_queue[i];
  return NULL;
}

static void enqueue(int head) {
  /* (list, stall, cbid, arg) */
  (void)head;

#ifdef _WIN32
  if (g_async_ge) {
    ge_queue *q = NULL;
    EnterCriticalSection(&g_ge_cs);
    int next_head = (g_q_head + 1) % MAX_QUEUES;
    while (next_head == g_q_tail || g_queue[g_q_head].used) {
      LeaveCriticalSection(&g_ge_cs);
      WaitForSingleObject(g_ge_idle_event, 2);
      EnterCriticalSection(&g_ge_cs);
      next_head = (g_q_head + 1) % MAX_QUEUES;
    }

    q = &g_queue[g_q_head];
    memset(q, 0, sizeof *q);
    q->id = g_next_id++;
    q->list = psp_arg(0) & ~3u;
    q->stall = psp_arg(1) & ~3u;
    q->used = 1;
    q->done = 0;
    q->in_progress = 0;
    g_q_head = next_head;

    InterlockedIncrement(&g_jobs_in_flight);
    ResetEvent(g_ge_idle_event);

    LeaveCriticalSection(&g_ge_cs);

    ReleaseSemaphore(g_ge_work_sem, 1, NULL);
    psp_ret(q->id);
    return;
  }
#endif

  ge_queue *q = NULL;
  for (int i = 0; i < MAX_QUEUES; i++)
    if (!g_queue[i].used) {
      q = &g_queue[i];
      break;
    }
  if (!q) {
    psp_ret(SCE_KERNEL_ERROR_NO_MEMORY);
    return;
  }

  memset(q, 0, sizeof *q);
  q->id = g_next_id++;
  q->list = psp_arg(0) & ~3u;
  q->stall = psp_arg(1) & ~3u;
  q->used = 1;

  run_list(q);
  psp_ret(q->id);
}

static void hle_ListEnQueue(void) { enqueue(0); }
static void hle_ListEnQueueHead(void) { enqueue(1); }

static void hle_ListUpdateStallAddr(void) {
  uint32_t id = psp_arg(0);
  uint32_t stall = psp_arg(1) & ~3u;

#ifdef _WIN32
  if (g_async_ge) {
    EnterCriticalSection(&g_ge_cs);
    ge_queue *q = find_queue(id);
    if (q) {
      q->stall = stall;
      SetEvent(g_ge_stall_event);
      LeaveCriticalSection(&g_ge_cs);
      psp_ret(SCE_KERNEL_ERROR_OK);
      return;
    }
    LeaveCriticalSection(&g_ge_cs);
    psp_ret(id >= 0x00080000u && id < g_next_id ? SCE_KERNEL_ERROR_OK
                                                : SCE_KERNEL_ERROR_UNKNOWN_UID);
    return;
  }
#endif

  ge_queue *q = find_queue(id);
  if (!q) {
    psp_ret(id >= 0x00080000u && id < g_next_id ? SCE_KERNEL_ERROR_OK
                                                : SCE_KERNEL_ERROR_UNKNOWN_UID);
    return;
  }
  q->stall = stall;
  if (!q->done)
    run_list(q);
    if (psp_render_current()->finish)
      psp_render_current()->finish();
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_ListSync(void) {
#ifdef _WIN32
  if (g_async_ge) {
    uint32_t id = psp_arg(0);
    int sync = (int)psp_arg(1);
    if (sync == 0) {
      while (1) {
        EnterCriticalSection(&g_ge_cs);
        ge_queue *q = find_queue(id);
        int finished = (!q || q->done);
        LeaveCriticalSection(&g_ge_cs);
        if (finished)
          break;
        WaitForSingleObject(g_ge_idle_event, 2);
      }
      psp_ret(SCE_KERNEL_ERROR_OK);
    } else {
      EnterCriticalSection(&g_ge_cs);
      ge_queue *q = find_queue(id);
      int busy = (q && !q->done);
      LeaveCriticalSection(&g_ge_cs);
      psp_ret(busy ? 1 : 0);
    }
    return;
  }
#endif
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_DrawSync(void) {
#ifdef _WIN32
  if (g_async_ge) {
    int sync = (int)psp_arg(0);
    if (sync == 0) {
      WaitForSingleObject(g_ge_idle_event, INFINITE);
      psp_ret(SCE_KERNEL_ERROR_OK);
    } else {
      LONG inflight = InterlockedCompareExchange(&g_jobs_in_flight, 0, 0);
      psp_ret(inflight > 0 ? 1 : 0);
    }
    return;
  }
#endif
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_Break(void) { psp_ret(SCE_KERNEL_ERROR_OK); }
static void hle_Continue(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

static void hle_SetCallback(void) { psp_ret(0); }
static void hle_UnsetCallback(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

/* eDRAM is the GPU-visible VRAM window: 2 MB at 0x04000000. */
static void hle_EdramGetAddr(void) { psp_ret(PSP_VRAM_BASE); }
static void hle_EdramGetSize(void) { psp_ret(PSP_VRAM_SIZE); }

void psp_ge_register(void) {
  psp_hle_register(0xAB49E76A, "sceGe_user", "sceGeListEnQueue",
                   hle_ListEnQueue);
  psp_hle_register(0x1C0D95A6, "sceGe_user", "sceGeListEnQueueHead",
                   hle_ListEnQueueHead);
  psp_hle_register(0xE0D68148, "sceGe_user", "sceGeListUpdateStallAddr",
                   hle_ListUpdateStallAddr);
  psp_hle_register(0x03444EB4, "sceGe_user", "sceGeListSync", hle_ListSync);
  psp_hle_register(0xB287BD61, "sceGe_user", "sceGeDrawSync", hle_DrawSync);
  psp_hle_register(0xB448EC0D, "sceGe_user", "sceGeBreak", hle_Break);
  psp_hle_register(0x4C06E472, "sceGe_user", "sceGeContinue", hle_Continue);
  psp_hle_register(0xA4FC06A4, "sceGe_user", "sceGeSetCallback",
                   hle_SetCallback);
  psp_hle_register(0x05DB22CE, "sceGe_user", "sceGeUnsetCallback",
                   hle_UnsetCallback);
  psp_hle_register(0xE47E40E4, "sceGe_user", "sceGeEdramGetAddr",
                   hle_EdramGetAddr);
  psp_hle_register(0x1F6752AD, "sceGe_user", "sceGeEdramGetSize",
                   hle_EdramGetSize);
}
