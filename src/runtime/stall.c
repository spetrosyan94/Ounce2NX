/*
 * Stall report (see o2n/stall.h). Runs on the supervisor thread.
 *
 * Each game thread is paused only while its registers and frame chain are
 * copied (kernel calls and plain reads of memory that svcQueryMemory says
 * is readable; no locks), then resumed. The log lines are written after the
 * resume, so a paused thread that holds a lock cannot block the report.
 */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <switch.h>

#include "o2n/boot.h"
#include "o2n/config.h"
#include "o2n/cpuload.h"
#include "o2n/gate.h"
#include "o2n/gfx.h"
#include "o2n/log.h"
#include "o2n/reclaim.h"
#include "o2n/romfs_io.h"
#include "o2n/stall.h"
#include "o2n/starve.h"
#include "o2n/util.h"

#define STALL_FIRST_NS (15ull * 1000000000ull)
#define STALL_AGAIN_NS (60ull * 1000000000ull)
#define STALL_MAX_REPORTS 4
#define STALL_FRAMES 16
#define STALL_THREADS (O2N_GATE_MAX_THREADS + 1)
/* While the game presents: samples this long after its first frame. A game
   that keeps presenting one screen (a loop that does not move on) shows the
   same code in both. */
static uint64_t k_sample_ns[] = {12ull * 1000000000ull, 36ull * 1000000000ull};
#define STALL_SAMPLES (sizeof(k_sample_ns) / sizeof(k_sample_ns[0]))

void o2n_stall_set_samples(uint32_t s1, uint32_t s2)
{
    if (s1 && s2 > s1) {
        k_sample_ns[0] = s1 * 1000000000ull;
        k_sample_ns[1] = s2 * 1000000000ull;
    }
}

typedef struct {
    uint32_t handle;
    Result rc;
    uint64_t tid;
    int32_t prio;
    int32_t ideal;
    uint64_t mask;
    /* CPU time the thread has run so far (kernel ThreadTickCount, all
       cores), in system ticks; ~0 if not known. Two samples of one gap give
       how much of the wait a busy thread ran: all of it is work, much less
       is a thread kept off its core. */
    uint64_t cpu;
    uint64_t pc, lr, sp, fp, x[4], x19;
    uint32_t word;     /* the instruction at pc: an svc if the thread is in one */
    bool gate_args;    /* in o2n_svc_invoke: args holds the game's SVC arguments */
    uint64_t args[4];
    uint64_t game_lr; /* the game's x30 at its svc, 0 if not known */
    bool game_cs;     /* cs holds the game's x19..x28 at its svc */
    uint64_t cs[10];
    struct Dump *dump; /* memory behind cs, for a thread that sleeps */
    uint32_t nret;
    uint64_t ret[STALL_FRAMES];
} Snap;

/* A thread that sleeps in a loop polls something, and its registers point
   at it. For such threads, the words behind each of the game's x19..x28,
   and the first word behind each of those words that points at readable
   memory (an object's vtable, say). */
#define DUMP_WORDS 12
#define STALL_DUMPS 8
typedef struct Dump {
    uint16_t ok;               /* bit r: cs[r] was readable */
    uint16_t deref[10];        /* bit i: word i points at readable memory */
    uint64_t w[10][DUMP_WORDS];
    uint64_t d[10][DUMP_WORDS]; /* the first word behind w[r][i] */
} Dump;

static bool g_armed;
static uint32_t g_base_frames, g_last_frames;
static u64 g_last_change;
static uint32_t g_reports_this_stall, g_reports, g_samples;
static u64 g_first_frame;
static uint64_t g_prev_svc[0x100];
static uint64_t g_delta_svc[0x100];
static Snap g_snaps[STALL_THREADS];
static Dump g_dumps[STALL_DUMPS];
static uint32_t g_ndumps;

static bool pointer_like(uint64_t v, uint64_t size);

/* The profile's stall_dump expressions, and what each read in this report
   (from the first thread it applies to). A size above O2N_PEEK_SIZE_MAX is
   copied into `big` (allocated at boot) and written to stall-dumps.bin. */
typedef struct {
    bool done, ok;
    uint64_t tid;
    uint64_t addr;
    uint32_t failed_step;
    uint32_t words;  /* read */
    uint32_t deref;  /* bit i: w[i] pointed at readable memory */
    uint64_t w[O2N_PEEK_SIZE_MAX / 8];
    uint64_t d[O2N_PEEK_SIZE_MAX / 8];
    uint8_t *big;
    uint32_t big_read; /* bytes copied: up to the first unreadable page */
} PeekOut;
static O2nPeek g_peek[O2N_PEEK_MAX];
static uint32_t g_npeek;
static PeekOut g_peek_out[O2N_PEEK_MAX];
static uint8_t *g_peek_big[O2N_PEEK_MAX];
static bool g_dump_file_started;

#define DUMP_NAME "stall-dumps.bin" /* in o2n_log_dir() */
#define DUMP_MAGIC 0x444E324Fu /* "O2ND" */

/* One record of stall-dumps.bin, little-endian; the bytes read follow. */
typedef struct {
    uint32_t magic;
    uint32_t header_size;
    uint32_t report;
    uint32_t index; /* the stall_dump line, from 0 */
    uint64_t tid;
    uint64_t addr;
    uint32_t size;
    uint32_t read;
    char text[O2N_PEEK_TEXT_MAX];
} DumpRecord;
_Static_assert(sizeof(DumpRecord) == 0x68, "stall dump records are 0x68 bytes");

void o2n_stall_set_dumps(const O2nPeek *p, uint32_t n)
{
    g_npeek = n < O2N_PEEK_MAX ? n : O2N_PEEK_MAX;
    memcpy(g_peek, p, g_npeek * sizeof(*p));
    for (uint32_t i = 0; i < g_npeek; i++) {
        if (g_peek[i].size > O2N_PEEK_SIZE_MAX) {
            g_peek_big[i] = malloc(g_peek[i].size);
            if (!g_peek_big[i]) {
                O2N_ERR("stall: no memory for the %u bytes of dump %s; it is left out",
                        g_peek[i].size, g_peek[i].text);
            }
        }
    }
}

static bool peek_read(void *ctx, uint64_t addr, uint64_t *out)
{
    (void)ctx;
    if ((addr & 7) || !o2n_gate_readable(addr, 8)) {
        return false;
    }
    *out = *(const volatile uint64_t *)(uintptr_t)addr;
    return true;
}

/* The address <module>+<offset>, 0 if there is no such module. */
static uint64_t module_addr(const char *name, uint32_t off)
{
    for (uint32_t k = 0; k < g_o2n_gate.module_count; k++) {
        const O2nGateModule *m = &g_o2n_gate.modules[k];
        if (strcmp(m->name, name) == 0) {
            return m->start + off;
        }
    }
    return 0;
}

/* While the thread is paused. */
static void peek_thread(const Snap *s)
{
    for (uint32_t i = 0; i < g_npeek; i++) {
        const O2nPeek *p = &g_peek[i];
        PeekOut *o = &g_peek_out[i];
        /* At a svc only x19..x28 are known; other registers are for probes. */
        if (o->done || !o2n_peek_callee_saved(p) ||
            s->game_lr != module_addr(p->module, p->offset)) {
            continue;
        }
        memset(o, 0, sizeof(*o));
        o->done = true;
        o->tid = s->tid;
        o->ok = o2n_peek_eval(p, s->cs[p->reg - 19], peek_read, NULL, &o->addr, &o->failed_step);
        if (p->size > O2N_PEEK_SIZE_MAX) {
            /* Page by page, up to the first page that is not readable. */
            o->big = g_peek_big[i];
            for (uint32_t off = 0; o->ok && o->big && off < p->size;) {
                uint64_t a = o->addr + off;
                uint32_t n = 0x1000u - (uint32_t)(a & 0xFFF);
                if (n > p->size - off) {
                    n = p->size - off;
                }
                if (!o2n_gate_readable(a, n)) {
                    break;
                }
                memcpy(o->big + off, (const void *)(uintptr_t)a, n);
                off += n;
                o->big_read = off;
            }
            continue;
        }
        for (uint32_t k = 0; o->ok && k < p->size / 8; k++) {
            uint64_t x;
            if (!peek_read(NULL, o->addr + k * 8, &x)) {
                break;
            }
            o->w[k] = x;
            o->words = k + 1;
            if (pointer_like(x, 8)) {
                o->d[k] = *(const volatile uint64_t *)(uintptr_t)x;
                o->deref |= 1u << k;
            }
        }
    }
}

/* A large dump: one record appended to stall-dumps.bin (emptied at this
   run's first record). */
static void log_big(uint32_t i, const O2nPeek *p, const PeekOut *o)
{
    if (!o->big) {
        O2N_INFO("stall: dump %s (thread %lu): 0x%lx; no buffer for it", p->text,
                 (unsigned long)o->tid, (unsigned long)o->addr);
        return;
    }
    if (o2n_log_get_level() == O2N_LOG_OFF) {
        return; /* log_level off: no log files */
    }
    char path[O2N_PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", o2n_log_dir(), DUMP_NAME);
    FILE *f = fopen(path, g_dump_file_started ? "ab" : "wb");
    if (!f) {
        O2N_ERR("stall: cannot open %s for dump %s", path, p->text);
        return;
    }
    g_dump_file_started = true;
    fseek(f, 0, SEEK_END);
    long at = ftell(f);
    DumpRecord r;
    memset(&r, 0, sizeof(r));
    r.magic = DUMP_MAGIC;
    r.header_size = sizeof(r);
    r.report = g_reports + 1; /* as the log numbers it */
    r.index = i;
    r.tid = o->tid;
    r.addr = o->addr;
    r.size = p->size;
    r.read = o->big_read;
    o2n_strlcpy(r.text, p->text, sizeof(r.text));
    bool ok = fwrite(&r, sizeof(r), 1, f) == 1 &&
              (!o->big_read || fwrite(o->big, o->big_read, 1, f) == 1);
    ok = fclose(f) == 0 && ok;
    O2N_INFO("stall: dump %s (thread %lu): 0x%lx, %u of %u bytes readable; %s at +0x%lx of "
             "stall-dumps.bin%s",
             p->text, (unsigned long)o->tid, (unsigned long)o->addr, o->big_read, p->size,
             ok ? "record" : "a short record", (unsigned long)at, ok ? "" : " (write failed)");
}

static void log_peeks(void)
{
    char line[200];
    for (uint32_t i = 0; i < g_npeek; i++) {
        const O2nPeek *p = &g_peek[i];
        const PeekOut *o = &g_peek_out[i];
        if (!o->done) {
            O2N_INFO("stall: dump %s: no thread is there", p->text);
            continue;
        }
        if (!o->ok) {
            O2N_INFO("stall: dump %s (thread %lu): step %u could not load from 0x%lx", p->text,
                     (unsigned long)o->tid, o->failed_step + 1, (unsigned long)o->addr);
            continue;
        }
        if (p->size > O2N_PEEK_SIZE_MAX) {
            log_big(i, p, o);
            continue;
        }
        O2N_INFO("stall: dump %s (thread %lu): 0x%lx, %u of %u bytes readable", p->text,
                 (unsigned long)o->tid, (unsigned long)o->addr, o->words * 8, p->size);
        for (uint32_t i0 = 0; i0 < o->words; i0 += 4) {
            size_t len = (size_t)o2n_snprintf(line, sizeof(line), "+0x%02x:", i0 * 8);
            for (uint32_t k = i0; k < i0 + 4 && k < o->words && len < sizeof(line); k++) {
                char w[48], t[48] = "";
                o2n_gate_describe(o->w[k], w, sizeof(w));
                if (o->deref & (1u << k)) {
                    o2n_gate_describe(o->d[k], t, sizeof(t));
                }
                len += (size_t)o2n_snprintf(line + len, sizeof(line) - len, " %s%s%s", w,
                                            t[0] ? "=>" : "", t);
            }
            O2N_INFO("stall:   %s", line);
        }
    }
}

static bool pointer_like(uint64_t v, uint64_t size)
{
    return v >= 0x10000 && !(v & 7) && o2n_gate_readable(v, size);
}

/* While the thread is paused. */
static void dump_regs(const Snap *s, Dump *d)
{
    memset(d, 0, sizeof(*d));
    for (int r = 0; r < 10; r++) {
        uint64_t v = s->cs[r];
        if (!pointer_like(v, DUMP_WORDS * 8)) {
            continue;
        }
        d->ok |= (uint16_t)(1u << r);
        for (int i = 0; i < DUMP_WORDS; i++) {
            uint64_t x = ((const volatile uint64_t *)(uintptr_t)v)[i];
            d->w[r][i] = x;
            if (pointer_like(x, 8)) {
                d->d[r][i] = *(const volatile uint64_t *)(uintptr_t)x;
                d->deref[r] |= (uint16_t)(1u << i);
            }
        }
    }
}

static void snap_svc(void)
{
    for (unsigned n = 0; n < 0x100; n++) {
        uint64_t c = __atomic_load_n(&g_o2n_gate_stats.svc_by_num[n], __ATOMIC_RELAXED);
        g_delta_svc[n] = c - g_prev_svc[n];
        g_prev_svc[n] = c;
    }
}

void o2n_stall_arm(void)
{
    g_base_frames = g_last_frames = __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED);
    g_last_change = armGetSystemTick();
    snap_svc();
    __atomic_store_n(&g_armed, true, __ATOMIC_RELEASE); /* the relief's thread reads it */
}

static void snap_thread(Snap *s)
{
    svcGetThreadId(&s->tid, s->handle);
    s->prio = -1;
    svcGetThreadPriority(&s->prio, s->handle);
    s->ideal = -9;
    s->mask = 0;
    svcGetThreadCoreMask(&s->ideal, &s->mask, s->handle);
    if (R_FAILED(svcGetInfo(&s->cpu, InfoType_ThreadTickCount, s->handle, UINT64_MAX))) {
        s->cpu = ~0ull;
    }
    s->rc = svcSetThreadActivity(s->handle, ThreadActivity_Paused);
    if (R_FAILED(s->rc)) {
        return;
    }
    ThreadContext ctx;
    s->rc = svcGetThreadContext3(&ctx, s->handle);
    if (R_SUCCEEDED(s->rc)) {
        s->pc = ctx.pc.x;
        s->lr = ctx.lr;
        s->sp = ctx.sp;
        s->fp = ctx.fp;
        for (int i = 0; i < 4; i++) {
            s->x[i] = ctx.cpu_gprs[i].x;
        }
        s->x19 = ctx.cpu_gprs[19].x;
        /* A thread inside an SVC: the kernel reports pc at the svc
           instruction and x0..x18 as zero. */
        s->word = 0;
        if (!(s->pc & 3) && o2n_gate_readable(s->pc, 4)) {
            s->word = *(const volatile uint32_t *)(uintptr_t)s->pc;
        }
        /* In o2n_svc_invoke x19 points at the game's SVC registers. */
        uint64_t inv = (uint64_t)(uintptr_t)&o2n_svc_invoke;
        s->gate_args = s->pc >= inv && s->pc < inv + 0x40 + 0x80 * 8 &&
                       o2n_gate_readable(s->x19, 32);
        if (s->gate_args) {
            for (int i = 0; i < 4; i++) {
                s->args[i] = ((const volatile uint64_t *)(uintptr_t)s->x19)[i];
            }
        }
        /* The game's x30 at its svc instruction: the SVC site's stub pushes
           the game's x29 and x30 right above the trampoline's frame
           (O2nGateFrame, which x19 points at when the gate passed it on).
           It names the function that made the call, which the frame walk
           misses when that function keeps no frame record. Only an address
           in a game module is kept: x19 can point at a copy instead. */
        s->game_lr = 0;
        if (s->gate_args && o2n_gate_readable(s->x19 + sizeof(O2nGateFrame) + 8, 8)) {
            uint64_t v = *(const volatile uint64_t *)(uintptr_t)(s->x19 + sizeof(O2nGateFrame) +
                                                                  8);
            if (v >= g_o2n_gate.modules_start && v < g_o2n_gate.modules_end) {
                s->game_lr = v;
            }
        }
        /* With the game's lr found there, x19 is the trampoline's frame,
           which also holds the game's x19..x28. */
        s->game_cs = false;
        s->dump = NULL;
        if (s->game_lr &&
            o2n_gate_readable(s->x19 + offsetof(O2nGateFrame, cs), sizeof(s->cs))) {
            for (int i = 0; i < 10; i++) {
                s->cs[i] = ((const volatile uint64_t *)(uintptr_t)(
                    s->x19 + offsetof(O2nGateFrame, cs)))[i];
            }
            s->game_cs = true;
            bool sleeping = (s->word & 0xFFE0001Fu) == 0xD4000001u &&
                            ((s->word >> 5) & 0xFFFF) == 0x0B;
            if (sleeping && g_ndumps < STALL_DUMPS) {
                s->dump = &g_dumps[g_ndumps++];
                dump_regs(s, s->dump);
            }
            if (g_o2n_gfx.diagnostics) peek_thread(s);
        }
        uint64_t fp = ctx.fp;
        s->nret = 0;
        while (s->nret < STALL_FRAMES && fp && !(fp & 0xF) && o2n_gate_readable(fp, 16)) {
            const volatile uint64_t *fr = (const volatile uint64_t *)(uintptr_t)fp;
            uint64_t next = fr[0];
            s->ret[s->nret++] = fr[1];
            if (next <= fp) {
                break;
            }
            fp = next;
        }
    }
    svcSetThreadActivity(s->handle, ThreadActivity_Runnable);
}

static void log_snap(const Snap *s, const char *who)
{
    if (R_FAILED(s->rc)) {
        O2N_INFO("stall: %s thread %lu (handle 0x%x): not readable (0x%x; exited?)", who,
                 (unsigned long)s->tid, s->handle, s->rc);
        return;
    }
    char pc[48], lr[48], in[48] = "", regs[160];
    o2n_gate_describe(s->pc, pc, sizeof(pc));
    o2n_gate_describe(s->lr, lr, sizeof(lr));
    bool in_svc = (s->word & 0xFFE0001Fu) == 0xD4000001u;
    if (in_svc) {
        uint32_t n = (s->word >> 5) & 0xFFFF;
        o2n_snprintf(in, sizeof(in), " in svc %02x %s", n, o2n_gate_svc_name(n));
    }
    if (s->gate_args) {
        char glr[48] = "?";
        if (s->game_lr) {
            o2n_gate_describe(s->game_lr, glr, sizeof(glr));
        }
        o2n_snprintf(regs, sizeof(regs), "game args %lx %lx %lx %lx, game lr %s",
                     (unsigned long)s->args[0], (unsigned long)s->args[1],
                     (unsigned long)s->args[2], (unsigned long)s->args[3], glr);
    } else if (in_svc) {
        o2n_snprintf(regs, sizeof(regs), "x19 %lx", (unsigned long)s->x19);
    } else {
        o2n_snprintf(regs, sizeof(regs), "x0 %lx x1 %lx x2 %lx x3 %lx", (unsigned long)s->x[0],
                     (unsigned long)s->x[1], (unsigned long)s->x[2], (unsigned long)s->x[3]);
    }
    char cpu[32] = "cpu ?";
    if (s->cpu != ~0ull) {
        o2n_snprintf(cpu, sizeof(cpu), "cpu %lu ms",
                     (unsigned long)(armTicksToNs(s->cpu) / 1000000ull));
    }
    O2N_INFO("stall: %s thread %lu prio %d core %d/0x%lx %s: pc %s%s lr %s %s", who,
             (unsigned long)s->tid, (int)s->prio, (int)s->ideal, (unsigned long)s->mask, cpu, pc,
             in, lr, regs);
    char line[200];
    size_t len = 0;
    for (uint32_t i = 0; i < s->nret; i++) {
        char w[48];
        o2n_gate_describe(s->ret[i], w, sizeof(w));
        if (len + strlen(w) + 2 > 150) {
            line[len] = 0;
            O2N_INFO("stall:   %s", line);
            len = 0;
        }
        len += (size_t)o2n_snprintf(line + len, sizeof(line) - len, " %s", w);
    }
    if (len) {
        line[len] = 0;
        O2N_INFO("stall:   %s", line);
    }
    if (s->game_cs) {
        O2N_INFO("stall:   game x19..x28: %lx %lx %lx %lx %lx %lx %lx %lx %lx %lx",
                 (unsigned long)s->cs[0], (unsigned long)s->cs[1], (unsigned long)s->cs[2],
                 (unsigned long)s->cs[3], (unsigned long)s->cs[4], (unsigned long)s->cs[5],
                 (unsigned long)s->cs[6], (unsigned long)s->cs[7], (unsigned long)s->cs[8],
                 (unsigned long)s->cs[9]);
    }
    const Dump *d = s->dump;
    for (int r = 0; d && r < 10; r++) {
        if (!(d->ok & (1u << r))) {
            continue;
        }
        /* Four words a line: a word in a module by name; a word that points
           at readable memory followed by "=>" and the word there. */
        for (int i0 = 0; i0 < DUMP_WORDS; i0 += 4) {
            len = (size_t)o2n_snprintf(line, sizeof(line), "x%d+0x%02x:", 19 + r, i0 * 8);
            for (int i = i0; i < i0 + 4 && len < sizeof(line); i++) {
                char w[48], t[48] = "";
                o2n_gate_describe(d->w[r][i], w, sizeof(w));
                if (d->deref[r] & (1u << i)) {
                    o2n_gate_describe(d->d[r][i], t, sizeof(t));
                }
                len += (size_t)o2n_snprintf(line + len, sizeof(line) - len, " %s%s%s", w,
                                            t[0] ? "=>" : "", t);
            }
            line[len < sizeof(line) ? len : sizeof(line) - 1] = 0;
            O2N_INFO("stall:     %s", line);
        }
    }
}

/* The report's body; the caller logs its first line. */
static void report(void)
{
    /* The SVCs of the last status interval, largest first. */
    char line[200];
    size_t len = 0;
    bool taken[0x100] = {false};
    for (int k = 0; k < 10; k++) {
        int best = -1;
        for (int n = 0; n < 0x100; n++) {
            if (!taken[n] && g_delta_svc[n] && (best < 0 || g_delta_svc[n] > g_delta_svc[best])) {
                best = n;
            }
        }
        if (best < 0) {
            break;
        }
        taken[best] = true;
        len += (size_t)o2n_snprintf(line + len, sizeof(line) - len, " %02x %s %lu", best,
                                    o2n_gate_svc_name((uint32_t)best),
                                    (unsigned long)g_delta_svc[best]);
        if (len > 150) {
            break;
        }
    }
    line[len] = 0;
    O2N_INFO("stall: game SVCs in the last 5 s:%s", len ? line : " none");

    /* Only an idle mailbox: a call that overran would mark the service
       stuck, and graphics would stop for good. A game that keeps the
       service busy leaves it idle between its calls: up to 1 s for that. */
    uint32_t op = 0;
    for (int k = 0; k < 100 && o2n_gfx_busy(&op) && !o2n_gfx_stuck(); k++) {
        svcSleepThread(10000000);
    }
    if (o2n_gfx_busy(&op)) {
        O2N_INFO("stall: the graphics service mailbox is busy (last operation %u); no NVN "
                 "report",
                 op);
    } else {
        uint32_t rc = o2n_gfx_run(o2n_nvn_health, NULL, 20000);
        if (rc) {
            O2N_INFO("stall: the graphics service did not answer (0x%x)", rc);
        }
    }

    uint32_t handles[O2N_GATE_MAX_THREADS];
    uint32_t n = o2n_gate_threads(handles, O2N_GATE_MAX_THREADS);
    uint32_t svc_thread = o2n_gfx_service_handle();
    uint32_t total = 0;
    if (svc_thread) {
        g_snaps[total++].handle = svc_thread;
    }
    for (uint32_t i = 0; i < n && total < STALL_THREADS; i++) {
        g_snaps[total++].handle = handles[i];
    }
    g_ndumps = STALL_DUMPS; /* no memory dumps */
    memset(g_peek_out, 0, sizeof(g_peek_out));
    o2n_pause_lock(); /* not while a memory reclaim has the game paused */
    for (uint32_t i = 0; i < total; i++) {
        snap_thread(&g_snaps[i]);
    }
    o2n_pause_unlock();
    o2n_romfs_io_report();
    O2N_INFO("stall: %u game thread(s); each was paused only to copy its registers", n);
    for (uint32_t i = 0; i < total; i++) {
        log_snap(&g_snaps[i], svc_thread && i == 0 ? "graphics service" : "game");
        o2n_logfile_pump();
    }
    log_peeks();
}

/* --- freeze samples --------------------------------------------------------- */

/* At most GAP_WINDOW_SAMPLES in each GAP_WINDOW_FRAMES presented frames (so
   loading does not use them all up), and GAP_SAMPLES_MAX a run. */
#define GAP_SAMPLES_MAX 60u
#define GAP_WINDOW_SAMPLES 6u
#define GAP_WINDOW_FRAMES 600u
#define GAP_THREADS_SHOWN 12u
static const uint64_t k_gap_ms[] = {300, 1000, 3000};
#define GAP_STEPS (sizeof(k_gap_ms) / sizeof(k_gap_ms[0]))
static uint32_t g_gap_frames, g_gap_step, g_gap_samples, g_gap_no;
static uint32_t g_gap_win_frame, g_gap_win_used;
static u64 g_gap_since;
static uint64_t g_main_tid;

void o2n_stall_set_main(uint64_t tid)
{
    g_main_tid = tid;
}

/* A thread parked in a wait: idle unless it is the main or presenting one.
   SendSyncRequest (an IPC, file reads included) and the memory SVCs count
   as busy. */
static bool snap_waiting(const Snap *s)
{
    if ((s->word & 0xFFE0001Fu) != 0xD4000001u) {
        return false;
    }
    uint32_t n = (s->word >> 5) & 0xFFFF;
    return n == 0x0B || n == 0x18 || n == 0x1A || n == 0x1C || n == 0x34 || n == 0x43;
}

static void gap_sample(uint32_t gap, uint64_t ms, uint32_t frame)
{
    uint32_t handles[O2N_GATE_MAX_THREADS];
    uint32_t n = o2n_gate_threads(handles, O2N_GATE_MAX_THREADS);
    uint32_t svc_thread = o2n_gfx_service_handle();
    uint32_t total = 0;
    if (svc_thread) {
        g_snaps[total++].handle = svc_thread;
    }
    uint32_t first_game = total;
    for (uint32_t i = 0; i < n && total < STALL_THREADS; i++) {
        g_snaps[total++].handle = handles[i];
    }
    g_ndumps = STALL_DUMPS; /* no memory dumps in a short sample */
    const u64 t0 = armGetSystemTick();
    o2n_pause_lock();
    for (uint32_t i = 0; i < total; i++) {
        snap_thread(&g_snaps[i]);
    }
    o2n_pause_unlock();
    const uint64_t snap_us = armTicksToNs(armGetSystemTick() - t0) / 1000ull;
    uint64_t present_tid = __atomic_load_n(&g_o2n_gfx.present_tid, __ATOMIC_RELAXED);
    uint32_t busy = 0, sleeping = 0, shown = 0;
    for (uint32_t i = first_game; i < total; i++) {
        const Snap *s = &g_snaps[i];
        busy += R_SUCCEEDED(s->rc) && !snap_waiting(s);
        sleeping += R_SUCCEEDED(s->rc) && s->word == (0xD4000001u | (0x0Bu << 5));
    }
    O2N_INFO("stall: freeze sample: gap %u, no new frame for %lu ms after frame %u (uptime %lu "
             "ms); of %u game threads %u busy (not parked in a wait), %u in SleepThread; the "
             "snapshots took %lu us",
             gap, (unsigned long)ms, frame,
             (unsigned long)(armTicksToNs(armGetSystemTick()) / 1000000ull), total - first_game,
             busy, sleeping, (unsigned long)snap_us);
    for (uint32_t i = 0; i < total && shown < GAP_THREADS_SHOWN; i++) {
        const Snap *s = &g_snaps[i];
        bool is_service = i < first_game;
        bool is_main = g_main_tid && s->tid == g_main_tid;
        bool is_present = present_tid && s->tid == present_tid;
        if (R_FAILED(s->rc) || (!is_service && snap_waiting(s) && !is_main && !is_present)) {
            continue;
        }
        shown++;
        log_snap(s, is_service ? "graphics service"
                    : is_main  ? "main"
                    : is_present ? "presenting"
                                 : "busy");
    }
    o2n_logfile_pump();
}

/* --- freeze profile ---------------------------------------------------------- */

/* From PROF_FROM_MS into a frame, the game threads that are busy then are
   paused for a moment every 5 ms (registers and frame chain, as a freeze
   sample) and counted: the 64-byte block of its pc, its exact pc, its lr and
   the return addresses of the first PROF_DEPTH - 1 frames, each by depth.
   The exact pc says which instruction of a hot block the thread waits at (a
   load that misses the cache, or a long dependency chain). Counts are by
   depth because the outer frames of such a thread are the same in every
   sample and would fill an "anywhere on the stack" list. When no game thread
   is busy at the first look, the supervisor looks again every
   PROF_RETRY_MS until one is, up to PROF_RETRY_UNTIL_MS into the freeze
   (longer with nothing busy is a wait), so a thread that was in a short
   wait at the first look is not missed.

   Long frames in a row share one profile: it is logged once PROF_JOIN_FRAMES
   frames have passed without another long one. A game that does a long job
   in steps over several frames (a save, say) then gets one profile of the
   whole job instead of a few samples per frame. Threads found busy in a
   later long frame are added (at most PROF_THREADS). The threads already in
   it are sampled again in every later long frame. An open profile is also
   logged at the stop. */
#define PROF_THREADS 6u
#define PROF_SLOTS 8192u /* a power of two */
#define PROF_DEPTH 6u    /* lr and 5 frames */
#define PROF_EXACT (PROF_DEPTH + 1u) /* the kind of the exact pc */
#define PROF_SHOWN_PC 10u
#define PROF_SHOWN_RET 6u
#define PROF_EVERY_NS (5ull * 1000000ull)
#define PROF_MAX_SAMPLES 6000u /* 30 s of one freeze */
#define PROF_MAX_FREEZES 150u
#define PROF_RETRY_MS 100u
#define PROF_RETRY_UNTIL_MS 5000u /* no busy thread by then: a wait (file, GPU, HOME) */
#define PROF_FROM_MS 100u          /* a frame this long gets sampled */
#define PROF_JOIN_FRAMES 3u        /* frames without a long one that end a profile */
typedef struct {
    uint64_t addr;
    uint32_t n;
    uint8_t t;    /* thread slot */
    uint8_t kind; /* 0 the pc's 64-byte block, 1 + d the return address at depth d (0 lr),
                     PROF_EXACT the pc itself */
} ProfSlot;
static ProfSlot g_prof[PROF_SLOTS];
static uint32_t g_prof_handle[PROF_THREADS];
static uint64_t g_prof_tid[PROF_THREADS];
static uint32_t g_prof_nthreads, g_prof_samples[PROF_THREADS], g_prof_lost, g_prof_failed;
static uint32_t g_prof_freezes, g_prof_frame, g_prof_ticks;
static bool g_prof_on;   /* sampling now (in a long frame) */
static bool g_prof_open; /* a profile with samples not logged yet */
static u64 g_prof_start; /* when sampling began in this long frame */
static uint64_t g_prof_from_ms; /* the first long frame's age when sampling began */
static uint64_t g_prof_next_ms; /* the freeze's age at the next look for busy threads */
static uint64_t g_prof_ms;      /* ms sampled in the long frames before this one */
static uint32_t g_prof_long;    /* long frames joined in the open profile */
static uint32_t g_prof_end;     /* frame count when sampling last stopped */
/* Per thread slot: the CPU time it ran between two samples of the same long
   frame, and the time that passed (ticks). A thread that shares its core
   with another busy one at the same priority runs only part of the time. */
static uint32_t g_prof_period; /* sampling periods begun (one per long frame) */
static uint32_t g_prof_seen[PROF_THREADS]; /* the period of the slot's last sample */
static uint64_t g_prof_cpu0[PROF_THREADS], g_prof_tick0[PROF_THREADS];
static uint64_t g_prof_cpu[PROF_THREADS], g_prof_wall[PROF_THREADS];

/* Where the samples of a profile were, all its threads together, so that a
   freeze says how much of it was waits and gate work and how much the
   game's own: at an SVC (by number; blocked in the kernel, running in it, or
   woken and not yet back on a core), in the call gate (a runtime pc with the
   trampoline's return in its frame chain), elsewhere in the runtime (the
   NVN recorder and the like, called by the game), in the SDK, in the game
   (its modules and the profile's patch code), or elsewhere. The per-thread
   lines alone cannot say how the rest of the time split. */
enum { PCAT_SVC, PCAT_GATE, PCAT_RUNTIME, PCAT_SDK, PCAT_GAME, PCAT_OTHER, PCAT_N };
static uint32_t g_prof_cat[PCAT_N];
static uint32_t g_prof_svc_n[0x80];

static void prof_cat(uint64_t pc, const uint64_t *ret, uint32_t nret)
{
    uint64_t tab = (uint64_t)(uintptr_t)o2n_svc_table;
    if (pc >= tab && pc < tab + O2N_SVC_TABLE_BYTES) {
        g_prof_cat[PCAT_SVC]++;
        g_prof_svc_n[(pc - tab) / 8u]++;
        return;
    }
    if (pc >= g_o2n_self_start && pc < g_o2n_self_end) {
        uint64_t back = (uint64_t)(uintptr_t)o2n_svc_trampoline_ret;
        for (uint32_t i = 0; i < nret; i++) {
            if (ret[i] == back) {
                g_prof_cat[PCAT_GATE]++;
                return;
            }
        }
        g_prof_cat[PCAT_RUNTIME]++;
        return;
    }
    for (uint32_t k = 0; k < g_o2n_gate.module_count; k++) {
        const O2nGateModule *m = &g_o2n_gate.modules[k];
        if (pc >= m->start && pc < m->end) {
            g_prof_cat[strncmp(m->name, "sdk", 3) == 0 ? PCAT_SDK : PCAT_GAME]++;
            return;
        }
    }
    for (uint32_t k = 0; k < g_o2n_gate.hidden_count; k++) {
        const O2nGateModule *m = &g_o2n_gate.hidden[k];
        if (pc >= m->start && pc < m->end) {
            g_prof_cat[PCAT_GAME]++;
            return;
        }
    }
    g_prof_cat[(pc >= g_o2n_gate.cave_start && pc < g_o2n_gate.cave_end) ? PCAT_GAME
                                                                          : PCAT_OTHER]++;
}

/* The line of where all samples of the profile were (g_prof_cat). */
static void prof_cat_line(void)
{
    uint32_t all = 0;
    for (uint32_t i = 0; i < PCAT_N; i++) {
        all += g_prof_cat[i];
    }
    if (!all) {
        return;
    }
    /* The four SVCs with the most samples. */
    char svcs[160];
    size_t len = 0;
    svcs[0] = 0;
    bool taken[0x80] = {false};
    for (uint32_t shown = 0; shown < 4; shown++) {
        uint32_t best = 0x80;
        for (uint32_t n = 0; n < 0x80; n++) {
            if (!taken[n] && g_prof_svc_n[n] &&
                (best == 0x80 || g_prof_svc_n[n] > g_prof_svc_n[best])) {
                best = n;
            }
        }
        if (best == 0x80) {
            break;
        }
        taken[best] = true;
        len += (size_t)o2n_snprintf(svcs + len, sizeof(svcs) - len, "%s%s %u%%", len ? ", " : "",
                                    o2n_gate_svc_name(best),
                                    (unsigned)((uint64_t)g_prof_svc_n[best] * 100u / all));
        if (len >= sizeof(svcs) - 1) {
            break;
        }
    }
#define PCT(i) (unsigned)((uint64_t)g_prof_cat[i] * 100u / all)
    O2N_INFO("stall: freeze profile %u, all %u samples of its threads: at an SVC %u%% (%s), in "
             "the call gate %u%%, elsewhere in the runtime %u%% (the NVN recorder and the like), "
             "in the SDK %u%%, in the game %u%%, elsewhere %u%%",
             g_prof_freezes, all, PCT(PCAT_SVC), svcs[0] ? svcs : "none", PCT(PCAT_GATE),
             PCT(PCAT_RUNTIME), PCT(PCAT_SDK), PCT(PCAT_GAME), PCT(PCAT_OTHER));
#undef PCT
}

static void prof_add(uint8_t t, uint8_t kind, uint64_t addr)
{
    uint64_t h = ((addr >> 2) ^ ((uint64_t)t << 56) ^ ((uint64_t)kind << 59)) *
                 0x9E3779B97F4A7C15ull;
    uint32_t at = (uint32_t)(h >> 40);
    for (uint32_t i = 0; i < 32; i++) {
        ProfSlot *s = &g_prof[(at + i) & (PROF_SLOTS - 1)];
        if (!s->n) {
            s->addr = addr;
            s->t = t;
            s->kind = kind;
            s->n = 1;
            return;
        }
        if (s->addr == addr && s->t == t && s->kind == kind) {
            s->n++;
            return;
        }
    }
    g_prof_lost++;
}

/* The return addresses of the frame chain from fp, at most max. */
static uint32_t frame_walk(uint64_t fp, uint64_t *ret, uint32_t max)
{
    uint32_t n = 0;
    while (n < max && fp && !(fp & 0xF) && o2n_gate_readable(fp, 16)) {
        const volatile uint64_t *fr = (const volatile uint64_t *)(uintptr_t)fp;
        uint64_t next = fr[0];
        ret[n++] = fr[1];
        if (next <= fp) {
            break;
        }
        fp = next;
    }
    return n;
}

/* One log line of the most counted entries of thread slot t and kind in a
   table sorted most first: after the first skip of them, up to most, each
   with its share of total. False when there was none to show. */
static bool prof_line(const ProfSlot *tab, uint32_t slots, uint8_t t, uint8_t kind, uint32_t skip,
                      uint32_t most, uint32_t total, const char *what)
{
    char line[256];
    size_t len = 0;
    uint32_t shown = 0;
    for (uint32_t i = 0; i < slots && shown < most; i++) {
        const ProfSlot *s = &tab[i];
        if (!s->n || s->t != t || s->kind != kind) {
            continue;
        }
        if (skip) {
            skip--;
            continue;
        }
        char w[48];
        o2n_gate_describe(s->addr, w, sizeof(w));
        char item[72];
        o2n_snprintf(item, sizeof(item), "%s%s %u.%u%%", len ? ", " : "", w,
                     (unsigned)((uint64_t)s->n * 100u / total),
                     (unsigned)((uint64_t)s->n * 1000u / total % 10u));
        if (len + strlen(item) >= sizeof(line) - 1) {
            break;
        }
        memcpy(line + len, item, strlen(item) + 1);
        len += strlen(item);
        shown++;
    }
    if (len) {
        O2N_INFO("stall:   %s: %s", what, line);
    }
    return len != 0;
}

/* Pauses thread slot t, counts where it is, resumes it. */
static void prof_sample(uint32_t t)
{
    Handle h = g_prof_handle[t];
    uint64_t tid = 0;
    /* A thread that exited meanwhile: its handle may be closed or reused. */
    if (!h || R_FAILED(svcGetThreadId(&tid, h)) || tid != g_prof_tid[t]) {
        g_prof_handle[t] = 0;
        return;
    }
    if (R_FAILED(svcSetThreadActivity(h, ThreadActivity_Paused))) {
        g_prof_failed++;
        return;
    }
    uint64_t cpu = 0;
    if (R_SUCCEEDED(svcGetInfo(&cpu, InfoType_ThreadTickCount, h, UINT64_MAX))) {
        uint64_t now = armGetSystemTick();
        if (g_prof_seen[t] == g_prof_period && cpu >= g_prof_cpu0[t]) {
            g_prof_cpu[t] += cpu - g_prof_cpu0[t];
            g_prof_wall[t] += now - g_prof_tick0[t];
        }
        g_prof_seen[t] = g_prof_period;
        g_prof_cpu0[t] = cpu;
        g_prof_tick0[t] = now;
    }
    ThreadContext ctx;
    uint64_t ret[PROF_DEPTH];
    uint32_t nret = 0;
    uint64_t pc = 0;
    if (R_SUCCEEDED(svcGetThreadContext3(&ctx, h))) {
        pc = ctx.pc.x;
        ret[nret++] = ctx.lr;
        nret += frame_walk(ctx.fp, ret + nret, PROF_DEPTH - nret);
    }
    svcSetThreadActivity(h, ThreadActivity_Runnable);
    if (!pc) {
        g_prof_failed++;
        return;
    }
    g_prof_samples[t]++;
    prof_cat(pc, ret, nret);
    prof_add((uint8_t)t, 0, pc & ~63ull);
    prof_add((uint8_t)t, PROF_EXACT, pc);
    for (uint32_t i = 0; i < nret; i++) {
        if (ret[i]) {
            prof_add((uint8_t)t, (uint8_t)(1 + i), ret[i]);
        }
    }
}

/* From PROF_FROM_MS into a frame: the game threads not parked in a wait
   (one pause each), at most PROF_THREADS of them in a profile. ms: the
   freeze's age. In a profile still open (a long frame shortly after another)
   the threads already counted stay and new busy ones are added. */
static void prof_start(uint32_t frame, uint64_t ms)
{
    uint32_t handles[O2N_GATE_MAX_THREADS];
    uint32_t n = o2n_gate_threads(handles, O2N_GATE_MAX_THREADS);
    if (!g_prof_open) {
        memset(g_prof, 0, sizeof(g_prof));
        memset(g_prof_samples, 0, sizeof(g_prof_samples));
        memset(g_prof_cpu, 0, sizeof(g_prof_cpu));
        memset(g_prof_wall, 0, sizeof(g_prof_wall));
        memset(g_prof_cat, 0, sizeof(g_prof_cat));
        memset(g_prof_svc_n, 0, sizeof(g_prof_svc_n));
        g_prof_nthreads = g_prof_lost = g_prof_failed = 0;
        g_prof_ticks = 0;
        g_prof_ms = 0;
        g_prof_long = 0;
        g_prof_from_ms = ms;
        g_prof_frame = frame;
    }
    uint32_t busy = 0;
    o2n_pause_lock();
    for (uint32_t i = 0; i < n; i++) {
        Snap s;
        memset(&s, 0, sizeof(s));
        s.handle = handles[i];
        if (R_FAILED(svcSetThreadActivity(s.handle, ThreadActivity_Paused))) {
            continue;
        }
        ThreadContext ctx;
        if (R_SUCCEEDED(svcGetThreadContext3(&ctx, s.handle)) && !(ctx.pc.x & 3) &&
            o2n_gate_readable(ctx.pc.x, 4)) {
            s.word = *(const volatile uint32_t *)(uintptr_t)ctx.pc.x;
            if (!snap_waiting(&s)) {
                busy++;
                uint64_t tid = 0;
                svcGetThreadId(&tid, s.handle);
                bool known = false;
                for (uint32_t t = 0; t < g_prof_nthreads; t++) {
                    if (g_prof_tid[t] == tid) {
                        g_prof_handle[t] = s.handle; /* again, if it was dropped */
                        known = true;
                    }
                }
                if (!known && g_prof_nthreads < PROF_THREADS) {
                    g_prof_tid[g_prof_nthreads] = tid;
                    g_prof_handle[g_prof_nthreads++] = s.handle;
                }
            }
        }
        svcSetThreadActivity(s.handle, ThreadActivity_Runnable);
    }
    o2n_pause_unlock();
    /* Sampling starts once a thread is busy at a look. */
    g_prof_on = busy > 0;
    if (!g_prof_on) {
        return;
    }
    if (!g_prof_open) {
        g_prof_open = true;
        g_prof_freezes++;
    }
    g_prof_long++;
    g_prof_period++; /* from 1: a slot's first sample (seen 0) never matches */
    g_prof_start = armGetSystemTick();
}

/* Sampling stops at the frame that ends a long one; the profile stays open
   for the next long frame. */
static void prof_stop(uint32_t f)
{
    g_prof_on = false;
    g_prof_ms += armTicksToNs(armGetSystemTick() - g_prof_start) / 1000000ull;
    g_prof_end = f;
}

static int prof_cmp(const void *a, const void *b)
{
    const ProfSlot *x = a, *y = b;
    return x->n < y->n ? 1 : x->n > y->n ? -1 : 0;
}

static void prof_report(uint32_t frame)
{
    g_prof_on = false;
    g_prof_open = false;
    uint64_t ms = g_prof_ms;
    /* Most counted first; the table is reused for the next freeze. */
    qsort(g_prof, PROF_SLOTS, sizeof(g_prof[0]), prof_cmp);
    prof_cat_line();
    for (uint32_t t = 0; t < g_prof_nthreads; t++) {
        uint32_t total = g_prof_samples[t];
        if (!total) {
            continue;
        }
        O2N_INFO("stall: freeze profile %u (no frame after frame %u, until frame %u; %u long "
                 "frame(s) of %lu ms or more): thread %lu, %u samples in %lu ms (every %lu ms "
                 "from %lu ms into the first freeze; %u lost, %u not readable)",
                 g_prof_freezes, g_prof_frame, frame, g_prof_long,
                 (unsigned long)PROF_FROM_MS, (unsigned long)g_prof_tid[t], total,
                 (unsigned long)ms, (unsigned long)(PROF_EVERY_NS / 1000000ull),
                 (unsigned long)g_prof_from_ms, g_prof_lost, g_prof_failed);
        if (g_prof_wall[t]) {
            uint64_t cms = armTicksToNs(g_prof_cpu[t]) / 1000000ull;
            uint64_t wms = armTicksToNs(g_prof_wall[t]) / 1000000ull;
            O2N_INFO("stall:   thread %lu ran %lu ms of the %lu ms between its samples (%lu%%)",
                     (unsigned long)g_prof_tid[t], (unsigned long)cms, (unsigned long)wms,
                     (unsigned long)(wms ? cms * 100u / wms : 0));
        }
        for (uint8_t k = 0; k <= PROF_EXACT; k++) {
            /* The pc blocks, the exact pcs, then lr and the frames. */
            uint8_t kind = k == 0 ? 0 : k == 1 ? (uint8_t)PROF_EXACT : (uint8_t)(k - 1);
            uint32_t most = kind == 0 || kind == PROF_EXACT ? PROF_SHOWN_PC : PROF_SHOWN_RET;
            char what[24];
            if (kind == 0) {
                o2n_snprintf(what, sizeof(what), "pc (64-byte blocks)");
            } else if (kind == PROF_EXACT) {
                o2n_snprintf(what, sizeof(what), "pc (exact)");
            } else if (kind == 1) {
                o2n_snprintf(what, sizeof(what), "lr");
            } else {
                o2n_snprintf(what, sizeof(what), "frame %u", kind - 1);
            }
            prof_line(g_prof, PROF_SLOTS, (uint8_t)t, kind, 0, most, total, what);
        }
    }
    memset(g_prof, 0, sizeof(g_prof));
    o2n_logfile_pump();
}

static void prof_tick(void)
{
    if (!g_prof_on) {
        return;
    }
    if (g_prof_ticks >= PROF_MAX_SAMPLES) {
        return;
    }
    g_prof_ticks++;
    o2n_pause_lock();
    for (uint32_t t = 0; t < g_prof_nthreads; t++) {
        prof_sample(t);
    }
    o2n_pause_unlock();
}

/* --- play profile ------------------------------------------------------------ */

/* With the diagnostics setting, while the game presents: the graphics
   service thread, the presenting game thread and the PLAY_BUSY other game
   threads that ran the most CPU time in the window before are paused for a
   moment every PROF_EVERY_NS and counted as in a freeze profile (the 1 KiB region
   of the pc, its 64-byte block, the exact pc, lr and frames), with a
   profile of each every PLAY_FRAMES presented frames. A sample at an SVC
   instruction (a wait or another kernel call) counts by SVC number and,
   apart from the others, by its lr and first five frames: which wait or
   call it was, and who made it. The frames past the second are needed to
   tell, say, the service thread's waits for the game's fences from those
   for a screen image.
   This shows where the frame time goes when no core is full. The other busy
   game threads are for a game whose cores are all full: their samples away
   from an SVC are also counted by module, which tells the runtime's share
   (o2n: graphics calls, memory faults, SVC handling) from the game's. Not
   while a freeze profile samples. The addresses are module offsets (o2n+:
   the runtime, whose ELF names them). */
#define PLAY_BUSY 4u                  /* other game threads, busiest first */
#define PLAY_THREADS (2u + PLAY_BUSY) /* 0: service, 1: presenting, 2..: busy */
#define PLAY_SLOTS 16384u             /* a power of two */
#define PLAY_MODS 6u                  /* modules counted by name per thread */
#define PLAY_FRAMES 600u
#define PLAY_REGION (PROF_EXACT + 1u)
#define PLAY_SVC_RET (PLAY_REGION + 1u) /* + depth: lr and 5 frames of SVC samples */
_Static_assert(PLAY_SVC_RET + PROF_DEPTH <= 32u, "play_add keeps 5 bits of the kind");
#define PLAY_SVCS 0x80u
static ProfSlot g_play[PLAY_SLOTS];
static uint32_t g_play_samples[PLAY_THREADS], g_play_at_svc[PLAY_THREADS];
static uint32_t g_play_svc[PLAY_THREADS][PLAY_SVCS];
static uint32_t g_play_lost, g_play_failed, g_play_from;
static bool g_play_started;
static Handle g_play_game;
static uint64_t g_play_game_tid;
static bool g_play_file_started;
static u64 g_play_tick0;
static uint64_t g_play_cpu0[PLAY_THREADS];
static Handle g_play_busy[PLAY_THREADS]; /* slots 2.. */
static uint64_t g_play_busy_tid[PLAY_THREADS];
static O2nCpuTable g_play_seen;
/* Per thread slot: its samples away from an SVC by the module of the pc. */
static char g_play_mod[PLAY_THREADS][PLAY_MODS][12];
static uint32_t g_play_mod_n[PLAY_THREADS][PLAY_MODS], g_play_mod_other[PLAY_THREADS];

/* Counts a sample's pc by its module name (the text before the "+" of
   o2n_gate_describe; "other" outside the modules or past PLAY_MODS). */
static void play_mod(uint8_t t, uint64_t pc)
{
    char w[48];
    o2n_gate_describe(pc, w, sizeof(w));
    size_t n = strcspn(w, "+");
    if (!w[n] || n >= sizeof(g_play_mod[0][0])) {
        g_play_mod_other[t]++;
        return;
    }
    w[n] = 0;
    for (uint32_t k = 0; k < PLAY_MODS; k++) {
        if (!g_play_mod_n[t][k]) {
            o2n_strlcpy(g_play_mod[t][k], w, sizeof(g_play_mod[t][k]));
            g_play_mod_n[t][k] = 1;
            return;
        }
        if (strcmp(g_play_mod[t][k], w) == 0) {
            g_play_mod_n[t][k]++;
            return;
        }
    }
    g_play_mod_other[t]++;
}

static void play_add(uint8_t t, uint8_t kind, uint64_t addr)
{
    uint64_t h = ((addr >> 2) ^ ((uint64_t)t << 56) ^ ((uint64_t)kind << 59)) *
                 0x9E3779B97F4A7C15ull;
    uint32_t at = (uint32_t)(h >> 40);
    for (uint32_t i = 0; i < 32; i++) {
        ProfSlot *s = &g_play[(at + i) & (PLAY_SLOTS - 1)];
        if (!s->n) {
            s->addr = addr;
            s->t = t;
            s->kind = kind;
            s->n = 1;
            return;
        }
        if (s->addr == addr && s->t == t && s->kind == kind) {
            s->n++;
            return;
        }
    }
    g_play_lost++;
}

static uint64_t play_cpu(Handle h)
{
    uint64_t cpu = 0;
    if (!h || R_FAILED(svcGetInfo(&cpu, InfoType_ThreadTickCount, h, UINT64_MAX))) {
        return 0;
    }
    return cpu;
}

static void play_sample(uint8_t t, Handle h)
{
    if (R_FAILED(svcSetThreadActivity(h, ThreadActivity_Paused))) {
        g_play_failed++;
        return;
    }
    ThreadContext ctx;
    uint64_t ret[PROF_DEPTH];
    uint32_t nret = 0, word = 0;
    uint64_t pc = 0;
    if (R_SUCCEEDED(svcGetThreadContext3(&ctx, h))) {
        pc = ctx.pc.x;
        if (!(pc & 3) && o2n_gate_readable(pc, 4)) {
            word = *(const volatile uint32_t *)(uintptr_t)pc;
        }
        ret[nret++] = ctx.lr;
        nret += frame_walk(ctx.fp, ret + nret, PROF_DEPTH - nret);
    }
    svcSetThreadActivity(h, ThreadActivity_Runnable);
    if (!pc) {
        g_play_failed++;
        return;
    }
    g_play_samples[t]++;
    if ((word & 0xFFE0001Fu) == 0xD4000001u) {
        uint32_t n = (word >> 5) & 0xFFFF;
        g_play_at_svc[t]++;
        g_play_svc[t][n < PLAY_SVCS ? n : 0]++;
        for (uint32_t i = 0; i < nret; i++) {
            if (ret[i]) {
                play_add(t, (uint8_t)(PLAY_SVC_RET + i), ret[i]);
            }
        }
        return;
    }
    play_mod(t, pc);
    play_add(t, PLAY_REGION, pc & ~1023ull);
    play_add(t, 0, pc & ~63ull);
    play_add(t, PROF_EXACT, pc);
    for (uint32_t i = 0; i < nret; i++) {
        if (ret[i]) {
            play_add(t, (uint8_t)(1 + i), ret[i]);
        }
    }
}

/* Every 64-byte block of the window's samples, to sum by function (the log lines show only the most sampled): one
   "window" line per thread, then "<module>+0x<offset> <samples>" lines. The
   file is emptied at the run's first window. Stall thread. */
#define PLAY_NAME "play-profile.txt" /* in o2n_log_dir() */
static void play_file(uint32_t from, uint32_t to)
{
    if (o2n_log_get_level() == O2N_LOG_OFF) {
        return; /* log_level off: no log files */
    }
    char path[O2N_PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", o2n_log_dir(), PLAY_NAME);
    FILE *f = fopen(path, g_play_file_started ? "a" : "w");
    if (!f) {
        return;
    }
    g_play_file_started = true;
    for (uint32_t t = 0; t < PLAY_THREADS; t++) {
        fprintf(f, "window frames %u-%u thread %u samples %u at_svc %u tid %lu\n", from, to, t,
                g_play_samples[t], g_play_at_svc[t],
                (unsigned long)(t >= 2 ? g_play_busy_tid[t] : 0));
        for (uint32_t i = 0; i < PLAY_SLOTS; i++) {
            const ProfSlot *s = &g_play[i];
            if (s->n && s->t == t && s->kind == 0) {
                char w[48];
                o2n_gate_describe(s->addr, w, sizeof(w));
                fprintf(f, "%s %u\n", w, s->n);
            }
        }
    }
    fclose(f);
}

/* The handle of thread slot t (0 when there is none). */
static Handle play_handle(uint32_t t)
{
    return t == 0 ? o2n_gfx_service_handle() : t == 1 ? g_play_game : g_play_busy[t];
}

/* One line: thread slot t's samples away from an SVC by module, most first. */
static void play_mod_line(uint32_t t)
{
    uint32_t run = g_play_samples[t] - g_play_at_svc[t];
    if (!run) {
        return;
    }
    char line[192];
    size_t len = 0;
    bool used[PLAY_MODS] = {false};
    for (uint32_t i = 0; i < PLAY_MODS; i++) {
        uint32_t best = PLAY_MODS;
        for (uint32_t k = 0; k < PLAY_MODS; k++) {
            if (!used[k] && g_play_mod_n[t][k] &&
                (best == PLAY_MODS || g_play_mod_n[t][k] > g_play_mod_n[t][best])) {
                best = k;
            }
        }
        if (best == PLAY_MODS) {
            break;
        }
        used[best] = true;
        o2n_snprintf(line + len, sizeof(line) - len, "%s%s %u%%", len ? ", " : "",
                     g_play_mod[t][best],
                     (unsigned)((uint64_t)g_play_mod_n[t][best] * 100u / run));
        len = strlen(line);
    }
    if (g_play_mod_other[t]) {
        o2n_snprintf(line + len, sizeof(line) - len, "%sother %u%%", len ? ", " : "",
                     (unsigned)((uint64_t)g_play_mod_other[t] * 100u / run));
    }
    O2N_INFO("stall:   samples away from an SVC (%u) by module: %s", run, line);
}

static void play_report(uint32_t from, uint32_t to)
{
    static const char *const who[2] = {"the graphics service thread",
                                       "the presenting game thread"};
    Handle hs[PLAY_THREADS];
    for (uint32_t t = 0; t < PLAY_THREADS; t++) {
        hs[t] = play_handle(t);
    }
    uint64_t wall = armGetSystemTick() - g_play_tick0;
    qsort(g_play, PLAY_SLOTS, sizeof(g_play[0]), prof_cmp);
    for (uint32_t t = 0; t < PLAY_THREADS; t++) {
        uint32_t total = g_play_samples[t];
        if (!total) {
            continue;
        }
        uint64_t cpu = play_cpu(hs[t]);
        uint32_t ran = cpu >= g_play_cpu0[t] && g_play_cpu0[t] && wall
                           ? (uint32_t)((cpu - g_play_cpu0[t]) * 100u / wall)
                           : 0;
        /* The SVCs it was found at, most first (up to 4). */
        char svcs[96];
        size_t len = 0;
        svcs[0] = 0;
        bool used[PLAY_SVCS] = {false};
        for (uint32_t k = 0; k < 4; k++) {
            uint32_t best = PLAY_SVCS;
            for (uint32_t n = 0; n < PLAY_SVCS; n++) {
                if (!used[n] && g_play_svc[t][n] &&
                    (best == PLAY_SVCS || g_play_svc[t][n] > g_play_svc[t][best])) {
                    best = n;
                }
            }
            if (best == PLAY_SVCS) {
                break;
            }
            used[best] = true;
            o2n_snprintf(svcs + len, sizeof(svcs) - len, "%s0x%x %u%%", len ? ", " : "",
                         best, (unsigned)((uint64_t)g_play_svc[t][best] * 100u / total));
            len = strlen(svcs);
        }
        char name[64];
        if (t < 2) {
            o2n_strlcpy(name, who[t], sizeof(name));
        } else {
            s32 prio = -1;
            svcGetThreadPriority(&prio, hs[t]);
            o2n_snprintf(name, sizeof(name), "game thread %lu (priority %d, busy #%u)",
                         (unsigned long)g_play_busy_tid[t], prio, t - 1);
        }
        O2N_INFO("stall: play profile, frames %u-%u: %s ran %u%% of the time; %u samples every "
                 "%lu ms, %u%% at an SVC (%s; 0: number 0x%x or more); %u lost, %u not "
                 "readable",
                 from, to, name, ran, total, (unsigned long)(PROF_EVERY_NS / 1000000ull),
                 (unsigned)((uint64_t)g_play_at_svc[t] * 100u / total), len ? svcs : "none",
                 PLAY_SVCS, g_play_lost, g_play_failed);
        play_mod_line(t);
        uint8_t tt = (uint8_t)t;
        prof_line(g_play, PLAY_SLOTS, tt, PLAY_REGION, 0, 10, total, "pc (1 KiB regions)");
        prof_line(g_play, PLAY_SLOTS, tt, PLAY_REGION, 10, 10, total, "pc (1 KiB regions, on)");
        prof_line(g_play, PLAY_SLOTS, tt, 0, 0, 10, total, "pc (64-byte blocks)");
        prof_line(g_play, PLAY_SLOTS, tt, 0, 10, 10, total, "pc (64-byte blocks, on)");
        prof_line(g_play, PLAY_SLOTS, tt, PROF_EXACT, 0, 10, total, "pc (exact)");
        prof_line(g_play, PLAY_SLOTS, tt, 1, 0, 10, total, "lr");
        prof_line(g_play, PLAY_SLOTS, tt, 2, 0, 8, total, "frame 1");
        prof_line(g_play, PLAY_SLOTS, tt, 3, 0, 8, total, "frame 2");
        prof_line(g_play, PLAY_SLOTS, tt, 4, 0, 8, total, "frame 3");
        prof_line(g_play, PLAY_SLOTS, tt, PLAY_SVC_RET, 0, 8, total, "at an SVC, lr");
        prof_line(g_play, PLAY_SLOTS, tt, PLAY_SVC_RET + 1, 0, 8, total, "at an SVC, frame 1");
        prof_line(g_play, PLAY_SLOTS, tt, PLAY_SVC_RET + 2, 0, 8, total, "at an SVC, frame 2");
        prof_line(g_play, PLAY_SLOTS, tt, PLAY_SVC_RET + 3, 0, 8, total, "at an SVC, frame 3");
        prof_line(g_play, PLAY_SLOTS, tt, PLAY_SVC_RET + 4, 0, 8, total, "at an SVC, frame 4");
        prof_line(g_play, PLAY_SLOTS, tt, PLAY_SVC_RET + 5, 0, 8, total, "at an SVC, frame 5");
    }
    play_file(from, to);
    o2n_logfile_pump();
}

/* Slots 2..: the game threads, other than the presenting one, that ran the
   most CPU time since the last pick (at the first, since they began). */
static void play_pick_busy(void)
{
    uint32_t handles[O2N_GATE_MAX_THREADS];
    uint32_t n = o2n_gate_threads(handles, O2N_GATE_MAX_THREADS);
    O2nTopItem top[PLAY_BUSY];
    uint32_t ntop = 0;
    o2n_cpu_begin(&g_play_seen);
    for (uint32_t i = 0; i < n; i++) {
        u64 tid = 0, cpu = 0;
        if (R_FAILED(svcGetThreadId(&tid, handles[i])) ||
            R_FAILED(svcGetInfo(&cpu, InfoType_ThreadTickCount, handles[i], UINT64_MAX))) {
            continue;
        }
        uint64_t d = o2n_cpu_delta(&g_play_seen, tid, cpu);
        if (d && tid != g_play_game_tid) {
            o2n_top_add(top, PLAY_BUSY, &ntop, tid, d, handles[i]);
        }
    }
    for (uint32_t t = 2; t < PLAY_THREADS; t++) {
        g_play_busy[t] = t - 2 < ntop ? (Handle)top[t - 2].extra : 0;
        g_play_busy_tid[t] = t - 2 < ntop ? top[t - 2].id : 0;
    }
}

/* A window begins: counts cleared, busy threads picked, CPU times noted. */
static void play_begin(uint32_t f)
{
    memset(g_play, 0, sizeof(g_play));
    memset(g_play_samples, 0, sizeof(g_play_samples));
    memset(g_play_at_svc, 0, sizeof(g_play_at_svc));
    memset(g_play_svc, 0, sizeof(g_play_svc));
    memset(g_play_mod_n, 0, sizeof(g_play_mod_n));
    memset(g_play_mod_other, 0, sizeof(g_play_mod_other));
    g_play_lost = g_play_failed = 0;
    g_play_from = f;
    play_pick_busy();
    g_play_tick0 = armGetSystemTick();
    for (uint32_t t = 0; t < PLAY_THREADS; t++) {
        g_play_cpu0[t] = play_cpu(play_handle(t));
    }
    g_play_started = true;
}

/* True while thread slot t >= 2 still names the thread picked for it. */
static bool play_busy_ok(uint32_t t)
{
    u64 tid = 0;
    return g_play_busy[t] && R_SUCCEEDED(svcGetThreadId(&tid, g_play_busy[t])) &&
           tid == g_play_busy_tid[t];
}

/* The presenting game thread's handle, found again when another thread
   presents or the one found ended. */
static void play_find_game(void)
{
    uint64_t want = __atomic_load_n(&g_o2n_gfx.present_tid, __ATOMIC_RELAXED);
    uint64_t tid = 0;
    if (g_play_game && want == g_play_game_tid &&
        R_SUCCEEDED(svcGetThreadId(&tid, g_play_game)) && tid == want) {
        return;
    }
    g_play_game = 0;
    g_play_game_tid = want;
    uint32_t handles[O2N_GATE_MAX_THREADS];
    uint32_t n = o2n_gate_threads(handles, O2N_GATE_MAX_THREADS);
    for (uint32_t i = 0; want && i < n; i++) {
        if (R_SUCCEEDED(svcGetThreadId(&tid, handles[i])) && tid == want) {
            g_play_game = handles[i];
            g_play_cpu0[1] = play_cpu(g_play_game);
            return;
        }
    }
}

static void play_tick(uint32_t f)
{
    if (!g_o2n_gfx.diagnostics || g_prof_on) {
        return;
    }
    uint32_t frame = f - g_base_frames;
    if (!g_play_started) {
        play_find_game();
        play_begin(frame);
    } else if (frame - g_play_from >= PLAY_FRAMES) {
        play_report(g_play_from + 1, frame);
        play_find_game();
        play_begin(frame);
    }
    play_find_game();
    Handle hs = o2n_gfx_service_handle();
    o2n_pause_lock();
    if (hs) {
        play_sample(0, hs);
    }
    if (g_play_game) {
        play_sample(1, g_play_game);
    }
    for (uint32_t t = 2; t < PLAY_THREADS; t++) {
        if (play_busy_ok(t)) {
            play_sample((uint8_t)t, g_play_busy[t]);
        }
    }
    o2n_pause_unlock();
}

/* --- starvation relief ------------------------------------------------------- */

/* The console runs the threads a game pins to cores 3 and up beside the ones
   on cores 0 to 2. Here they share a core, and Horizon runs the highest
   priority on a core and never time-slices (gfx.c boost_caller). A game
   thread that spins for a lock then keeps its core from the thread the lock
   waits for. For example, workers spin for a heap's spinlock, its holder
   waits for a mutex, and the thread the kernel handed that mutex to never
   runs, below a spinner on its core (a core of its own on the console).
   So while no frame comes, the game threads that ran
   nearly all of the time since the last look are paused together for
   RELIEF_PAUSE_NS, and every other thread gets its core. A thread that
   computes for long loses a tenth of its time at first, up to a third when
   the frame lasts, and only in a frame of RELIEF_FROM_MS or more.
   The first look (it notes the CPU times) comes RELIEF_EVERY_NS before
   RELIEF_FROM_MS, so a stall gets its first pause at RELIEF_FROM_MS (up to
   RELIEF_EVERY_NS later: the relief's thread sees a frame's start within
   that). The pause doubles every RELIEF_GROW_AFTER pauses, so a chain of
   waiting threads gets more of each pause sooner. */
#define RELIEF_FROM_MS 80u
#define RELIEF_EVERY_NS 20000000ull
#define RELIEF_FIRST_LOOK_MS (RELIEF_FROM_MS - (unsigned)(RELIEF_EVERY_NS / 1000000ull))
#define RELIEF_PAUSE_NS 2000000ll
#define RELIEF_PAUSE_MAX_NS 10000000ll
#define RELIEF_GROW_AFTER 3u /* pauses in a frame before the pause doubles */
#define RELIEF_LINES 8u

static uint32_t g_rl_handle[O2N_GATE_MAX_THREADS];
static u64 g_rl_cpu[O2N_GATE_MAX_THREADS];
static uint32_t g_rl_n, g_rl_lines, g_rl_run;
static u64 g_rl_at; /* the end of the last look in this frame; 0: none yet */
static bool g_rl_told;
static uint64_t g_rl_pauses, g_rl_frames;

static u64 relief_cpu(uint32_t h)
{
    u64 cpu = 0;
    return R_FAILED(svcGetInfo(&cpu, InfoType_ThreadTickCount, h, UINT64_MAX)) ? UINT64_MAX : cpu;
}

/* One look at the threads h[0..n): those that ran three quarters or more of
   the time since the last look ended are paused for `pause_ns`, and the CPU
   times for the next look are read after it. Returns how many; the first
   look only notes the CPU times. */
static uint32_t relief_look(const uint32_t *h, uint32_t n, s64 pause_ns)
{
    static uint32_t held[O2N_GATE_MAX_THREADS];
    static u64 cpu[O2N_GATE_MAX_THREADS];
    const u64 now = armGetSystemTick();
    const u64 span = g_rl_at ? now - g_rl_at : 0;
    uint32_t holds = 0, paused = 0;
    for (uint32_t i = 0; i < n; i++) {
        cpu[i] = relief_cpu(h[i]);
        uint32_t k = i < g_rl_n && g_rl_handle[i] == h[i] ? i : 0;
        while (k < g_rl_n && g_rl_handle[k] != h[i]) {
            k++;
        }
        if (span && cpu[i] != UINT64_MAX && k < g_rl_n && g_rl_cpu[k] != UINT64_MAX &&
            (cpu[i] - g_rl_cpu[k]) * 4 >= span * 3) {
            held[holds++] = h[i];
        }
    }
    if (holds) {
        o2n_pause_lock(); /* not while a memory reclaim has the game paused */
        for (uint32_t i = 0; i < holds; i++) {
            if (R_FAILED(svcSetThreadActivity(held[i], ThreadActivity_Paused))) {
                held[i] = 0;
            } else {
                paused++;
            }
        }
        svcSleepThread(pause_ns);
        for (uint32_t i = 0; i < holds; i++) {
            if (held[i]) {
                svcSetThreadActivity(held[i], ThreadActivity_Runnable);
            }
        }
        o2n_pause_unlock();
        /* The threads that ran in the pause are not the ones that keep a
           core: the next look counts from here. */
        for (uint32_t i = 0; i < n; i++) {
            cpu[i] = relief_cpu(h[i]);
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        g_rl_handle[i] = h[i];
        g_rl_cpu[i] = cpu[i];
    }
    g_rl_n = n;
    g_rl_at = holds ? armGetSystemTick() : now;
    return paused;
}

/* The relief's thread, `ms` into a frame of RELIEF_FIRST_LOOK_MS or more: the
   first look of a frame only notes the CPU times, so the first pause comes
   RELIEF_EVERY_NS later, at RELIEF_FROM_MS or more. */
static void relief_tick(uint64_t ms)
{
    if (g_rl_at && armTicksToNs(armGetSystemTick() - g_rl_at) < RELIEF_EVERY_NS) {
        return;
    }
    /* The pause doubles every RELIEF_GROW_AFTER pauses of a frame: a thread
       between the paused one and the waiting one in priority takes its share
       of each pause first. */
    const uint32_t grow = g_rl_run / RELIEF_GROW_AFTER;
    s64 pause = grow < 3 ? RELIEF_PAUSE_NS << grow : RELIEF_PAUSE_MAX_NS;
    if (pause > RELIEF_PAUSE_MAX_NS) {
        pause = RELIEF_PAUSE_MAX_NS;
    }
    uint32_t handles[O2N_GATE_MAX_THREADS];
    uint32_t paused = relief_look(handles, o2n_gate_threads(handles, O2N_GATE_MAX_THREADS), pause);
    if (!paused) {
        return;
    }
    g_rl_run++;
    g_rl_pauses++;
    if (g_rl_told) {
        return;
    }
    g_rl_told = true;
    g_rl_frames++;
    if (g_rl_lines < RELIEF_LINES) {
        g_rl_lines++;
        O2N_INFO("stall: no frame for %lu ms and %u game thread(s) kept their cores: paused for "
                 "%u ms after every %u from here on (up to %u ms while it lasts), so that the "
                 "threads below them run (frame %lu of the run that needed it)",
                 (unsigned long)ms, paused, (unsigned)(RELIEF_PAUSE_NS / 1000000),
                 (unsigned)(RELIEF_EVERY_NS / 1000000), (unsigned)(RELIEF_PAUSE_MAX_NS / 1000000),
                 (unsigned long)g_rl_frames);
    }
}

/* While frames come (o2n/starve.h). A thread that presents need not wait
   for the spinning ones: a loading screen can go on at 30 fps while a job
   worker keeps a console core that two game cores share, and the thread that
   loads waits for the other game core's worker there (Donkey Kong Bananza).
   So the relief's thread also looks at the game's threads every
   SV_LOOK_WAKES wakes while frames come, and while the relief is on it
   pauses the threads that keep the shared cores at every wake. A look reads
   only CPU times; the cores and the game cores only when a thread kept its
   core long enough. */
#define SV_LOOK_WAKES 5u /* 100 ms */
#define SV_LINES 12u

static O2nStarve g_sv;
static uint32_t g_sv_wakes, g_sv_lines;
static u64 g_sv_at;     /* the last look; 0: none yet */
static u64 g_sv_paused; /* ticks the threads were paused since the last look */
static u64 g_sv_from;   /* this relief's start */
static uint64_t g_sv_tests, g_sv_reliefs, g_sv_pauses, g_sv_pause_ms, g_sv_run_pauses;
static char g_sv_who[96]; /* the threads this relief pauses, for its last line */

/* The thread ids of handles k[0..n), as "8736 8734" (six at most). */
static void sv_ids(const uint64_t *k, uint32_t n, char *out, size_t size)
{
    size_t o = 0;
    out[0] = 0;
    for (uint32_t i = 0; i < n && o + 24 < size; i++) {
        if (i == 6) {
            o2n_snprintf(out + o, size - o, " and %u more", n - i);
            return;
        }
        u64 tid = 0;
        if (R_FAILED(svcGetThreadId(&tid, (Handle)k[i]))) {
            tid = 0;
        }
        o += (size_t)o2n_snprintf(out + o, size - o, "%s%lu", i ? " " : "", (unsigned long)tid);
    }
}

/* Pauses the threads k[0..n) together for ns. gain[i] gets what c[i] ran
   meanwhile (UINT64_MAX: not known; 0 when nothing was paused), and pc[i],
   if pc is given, where k[i] was. Returns how many it paused. */
static uint32_t sv_pause(const uint64_t *k, uint32_t n, const uint64_t *c, uint32_t nc, s64 ns,
                         uint64_t *gain, uint64_t *pc)
{
    uint32_t held[O2N_STARVE_MAX], m = 0;
    u64 before[O2N_STARVE_MAX];
    o2n_pause_lock(); /* not while a memory reclaim has the game paused */
    for (uint32_t i = 0; i < nc; i++) {
        before[i] = relief_cpu((uint32_t)c[i]);
    }
    for (uint32_t i = 0; i < n; i++) {
        if (pc) {
            pc[i] = 0;
        }
        if (R_FAILED(svcSetThreadActivity((Handle)k[i], ThreadActivity_Paused))) {
            continue;
        }
        held[m++] = (uint32_t)k[i];
        ThreadContext ctx;
        if (pc && R_SUCCEEDED(svcGetThreadContext3(&ctx, (Handle)k[i]))) {
            pc[i] = ctx.pc.x;
        }
    }
    if (m) {
        svcSleepThread(ns);
    }
    for (uint32_t i = 0; i < m; i++) {
        svcSetThreadActivity(held[i], ThreadActivity_Runnable);
    }
    o2n_pause_unlock();
    for (uint32_t i = 0; i < nc; i++) {
        const u64 after = relief_cpu((uint32_t)c[i]);
        gain[i] = !m ? 0
                  : before[i] != UINT64_MAX && after != UINT64_MAX && after >= before[i]
                      ? after - before[i]
                      : UINT64_MAX;
    }
    return m;
}

static void sv_ended(const char *why)
{
    if (g_sv_lines < SV_LINES) {
        g_sv_lines++;
        O2N_INFO_LONG("stall: the pauses of game thread(s) %s ended after %lu ms and %lu pause(s): "
                      "%s",
                      g_sv_who,
                      (unsigned long)(armTicksToNs(armGetSystemTick() - g_sv_from) / 1000000ull),
                      (unsigned long)g_sv_run_pauses, why);
    }
}

/* The relief's pause at a wake of its thread. */
static void sv_relieve(void)
{
    const s64 pause = (s64)o2n_starve_pause(&g_sv, RELIEF_PAUSE_NS, RELIEF_PAUSE_MAX_NS);
    uint64_t gain[O2N_STARVE_MAX], used = 0;
    const uint32_t m = sv_pause(g_sv.hog, g_sv.nhog, g_sv.victim, g_sv.nvictim, pause, gain, NULL);
    for (uint32_t i = 0; i < g_sv.nvictim; i++) {
        used += gain[i] != UINT64_MAX ? gain[i] : 0;
    }
    const uint64_t ticks = armNsToTicks((u64)pause);
    if (m) {
        g_sv_paused += ticks;
        g_sv_run_pauses++;
        g_sv_pause_ms += (uint64_t)pause / 1000000ull;
        __atomic_fetch_add(&g_sv_pauses, 1, __ATOMIC_RELAXED);
    }
    if (o2n_starve_paused(&g_sv, used, ticks) == O2N_STARVE_UNUSED) {
        sv_ended("the threads beside them left the pauses unused");
    }
}

/* A look at the game's threads, and a test pause when one kept a shared
   core long enough. */
static void sv_look(void)
{
    static uint32_t h[O2N_GATE_MAX_THREADS];
    static O2nStarveThread t[O2N_STARVE_MAX];
    uint32_t n = o2n_gate_threads(h, O2N_GATE_MAX_THREADS);
    if (n > O2N_STARVE_MAX) {
        n = O2N_STARVE_MAX;
    }
    for (uint32_t i = 0; i < n; i++) {
        t[i].key = h[i];
        t[i].cpu = relief_cpu(h[i]);
        t[i].mask = 0;
        t[i].game = -1;
    }
    const u64 now = armGetSystemTick();
    const uint32_t r = o2n_starve_look(&g_sv, t, n, g_sv_at ? now - g_sv_at : 0, g_sv_paused);
    g_sv_at = now;
    g_sv_paused = 0;
    if (r == O2N_STARVE_FREED) {
        sv_ended("they no longer keep their cores");
        return;
    }
    if (r != O2N_STARVE_DECIDE) {
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        u64 tid = 0, mask = 0;
        s32 ideal = 0;
        if (R_FAILED(svcGetThreadId(&tid, h[i])) ||
            R_FAILED(svcGetThreadCoreMask(&ideal, &mask, h[i]))) {
            continue;
        }
        const int32_t game = o2n_gate_vcore_of(tid);
        t[i].mask = mask;
        t[i].game = game >= 0                       ? game
                    : mask && !(mask & (mask - 1)) ? (int32_t)__builtin_ctzll(mask)
                                                   : -1;
    }
    if (o2n_starve_decide(&g_sv, t, n) != O2N_STARVE_TEST) {
        return;
    }
    uint64_t gain[O2N_STARVE_MAX], pc[O2N_STARVE_MAX];
    const uint32_t nc = g_sv.ncand, nh = g_sv.nhog;
    const uint64_t cores = g_sv.cores;
    const uint32_t m = sv_pause(g_sv.hog, nh, g_sv.cand, nc, RELIEF_PAUSE_NS, gain, pc);
    const uint64_t ticks = armNsToTicks(RELIEF_PAUSE_NS);
    if (m) {
        g_sv_paused += ticks;
    }
    __atomic_fetch_add(&g_sv_tests, 1, __ATOMIC_RELAXED);
    char hogs[96];
    sv_ids(g_sv.hog, nh, hogs, sizeof(hogs));
    uint64_t ran = 0;
    for (uint32_t i = 0; i < nc; i++) {
        ran += gain[i] != UINT64_MAX && gain[i] * 8 >= ticks ? gain[i] : 0;
    }
    const unsigned held_s = (unsigned)(O2N_STARVE_HOLD_LOOKS * SV_LOOK_WAKES *
                                       (RELIEF_EVERY_NS / 1000000ull) / 1000ull);
    /* Where the threads were in the pause: what they spin on. */
    char at[200];
    size_t o = 0;
    at[0] = 0;
    for (uint32_t i = 0; i < nh && i < 4 && o + 64 < sizeof(at); i++) {
        u64 tid = 0;
        char w[48] = "?";
        if (R_FAILED(svcGetThreadId(&tid, (Handle)g_sv.hog[i]))) {
            tid = 0;
        }
        if (pc[i]) {
            o2n_gate_describe(pc[i], w, sizeof(w));
        }
        o += (size_t)o2n_snprintf(at + o, sizeof(at) - o, "%s%lu %s", i ? ", " : "",
                                  (unsigned long)tid, w);
    }
    if (o2n_starve_tested(&g_sv, gain, ticks)) {
        char who[96];
        sv_ids(g_sv.victim, g_sv.nvictim, who, sizeof(who));
        o2n_snprintf(g_sv_who, sizeof(g_sv_who), "%s", hogs);
        g_sv_from = armGetSystemTick();
        g_sv_run_pauses = 0;
        __atomic_fetch_add(&g_sv_reliefs, 1, __ATOMIC_RELAXED);
        if (g_sv_lines < SV_LINES) {
            g_sv_lines++;
            O2N_INFO_LONG(
                "stall: game thread(s) %s kept console cores 0x%lx, which two game cores share, "
                "for %u s or more while frames came, and thread(s) %s of the other game core ran "
                "%lu us in a %u ms test pause there: from here on they are paused for %u ms after "
                "every %u while they keep those cores (up to %u ms); they were at %s",
                hogs, (unsigned long)cores, held_s, who,
                (unsigned long)(armTicksToNs(ran) / 1000ull),
                (unsigned)(RELIEF_PAUSE_NS / 1000000), (unsigned)(RELIEF_PAUSE_NS / 1000000),
                (unsigned)(RELIEF_EVERY_NS / 1000000), (unsigned)(RELIEF_PAUSE_MAX_NS / 1000000),
                at);
        }
        return;
    }
    if (g_sv_lines < SV_LINES) {
        g_sv_lines++;
        O2N_INFO_LONG("stall: game thread(s) %s kept console cores 0x%lx, which two game cores "
                      "share, for %u s or more while frames came; no thread of the other game "
                      "core ran in a %u ms test pause there (the next test comes %u s later or "
                      "more); the threads were at %s",
                      hogs, (unsigned long)cores, held_s, (unsigned)(RELIEF_PAUSE_NS / 1000000),
                      (unsigned)(g_sv.wait * SV_LOOK_WAKES * (RELIEF_EVERY_NS / 1000000ull) /
                                 1000ull),
                      m ? at : "(not paused: exited?)");
    }
}

/* A wake of the relief's thread while frames come. */
static void sv_wake(void)
{
    if (g_sv.on) {
        sv_relieve();
    }
    if (++g_sv_wakes >= SV_LOOK_WAKES) {
        g_sv_wakes = 0;
        sv_look();
    }
}

/* The relief runs on a thread of its own, above the supervisor: the
   supervisor's rounds can take seconds (a light memory reclaim pass pauses
   the game 1.5 ms every 45 ms, many times over; a stall report writes
   thousands of lines), and the relief must not wait for them. The thread
   wakes every RELIEF_EVERY_NS, notes when a new frame came, and from
   RELIEF_FIRST_LOOK_MS without one looks at the game's threads. */
static Thread g_rl_thread;

static void relief_main(void *arg)
{
    (void)arg;
    uint32_t seen = 0;
    u64 since = 0;
    bool have = false;
    while (__atomic_load_n(&g_o2n_stop.reason, __ATOMIC_ACQUIRE) == O2N_STOP_NONE) {
        svcSleepThread((s64)RELIEF_EVERY_NS);
        if (!__atomic_load_n(&g_armed, __ATOMIC_ACQUIRE)) {
            continue;
        }
        uint32_t f = __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED);
        u64 now = armGetSystemTick();
        if (!have || f != seen || f == g_base_frames) {
            have = true;
            seen = f;
            since = now;
            g_rl_at = 0;
            g_rl_run = 0;
            g_rl_told = false;
            if (f != g_base_frames) {
                sv_wake();
            }
            continue;
        }
        uint64_t ms = armTicksToNs(now - since) / 1000000ull;
        if (ms >= RELIEF_FIRST_LOOK_MS) {
            relief_tick(ms); /* a frame stall: the looks while frames come wait */
        } else {
            sv_wake();
        }
    }
}

void o2n_stall_relief_start(int prio)
{
    o2n_starve_init(&g_sv);
    Result rc = threadCreate(&g_rl_thread, relief_main, NULL, NULL, 0x4000, prio, -2);
    if (R_FAILED(rc)) { /* outside the title's priority range: the supervisor's */
        prio += 2;
        rc = threadCreate(&g_rl_thread, relief_main, NULL, NULL, 0x4000, prio, -2);
    }
    if (R_SUCCEEDED(rc)) {
        svcSetThreadCoreMask(g_rl_thread.handle, -3, 0x7); /* any core */
        rc = threadStart(&g_rl_thread);
        o2n_gate_note_own_thread("relief", g_rl_thread.handle);
    }
    if (R_FAILED(rc)) {
        O2N_ERR("stall: the starvation relief's thread did not start (0x%x); no relief", rc);
        return;
    }
    O2N_INFO("stall: starvation relief on its own thread at priority %d, cores 0x7", prio);
}

static uint32_t g_rl_flag;

static void relief_test_spin(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&g_rl_flag, __ATOMIC_ACQUIRE)) {
    }
}

static void relief_test_set(void *arg)
{
    (void)arg;
    __atomic_store_n(&g_rl_flag, 1, __ATOMIC_RELEASE);
}

void o2n_stall_relief_self_test(void)
{
    /* A thread spins on core 2 for a flag that a thread one priority step
       below it, on the same core, sets. Both are below this thread, which
       ends the test after a second if the flag is not set. */
    Thread spin, set;
    s32 prio = 0;
    __atomic_store_n(&g_rl_flag, 0, __ATOMIC_RELEASE);
    if (R_FAILED(svcGetThreadPriority(&prio, CUR_THREAD_HANDLE)) || prio + 2 > 59 ||
        R_FAILED(threadCreate(&spin, relief_test_spin, NULL, NULL, 0x4000, prio + 1, 2))) {
        return;
    }
    if (R_FAILED(threadCreate(&set, relief_test_set, NULL, NULL, 0x4000, prio + 2, 2))) {
        threadClose(&spin);
        return;
    }
    threadStart(&spin);
    svcSleepThread(1000000);
    threadStart(&set);
    svcSleepThread(10000000);
    const bool waited = !__atomic_load_n(&g_rl_flag, __ATOMIC_ACQUIRE);
    const u64 t0 = armGetSystemTick();
    uint32_t looks = 0, paused = 0;
    g_rl_at = 0;
    g_rl_n = 0;
    while (!__atomic_load_n(&g_rl_flag, __ATOMIC_ACQUIRE) && looks < 50) {
        paused += relief_look(&spin.handle, 1, RELIEF_PAUSE_NS);
        looks++;
        if (!__atomic_load_n(&g_rl_flag, __ATOMIC_ACQUIRE)) {
            svcSleepThread((s64)RELIEF_EVERY_NS);
        }
    }
    const bool ran = __atomic_load_n(&g_rl_flag, __ATOMIC_ACQUIRE);
    const unsigned long ms = (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000ull);
    __atomic_store_n(&g_rl_flag, 1, __ATOMIC_RELEASE);
    threadWaitForExit(&spin);
    threadWaitForExit(&set);
    threadClose(&spin);
    threadClose(&set);
    g_rl_at = 0;
    g_rl_n = 0;
    if (ran && paused && waited) {
        O2N_INFO("self-test: starvation relief: a thread below a spinning one on its core did "
                 "not run in 10 ms, and ran %lu ms after the looks began (%u looks, %u pauses)",
                 ms, looks, paused);
    } else {
        O2N_ERR("self-test: starvation relief: %s (%u looks, %u pauses, %lu ms)",
                !waited ? "the thread below the spinning one ran without it"
                        : ran ? "the thread ran with no pause" : "the thread did not run",
                looks, paused, ms);
    }
}

uint64_t o2n_stall_relief_pauses(void)
{
    return __atomic_load_n(&g_rl_pauses, __ATOMIC_RELAXED) +
           __atomic_load_n(&g_sv_pauses, __ATOMIC_RELAXED);
}

void o2n_stall_final(void)
{
    if (g_rl_pauses) {
        O2N_INFO("stall: starvation relief paused game threads %lu time(s) in %lu frame(s)",
                 (unsigned long)g_rl_pauses, (unsigned long)g_rl_frames);
    }
    const uint64_t tests = __atomic_load_n(&g_sv_tests, __ATOMIC_RELAXED);
    if (tests) {
        O2N_INFO("stall: while frames came, %lu test pause(s), %lu of them found starved threads; "
                 "%lu pause(s) for them, %lu ms in all",
                 (unsigned long)tests, (unsigned long)__atomic_load_n(&g_sv_reliefs, __ATOMIC_RELAXED),
                 (unsigned long)__atomic_load_n(&g_sv_pauses, __ATOMIC_RELAXED),
                 (unsigned long)g_sv_pause_ms);
    }
    if (g_prof_open) {
        if (g_prof_on) {
            prof_stop(__atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED));
        }
        O2N_INFO("stall: the freeze profile below was still open at the stop");
        prof_report(g_prof_end - g_base_frames);
    }
}

uint64_t o2n_stall_wait_ns(void)
{
    bool play = g_armed && g_o2n_gfx.diagnostics;
    if ((g_prof_on && g_prof_ticks < PROF_MAX_SAMPLES) || play) {
        return PROF_EVERY_NS;
    }
    return 100000000ull; /* the relief has a thread of its own */
}

void o2n_stall_gap_tick(void)
{
    if (!g_armed) {
        return;
    }
    uint32_t f = __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED);
    u64 now = armGetSystemTick();
    if (g_prof_on && f != g_gap_frames) {
        prof_stop(f);
    }
    if (g_prof_open && !g_prof_on && f - g_prof_end >= PROF_JOIN_FRAMES) {
        prof_report(g_prof_end - g_base_frames);
    }
    /* In play (no frame of PROF_FROM_MS or more so far): the play profile. */
    if (f != g_base_frames && armTicksToNs(now - g_gap_since) < PROF_FROM_MS * 1000000ull) {
        play_tick(f);
    }
    if (f != g_gap_frames || f == g_base_frames) {
        g_gap_frames = f;
        g_gap_since = now;
        g_gap_step = 0;
        g_prof_next_ms = PROF_FROM_MS;
        if (f - g_gap_win_frame >= GAP_WINDOW_FRAMES) {
            g_gap_win_frame = f;
            g_gap_win_used = 0;
        }
        return;
    }
    uint64_t ms = armTicksToNs(now - g_gap_since) / 1000000ull;
    /* Both pause game threads (and the samples write memory dumps): only
       with the diagnostics setting. */
    if (!g_o2n_gfx.diagnostics) {
        return;
    }
    if (g_prof_on) {
        prof_tick();
    } else if (ms >= g_prof_next_ms && ms < PROF_RETRY_UNTIL_MS &&
               (g_prof_open || g_prof_freezes < PROF_MAX_FREEZES)) {
        /* Again PROF_RETRY_MS later if no game thread was busy. */
        g_prof_next_ms = ms + PROF_RETRY_MS;
        prof_start(f - g_base_frames, ms);
    }
    if (g_gap_step >= GAP_STEPS || g_gap_samples >= GAP_SAMPLES_MAX ||
        g_gap_win_used >= GAP_WINDOW_SAMPLES) {
        return;
    }
    if (ms < k_gap_ms[g_gap_step]) {
        return;
    }
    if (g_gap_step == 0) {
        g_gap_no++;
    }
    g_gap_step++;
    g_gap_samples++;
    g_gap_win_used++;
    gap_sample(g_gap_no, ms, f - g_base_frames);
}

void o2n_stall_tick(void)
{
    if (!g_armed) {
        return;
    }
    snap_svc();
    uint32_t f = __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED);
    u64 now = armGetSystemTick();
    if (f != g_last_frames) {
        uint32_t recent = f - g_last_frames;
        g_last_frames = f;
        g_last_change = now;
        g_reports_this_stall = 0;
        if (!g_first_frame) {
            g_first_frame = now;
        }
        uint64_t since = armTicksToNs(now - g_first_frame);
        /* Samples only with the diagnostics setting: they pause every game
           thread and write memory dumps. */
        if (g_samples < STALL_SAMPLES &&
            since >= k_sample_ns[g_samples] && g_reports < STALL_MAX_REPORTS) {
            O2N_INFO("stall: sample %u, %lu s after the game's first frame: it presents (%u "
                     "frames since game entry, %u in the last 5 s); report %u",
                     g_samples + 1, (unsigned long)(since / 1000000000ull), f - g_base_frames,
                     recent, g_reports + 1);
            report();
            g_samples++;
            g_reports++;
        }
        return;
    }
    if (f == g_base_frames || g_reports >= STALL_MAX_REPORTS || g_reports_this_stall >= 2) {
        return;
    }
    uint64_t idle = armTicksToNs(now - g_last_change);
    uint64_t due = STALL_FIRST_NS + STALL_AGAIN_NS * g_reports_this_stall;
    if (idle >= due) {
        O2N_INFO("stall: no frame presented for %lu s (%u frames since game entry); report %u",
                 (unsigned long)(idle / 1000000000ull), f - g_base_frames, g_reports + 1);
        report();
        g_reports_this_stall++;
        g_reports++;
    }
}
