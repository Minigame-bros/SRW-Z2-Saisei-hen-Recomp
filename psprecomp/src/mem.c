/* psprecomp — PSP memory map. See include/psprecomp/mem.h. */

#include "psprecomp/mem.h"
#include "psprecomp/dispatch.h"
#include "psprecomp/cpu.h"

#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

extern int psp_threadman_intr_disabled(void);

psp_memory psp_mem;
uint64_t   psp_mem_bad_access;

/* Watch writes to one address. "Which code writes this word" is a question
 * that came up repeatedly and could only be answered by guessing; the write
 * path is the one place that can answer it directly. */
static int g_mem_watch_active = 0;

static uint32_t g_wwatch;
static int g_whits;
void psp_mem_watch_write(uint32_t addr) {
    g_wwatch = addr;
    g_whits = 0;
    if (addr) g_mem_watch_active = 1;
}
int psp_mem_watch_hits(void) { return g_whits; }

/* Dynamic watchpoint for zero-writes to linked-list `next` pointers. */
#define LIST_WATCH_CAP 512
#define ZERO_RING_CAP  128

typedef struct {
    uint32_t addr;
    uint32_t fn;
    uint32_t ra;
    uint32_t caller;
    uint32_t tid;
    int      intr_off;
} zero_write_rec;

static uint32_t       g_list_watch[LIST_WATCH_CAP];
static volatile int   g_list_watch_n = 0;
static int            g_list_zero_hits = 0;
static zero_write_rec g_zero_ring[ZERO_RING_CAP];
static uint32_t       g_zero_ring_idx = 0;

#ifdef _WIN32
static SRWLOCK g_watch_lock = SRWLOCK_INIT;
#define WATCH_LOCK()   AcquireSRWLockExclusive(&g_watch_lock)
#define WATCH_UNLOCK() ReleaseSRWLockExclusive(&g_watch_lock)
static uint32_t cur_tid(void) { return (uint32_t)GetCurrentThreadId(); }
#else
#define WATCH_LOCK()   ((void)0)
#define WATCH_UNLOCK() ((void)0)
static uint32_t cur_tid(void) { return 0; }
#endif

void psp_mem_watch_list_add(uint32_t addr) {
    uint32_t a = addr & PSP_ADDR_MASK;
    if (a < PSP_RAM_BASE || a >= PSP_RAM_BASE + PSP_RAM_SIZE) return;
    g_mem_watch_active = 1;
    WATCH_LOCK();
    for (int i = 0; i < g_list_watch_n; i++) {
        if (g_list_watch[i] == a) {
            WATCH_UNLOCK();
            return;
        }
    }
    if (g_list_watch_n < LIST_WATCH_CAP) {
        g_list_watch[g_list_watch_n++] = a;
    }
    WATCH_UNLOCK();
}

static void note_zero_write32(uint32_t addr) {
    uint32_t a = addr & PSP_ADDR_MASK;
    if (a < 0x08800000u || a >= 0x09F00000u) return;

    uint32_t fn = psp_trace_last();
    uint32_t ra = psp_cpu.r[PSP_REG_RA];
    uint32_t caller = (psp_cpu.frame && psp_cpu.frame->ret) ? psp_cpu.frame->ret : 0;
    uint32_t tid = cur_tid();
    int intr_off = psp_threadman_intr_disabled();

    WATCH_LOCK();
    zero_write_rec *rec = &g_zero_ring[g_zero_ring_idx % ZERO_RING_CAP];
    rec->addr = a;
    rec->fn = fn;
    rec->ra = ra;
    rec->caller = caller;
    rec->tid = tid;
    rec->intr_off = intr_off;
    g_zero_ring_idx++;

    int matched = (a == 0x08E4E85Cu);
    if (!matched) {
        for (int i = 0; i < g_list_watch_n; i++) {
            if (g_list_watch[i] == a) {
                matched = 1;
                break;
            }
        }
    }
    if (matched && g_list_zero_hits < 32) {
        g_list_zero_hits++;
        fprintf(stderr,
                "[LIST-ZERO-WRITE #%d] write32(0) to 0x%08X | fn=0x%08X ra=0x%08X tid=%u intr_off=%d | calls",
                g_list_zero_hits, a, fn, ra, tid, intr_off);
        for (const psp_frame *f = psp_cpu.frame; f && f->ret; f = f->prev)
            fprintf(stderr, " 0x%08X", f->ret);
        fprintf(stderr, "\n");
        fflush(stderr);
    }
    WATCH_UNLOCK();
}

typedef struct {
    uint32_t addr;
    uint32_t val;
    uint8_t  width;
    uint32_t ra;
    uint32_t c0, c1, c2;
    uint32_t tid;
    int      intr_off;
} node_write_rec;

#define NODE_RING_CAP 64
static node_write_rec g_node_ring[NODE_RING_CAP];
static uint32_t       g_node_ring_idx = 0;

static void note_node_write(uint32_t addr, uint32_t val, uint32_t width) {
    uint32_t a = addr & PSP_ADDR_MASK;
    if ((a <= 0x08E4C844u && a + width > 0x08E4C834u) && g_list_zero_hits < 32) {
        if (val == 2 || val == 0 || ((val & PSP_ADDR_MASK) < 0x08800000u || (val & PSP_ADDR_MASK) >= 0x0A000000u)) {
            g_list_zero_hits++;
            fprintf(stderr, "[SENTINEL-C83C #%d] w%u to 0x%08X val=0x%08X | ra=0x%08X tid=%u\n",
                    g_list_zero_hits, width * 8, a, val, psp_cpu.r[PSP_REG_RA], cur_tid());
            fflush(stderr);
        }
    }
    if (a + width <= 0x08E4E858u || a >= 0x08E4E860u) return;

    uint32_t ra = psp_cpu.r[PSP_REG_RA];
    uint32_t c0 = 0, c1 = 0, c2 = 0;
    const psp_frame *f = psp_cpu.frame;
    if (f && f->ret) { c0 = f->ret; f = f->prev; }
    if (f && f->ret) { c1 = f->ret; f = f->prev; }
    if (f && f->ret) { c2 = f->ret; }
    uint32_t tid = cur_tid();
    int intr_off = psp_threadman_intr_disabled();

    WATCH_LOCK();
    node_write_rec *rec = &g_node_ring[g_node_ring_idx % NODE_RING_CAP];
    rec->addr = a;
    rec->val = val;
    rec->width = (uint8_t)width;
    rec->ra = ra;
    rec->c0 = c0;
    rec->c1 = c1;
    rec->c2 = c2;
    rec->tid = tid;
    rec->intr_off = intr_off;
    g_node_ring_idx++;

    /* Log immediately if writing to +4 (0x08E4E85C) with 0 or non-RAM value */
    int bad_next = (a <= 0x08E4E85Cu && a + width > 0x08E4E85Cu) &&
                   (width < 4 || val == 0 || ((val & PSP_ADDR_MASK) < 0x08800000u || (val & PSP_ADDR_MASK) >= 0x0A000000u));
    if (bad_next && g_list_zero_hits < 32) {
        g_list_zero_hits++;
        fprintf(stderr,
                "[NODE-WATCH #%d] w%u to 0x%08X val=0x%08X | ra=0x%08X tid=%u intr=%d | calls 0x%08X 0x%08X 0x%08X\n",
                g_list_zero_hits, width * 8, a, val, ra, tid, intr_off, c0, c1, c2);
        fflush(stderr);
    }
    WATCH_UNLOCK();
}

void psp_mem_watch_zero_dump(uint32_t target_addr) {
    uint32_t a = target_addr & PSP_ADDR_MASK;
    WATCH_LOCK();
    uint32_t total = g_node_ring_idx;
    uint32_t count = total < NODE_RING_CAP ? total : NODE_RING_CAP;
    fprintf(stderr, "[NODE-RING-DUMP] target=0x%08X (total writes to 0x08E4E858..5F=%u, showing last %u):\n",
            a, total, count);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t idx = (total - count + i) % NODE_RING_CAP;
        const node_write_rec *r = &g_node_ring[idx];
        fprintf(stderr, "  #%02u w%u addr=0x%08X val=0x%08X ra=0x%08X tid=%u intr=%d calls=0x%08X,0x%08X,0x%08X\n",
                i, r->width * 8, r->addr, r->val, r->ra, r->tid, r->intr_off, r->c0, r->c1, r->c2);
    }
    fflush(stderr);
    WATCH_UNLOCK();
}

static void note_write(uint32_t addr, uint32_t width) {
    if (!g_wwatch || addr + width <= g_wwatch || addr > g_wwatch) return;
    if (g_whits++ < 8)
    {
        fprintf(stderr, "write%u to 0x%08X (watch 0x%08X) from fn 0x%08X ra 0x%08X calls",
                width * 8, addr, g_wwatch, psp_trace_last(), psp_cpu.r[PSP_REG_RA]);
        /* The return sites of the guest calls in flight, innermost first:
         * the writer is the body that called the first of them. */
        for (const psp_frame *f = psp_cpu.frame; f && f->ret; f = f->prev)
            fprintf(stderr, " 0x%08X", f->ret);
        fprintf(stderr, " val=0x%08X (%.3f)\n", *(uint32_t *)psp_mem_ptr(g_wwatch, 4), *(float *)psp_mem_ptr(g_wwatch, 4));
    }
}

/* Watch reads of one address: "which code looks at this" is the question when
 * a value is right in memory and the game still does not act on it. A field
 * read every frame would repeat one name forever, so each distinct reading
 * function is printed once. */
static uint32_t g_rwatch;
static uint32_t g_rfns[16];
static int g_rfn_n;
void psp_mem_watch_read(uint32_t addr) {
    g_rwatch = addr;
    g_rfn_n = 0;
    if (addr) g_mem_watch_active = 1;
}

static void note_read(uint32_t addr, uint32_t width) {
    if (!g_rwatch || addr + width <= g_rwatch || addr > g_rwatch) return;
    uint32_t fn = psp_trace_last();
    for (int i = 0; i < g_rfn_n; i++) if (g_rfns[i] == fn) return;
    if (g_rfn_n < 16) {
        g_rfns[g_rfn_n++] = fn;
        fprintf(stderr, "read%u of 0x%08X (watch 0x%08X) from fn 0x%08X\n",
                width * 8, addr, g_rwatch, fn);
    }
}

/* Bad accesses were only ever counted, which says an initialiser went wrong
 * without saying which one. The addresses are what identify it, and there are
 * few enough of them (28 in the current run) to simply print. */
static void bad_access(uint32_t addr, int write, int width) {
    /* The first one matters most: everything after it may be cascade from a
     * register that was already wrong. Dump the whole file once. */
    if (psp_mem_bad_access == 0) {
        static const char *N[32] = {
            "zero","at","v0","v1","a0","a1","a2","a3","t0","t1","t2","t3",
            "t4","t5","t6","t7","s0","s1","s2","s3","s4","s5","s6","s7",
            "t8","t9","k0","k1","gp","sp","fp","ra" };
        fprintf(stderr, "\n--- first bad access: %s%d at 0x%08X (last fn 0x%08X) ---\n",
                write ? "write" : "read", width * 8, addr, psp_trace_last());
        for (int i = 0; i < 32; i += 4)
            fprintf(stderr, "  %-3s=0x%08X  %-3s=0x%08X  %-3s=0x%08X  %-3s=0x%08X\n",
                    N[i], psp_cpu.r[i], N[i+1], psp_cpu.r[i+1],
                    N[i+2], psp_cpu.r[i+2], N[i+3], psp_cpu.r[i+3]);
    }
    if (psp_mem_bad_access < 32)
        fprintf(stderr, "psprecomp: bad %s%d at 0x%08X (last fn 0x%08X)\n",
                write ? "write" : "read", width * 8, addr, psp_trace_last());
    psp_mem_bad_access++;
}

int psp_mem_init(void) {
    psp_mem.ram     = (uint8_t *)calloc(1, PSP_RAM_SIZE);
    psp_mem.vram    = (uint8_t *)calloc(1, PSP_VRAM_SIZE);
    psp_mem.scratch = (uint8_t *)calloc(1, PSP_SCRATCH_SIZE);
    if (!psp_mem.ram || !psp_mem.vram || !psp_mem.scratch) {
        psp_mem_free();
        return -1;
    }
    psp_mem_bad_access = 0;
    {
        const char *mw = getenv("PSPRECOMP_MEM_WATCH");
        g_mem_watch_active = (mw && mw[0] && mw[0] != '0') ? 1 : 0;
    }
    return 0;
}

void psp_mem_free(void) {
    free(psp_mem.ram);
    free(psp_mem.vram);
    free(psp_mem.scratch);
    psp_mem.ram = psp_mem.vram = psp_mem.scratch = NULL;
}

/* The loaded module image, for a PRX linked outside the RAM window. */
static uint8_t *g_module;
static uint32_t g_module_base, g_module_size;

int psp_mem_map_module(uint32_t base, uint32_t size) {
    free(g_module);
    g_module = (uint8_t *)calloc(1, size ? size : 1);
    if (!g_module) { g_module_size = 0; return -1; }
    g_module_base = base;
    g_module_size = size;
    return 0;
}

void *psp_mem_ptr(uint32_t addr, uint32_t size) {
    /* Collapse the three cache-behaviour mirrors onto one backing store. */
    const uint32_t a = addr & PSP_ADDR_MASK;

    /* Checked first: a module linked at 0 would otherwise fall through every
     * region test and read as unmapped. */
    if (g_module_size && a >= g_module_base && a < g_module_base + g_module_size) {
        uint32_t off = a - g_module_base;
        if (off + size > g_module_size) return NULL;
        return g_module + off;
    }

    if (a >= PSP_RAM_BASE && a < PSP_RAM_BASE + PSP_RAM_SIZE) {
        uint32_t off = a - PSP_RAM_BASE;
        if (off + size > PSP_RAM_SIZE) return NULL;   /* straddles the end */
        return psp_mem.ram + off;
    }
    if (a >= PSP_VRAM_BASE && a < PSP_VRAM_BASE + PSP_VRAM_SIZE) {
        uint32_t off = a - PSP_VRAM_BASE;
        if (off + size > PSP_VRAM_SIZE) return NULL;
        return psp_mem.vram + off;
    }
    if (a >= PSP_SCRATCH_BASE && a < PSP_SCRATCH_BASE + PSP_SCRATCH_SIZE) {
        uint32_t off = a - PSP_SCRATCH_BASE;
        if (off + size > PSP_SCRATCH_SIZE) return NULL;
        return psp_mem.scratch + off;
    }
    return NULL;
}

/* Reads of unmapped memory return 0 and are counted. Silently returning 0 is
 * what hardware roughly does, but a recompiled game should never be doing it
 * in a steady state — the counter is how you notice. */
#define READ_BODY(TYPE)                              \
    void *p = psp_mem_ptr(addr, (uint32_t)sizeof(TYPE)); \
    if (!p) { bad_access(addr, 0, (int)sizeof(TYPE)); return 0; }      \
    if (g_mem_watch_active) note_read(addr, (uint32_t)sizeof(TYPE));   \
    TYPE v;                                          \
    memcpy(&v, p, sizeof v);                         \
    return v;

uint8_t  psp_read8 (uint32_t addr) { READ_BODY(uint8_t)  }
uint16_t psp_read16(uint32_t addr) { READ_BODY(uint16_t) }
uint32_t psp_read32(uint32_t addr) { READ_BODY(uint32_t) }
float    psp_read_f32(uint32_t addr) { READ_BODY(float)  }

#define WRITE_BODY(TYPE)                             \
    void *p = psp_mem_ptr(addr, (uint32_t)sizeof(TYPE)); \
    if (!p) { bad_access(addr, 1, (int)sizeof(TYPE)); return; }         \
    memcpy(p, &val, sizeof(TYPE));                   \
    if (g_mem_watch_active) note_write(addr, (uint32_t)sizeof(TYPE));

void psp_write8 (uint32_t addr, uint8_t  val) {
    WRITE_BODY(uint8_t)
    if (g_mem_watch_active) note_node_write(addr, (uint32_t)val, 1);
}
void psp_write16(uint32_t addr, uint16_t val) {
    WRITE_BODY(uint16_t)
    if (g_mem_watch_active) note_node_write(addr, (uint32_t)val, 2);
}
void psp_write32(uint32_t addr, uint32_t val) {
    WRITE_BODY(uint32_t)
    if (g_mem_watch_active) {
        note_node_write(addr, val, 4);
        if (val == 0) note_zero_write32(addr);
    }
}
void psp_write_f32(uint32_t addr, float  val) { WRITE_BODY(float)    }

int psp_mem_write_block(uint32_t addr, const void *src, uint32_t len) {
    void *p = psp_mem_ptr(addr, len);
    if (!p) return -1;
    memcpy(p, src, len);
    if (g_mem_watch_active) {
        uint32_t a = addr & PSP_ADDR_MASK;
        if (a < 0x08E4E860u && a + len > 0x08E4E858u) {
            note_node_write(a, len >= 4 ? *(const uint32_t *)src : 0, len < 4 ? len : 4);
            fprintf(stderr, "[LIST-BLOCK-WRITE] write_block(0x%08X, len=%u) overlaps 0x08E4E858..5F | ra=0x%08X tid=%u\n",
                    a, len, psp_cpu.r[PSP_REG_RA], cur_tid());
            fflush(stderr);
        }
    }
    return 0;
}

int psp_mem_read_block(void *dst, uint32_t addr, uint32_t len) {
    void *p = psp_mem_ptr(addr, len);
    if (!p) return -1;
    memcpy(dst, p, len);
    return 0;
}
