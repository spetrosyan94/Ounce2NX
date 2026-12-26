/* Memory reclaim: gives back all-zero pages of the game's heap when the
   process runs short. See o2n/reclaim.h. Runtime threads only. */

#include <switch.h>

#include <malloc.h>
#include <stdio.h>

#include <stdlib.h>
#include <string.h>

#include "o2n/blockkeep.h"
#include "o2n/commit.h"
#include "o2n/commit_boot.h"
#include "o2n/gate.h"
#include "o2n/log.h"
#include "o2n/boot.h"
#include "o2n/gfx.h"
#include "o2n/giveback.h"
#include "o2n/loader.h"
#include "o2n/reclaim.h"
#include "o2n/heapalias.h"
#include "o2n/oompass.h"
#include "o2n/rpace.h"
#include "o2n/zlap.h"
#include "o2n/zram.h"

/* A pass runs when less than this is free in the process. The NVN service
   keeps 128 MiB free for the game's own heap when it maps GPU memory
   (GPU_MAP_HEADROOM), so this leaves room for GPU memory on top. */
#define RECLAIM_BELOW (512ull << 20)
/* At most this much per pass, and passes at least this far apart (ns). */
#define RECLAIM_MAX_PASS (512ull << 20)
#define RECLAIM_NOW_EVERY_NS (250ull * 1000000ull)
/* Runs shorter than this many pages are left: each run the kernel unmaps
   splits its memory blocks, which come from the title's system resource. */
#define RECLAIM_MIN_PAGES 4
/* Stop when the system resource has less than this left. */
#define RECLAIM_RESOURCE_SPARE (8ull << 20)
/* The game is paused at most this long at a time (ns), and runs at least
   this long between two pauses of a pass. A background pass (the supervisor's,
   with no thread waiting for memory) uses the short pause and the long gap,
   so a frame sees at most one pause. Long pauses close together would put
   several of them into one frame. */
#define RECLAIM_PAUSE_NS (8ull * 1000000ull)
#define RECLAIM_GAP_NS (2ull * 1000000ull)
#define RECLAIM_BG_PAUSE_NS (4ull * 1000000ull)
#define RECLAIM_BG_GAP_NS (25ull * 1000000ull)
/* A pass no game thread waits for keeps the background form at any free
   memory, at the pace o2n/rpace.h sets (probation, no squeezes of chunks
   the game may still use); only a thread waiting for memory or a failed map
   gets the urgent form. */
/* A background pass with at least this much free is a light one: pauses of
   RECLAIM_LIGHT_PAUSE_NS (pausing and resuming the game's threads included),
   RECLAIM_LIGHT_GAP_NS apart, so a 30 fps frame sees one short pause at
   most. With longer pauses, background passes that run one after the other
   put a pause in nearly every frame, and a game whose frame-rate control
   drops to a lower rate after slow frames stays there. A light pass gives
   back less a second. Below RECLAIM_LIGHT the background pass takes over. */
#define RECLAIM_LIGHT O2N_RPACE_LIGHT
#define RECLAIM_LIGHT_PAUSE_NS (1500ull * 1000ull)
#define RECLAIM_LIGHT_GAP_NS (45ull * 1000000ull)
/* A pass for a failed map gives back this much on top at most; it ends
   sooner once no thread waits any more (o2n/oompass.h). */
#define RECLAIM_OOM_WANT (128ull << 20)
/* Such a pass compresses before anything else, for about this long: the look
   for zero pages takes 25 to 60 ms and the thread waits now, while a chunk is
   compressed and given back in about half a millisecond. It is often all the
   pass has to do. */
#define RECLAIM_OOM_FIRST_NS 100000000ull
/* Scans in a row that find nothing before such a pass's RAM compression ends:
   after each, the laps go on to the next chunks kept out (o2n/zram.h
   o2n_zram_lap). */
#define RECLAIM_OOM_EMPTY_SCANS 8u
/* Chunks the game kept using that a background pass puts on probation again.
   Such a chunk stays out for minutes, but after a load many of them are not
   used any more. One still in use costs the game a fault of about 25 us, so
   this many every 250 ms take under 3% of a core. None in a second in which
   many chunks come back (o2n/zram.h o2n_zram_calm). */
#define RECLAIM_HOT_PROBES 256u
/* After a pass for a failed map that gave nothing back, the next one waits
   this long: passes pause the game, and a thread that still fails asks
   again within 5 ms. */
#define RECLAIM_OOM_EMPTY_GAP_NS 100000000ull
/* And at least this long after one that did (the supervisor looks every
   2 ms, and a thread may still fail after a pass that gave memory back when
   others took it). */
#define RECLAIM_OOM_GAP_NS 20000000ull
/* A background pass prescans at this priority, below the game's threads
   (its main thread runs at 44), on any of the application's cores. At the
   supervisor's own priority (24) on core 0, the core the game pins its main
   thread to, the game would wait for that core while up to 1 GiB is read. */
#define RECLAIM_SCAN_PRIORITY 0x3B
#define RECLAIM_SCAN_CORES 0x7
/* aside_enter: right below the game's main thread, and off its core. */
#define RECLAIM_WAIT_PRIORITY 0x2D
#define RECLAIM_ASIDE_CORE 1
#define RECLAIM_ASIDE_CORES 0x6
#define RECLAIM_MAX_RUNS 16384
/* A prescan reads at most this many chunks (1 GiB at 64 KiB); the next one
   goes on from there. */
#define RECLAIM_SCAN_CHUNKS 16384

typedef struct {
    uint64_t addr, size;
} Run;

static Run g_runs[RECLAIM_MAX_RUNS];
static uint32_t g_nruns;
static uint64_t g_run_bytes;
static uint64_t *g_skip;    /* one bit per chunk: in a pool or named by an SVC in flight */
static size_t g_skip_words;
static uint64_t g_cursor; /* chunk index the next prescan starts at */
static uint32_t g_busy;
static uint32_t g_pause_lock;
static bool g_ready;
static u64 g_last_pass, g_last_now;
static uint64_t g_last_got; /* given back by the supervisor's last pass */
static uint32_t g_refused_told; /* O2N_GATE_REFUSED_* reasons logged */
/* The least free memory seen at a tick (every supervisor tick: 100 ms, 5 ms
   while a freeze profile samples), since the last status line and in the
   run, and the frames presented by then. */
static uint64_t g_low_win = UINT64_MAX, g_low_run = UINT64_MAX;
static uint32_t g_low_win_frame, g_low_run_frame;
/* The runtime heap (O2N_LAUNCHER_HEAP): the most malloc took from it at a
   tick (newlib keeps no peak), at most every 100 ms; logged when it grew. */
#define HEAP_SAMPLE_NS 100000000ull
static uint64_t g_heap_most, g_heap_used, g_heap_logged;
static u64 g_heap_sampled;

static struct {
    uint64_t passes, bytes, runs, busy, not_zero, failed, skipped, refused, pauses;
    uint64_t oom_passes; /* passes for a game thread waiting after a failed map */
    uint64_t light_passes; /* background passes with short pauses (RECLAIM_LIGHT) */
    uint64_t urgent_passes, waited_passes; /* o2n_reclaim_urgent_passes */
    /* Background RAM compression without pauses: rounds run and their time
       less the sleeps between them (the pace's zram_gap_ns). */
    uint64_t zr_rounds, zr_work_ns;
    /* Background looks for zero pages, their time, and passes without one
       (o2n/rpace.h o2n_rpace_scan). */
    uint64_t bg_scans, bg_scan_ns, bg_unscanned;
    uint64_t yielded; /* background passes stopped for a failed map (oom_hurry) */
    uint64_t pause_ns_max;
    uint64_t pause_ns_total;
    uint64_t last_bytes;
    uint32_t last_rc;
    bool bg_noted;
    /* The game's own memory (own-memory reclaims): runs given back, kept by the
       kernel, written meanwhile, failed unmaps, left out (a pool or an SVC
       names them), batches that left them all out (too many pools or SVC
       ranges), bytes given back. */
    uint64_t own_runs, own_busy, own_not_zero, own_failed, own_skipped, own_refused, own_bytes;
    /* The data finalized pools left (o2n/giveback.h O2nGbKeep): runs given
       back, bytes, runs forgotten because their bytes changed or they are no
       plain memory any more, failed unmaps, runs left (a live pool or an SVC
       names them), batches that could not check them (too many pools or SVC
       ranges) or found the list busy. */
    uint64_t kept_runs, kept_bytes, kept_changed, kept_busy, kept_failed, kept_skipped,
        kept_refused, kept_locked;
    /* Of those given back, runs the game had made a pool over again (only
       for a map that failed), and runs left because of that. */
    uint64_t kept_reused_runs, kept_reused_left;
} g_stat;

void o2n_pause_lock(void)
{
    while (__atomic_exchange_n(&g_pause_lock, 1, __ATOMIC_ACQUIRE)) {
        svcSleepThread(1000000);
    }
}

void o2n_pause_unlock(void)
{
    __atomic_store_n(&g_pause_lock, 0, __ATOMIC_RELEASE);
}

static uint64_t free_bytes(void)
{
    u64 used = 0, total = 0;
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    return total > used ? total - used : 0;
}

static uint64_t resource_left(void)
{
    u64 size = 0, used = 0;
    svcGetInfo(&size, InfoType_SystemResourceSizeTotal, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_SystemResourceSizeUsed, CUR_PROCESS_HANDLE, 0);
    return size > used ? size - used : 0;
}

static void skip_range(void *ctx, uint64_t addr, uint64_t size)
{
    (void)ctx;
    const O2nCommit *c = &g_o2n_commit;
    uint64_t limit = c->limit;
    if (!size || addr >= c->base + limit || addr + size <= c->base || addr + size < addr) {
        return;
    }
    uint64_t lo = addr > c->base ? addr - c->base : 0;
    uint64_t hi = addr + size - c->base;
    if (hi > limit) {
        hi = limit;
    }
    for (uint64_t idx = lo >> c->shift; idx <= (hi - 1) >> c->shift; idx++) {
        g_skip[idx / 64] |= 1ull << (idx % 64);
    }
}

static bool skipped(uint64_t addr)
{
    uint64_t idx = (addr - g_o2n_commit.base) >> g_o2n_commit.shift;
    return (g_skip[idx / 64] >> (idx % 64)) & 1;
}

static void add_run(void *ctx, uint64_t addr, uint64_t size)
{
    (void)ctx;
    if (g_nruns < RECLAIM_MAX_RUNS) {
        g_runs[g_nruns].addr = addr;
        g_runs[g_nruns].size = size;
        g_nruns++;
        g_run_bytes += size;
    }
}

/* What the last prescan saw (logged with the pass). */
static struct {
    uint64_t want, chunks, pooled, zero_pages, unread, queries;
} g_scan;

/* The memory block the last QueryMemory of the prescan returned, and
   whether its pages may be read. */
static uint64_t g_block_lo, g_block_hi;
static bool g_block_readable;

/* A background pass stops when a game thread waits for memory after a
   failed map: its scans and rounds take seconds (a light pass about 20 s),
   and only the supervisor, which is inside this pass, answers oom_want with
   an urgent one. oom_want stays set for the next tick. */
static bool oom_hurry(bool background)
{
    return background && __atomic_load_n(&g_o2n_commit.oom_want, __ATOMIC_ACQUIRE) != 0;
}

/* The prescan that runs is a background pass's. */
static bool g_scan_bg;

/* The prescan reads only pages that QueryMemory shows mapped (Normal),
   readable and with no attribute (not locked by an IPC request), one call
   per memory block. Reading an unmapped page would fault and wait for the
   user exception slot, which a game thread waiting for memory after a
   failed map holds for up to 100 ms at a time (commit_asm.s) while it waits
   for this very pass. The reads still go through o2n_safe_all_zero for a
   page locked after the query. */
static int scan_all_zero(const void *p, size_t n)
{
    uint64_t a = (uint64_t)(uintptr_t)p;
    if (a < g_block_lo || a + n > g_block_hi) {
        MemoryInfo mi;
        u32 pi;
        g_scan.queries++;
        if (R_FAILED(svcQueryMemory(&mi, &pi, a))) {
            g_block_lo = g_block_hi = 0;
            g_scan.unread++;
            return 0;
        }
        g_block_lo = mi.addr;
        g_block_hi = mi.addr + mi.size;
        g_block_readable = (mi.type == 0x05 /* Normal */ ||
                            (mi.type == MemType_ModuleCodeMutable && o2n_heap_inside(a, n))) &&
                           (mi.perm & Perm_R) && mi.attr == 0;
        if (a < g_block_lo || a + n > g_block_hi) {
            g_block_lo = g_block_hi = 0;
            g_scan.unread++;
            return 0;
        }
    }
    if (!g_block_readable) {
        g_scan.unread++;
        return 0;
    }
    return o2n_safe_all_zero(p, n);
}

static bool scan_chunk(void *ctx, uint64_t addr)
{
    (void)ctx;
    if (skipped(addr)) {
        g_scan.pooled++;
        return true;
    }
    g_scan.chunks++;
    int32_t z = o2n_commit_zero_runs(&g_o2n_commit, addr, RECLAIM_MIN_PAGES, scan_all_zero,
                                     add_run, NULL);
    if (z > 0) {
        g_scan.zero_pages += (uint64_t)z;
    }
    return g_nruns < RECLAIM_MAX_RUNS && g_run_bytes < g_scan.want &&
           g_scan.chunks < RECLAIM_SCAN_CHUNKS && !oom_hurry(g_scan_bg);
}

/* The game's own memory: what it maps itself with MapPhysicalMemory, in the
   alias region below the runtime's side range (o2n/gate.h lazy_side). A
   title that maps all of its memory this way has no lazy heap, so the scan
   above reads nothing. Each prescan also counts the all-zero 64 KiB chunks
   of that memory outside the NVN pools and outside what the pools gave back
   (o2n/giveback.h), as far as RECLAIM_SCAN_CHUNKS allows, going on from
   where the last one stopped. Without own-memory reclaims they are counted
   only, which says what giving them back would gain. */
#define OWN_CHUNK O2N_GB_CHUNK
#define OWN_PAGE 0x1000ull
#define OWN_MAX_SPANS (O2N_NVN_MAX_POOLS + O2N_BK_MAX) /* pools and kept GPU blocks */

/* Runs given back at once are at most this long (the pass reads a run again
   while the game is paused). */
#define OWN_RUN_MAX (16 * OWN_CHUNK)

static Run g_spans[OWN_MAX_SPANS];
static uint32_t g_nspans;
static bool g_spans_full;
static bool g_own_on; /* own-memory reclaims, after their self-test */
static uint64_t g_own_lo, g_own_hi, g_own_cursor;
static struct {
    uint64_t read, pooled, out, unread, zero, queries;
    bool too_many_pools;
} g_own;

static void own_range(void)
{
    u64 alias = 0, size = 0;
    if (R_FAILED(svcGetInfo(&alias, InfoType_AliasRegionAddress, CUR_PROCESS_HANDLE, 0)) ||
        R_FAILED(svcGetInfo(&size, InfoType_AliasRegionSize, CUR_PROCESS_HANDLE, 0)) || !size) {
        return;
    }
    uint64_t hi = alias + size;
    if (g_o2n_gate.lazy) {
        hi = g_o2n_gate.lazy_side ? g_o2n_gate.lazy_side : g_o2n_gate.lazy_b;
    }
    g_own_lo = (alias + OWN_CHUNK - 1) & ~(OWN_CHUNK - 1);
    g_own_hi = hi & ~(OWN_CHUNK - 1);
    if (g_own_hi <= g_own_lo) {
        g_own_lo = g_own_hi = 0;
    }
}

static void add_span(void *ctx, uint64_t addr, uint64_t size)
{
    (void)ctx;
    if (g_nspans < OWN_MAX_SPANS) {
        g_spans[g_nspans].addr = addr;
        g_spans[g_nspans].size = size;
        g_nspans++;
    } else {
        g_spans_full = true;
    }
}

static int span_cmp(const void *a, const void *b)
{
    uint64_t x = ((const Run *)a)->addr, y = ((const Run *)b)->addr;
    return x < y ? -1 : x > y;
}

/* The pools' spans, sorted and merged. False if there are too many. */
static bool own_spans(void)
{
    g_nspans = 0;
    g_spans_full = false;
    o2n_nvn_pool_spans(add_span, NULL);
    if (g_spans_full) {
        return false;
    }
    qsort(g_spans, g_nspans, sizeof(Run), span_cmp);
    uint32_t n = 0;
    for (uint32_t i = 0; i < g_nspans; i++) {
        uint64_t end = g_spans[i].addr + g_spans[i].size;
        if (n && g_spans[i].addr <= g_spans[n - 1].addr + g_spans[n - 1].size) {
            if (end > g_spans[n - 1].addr + g_spans[n - 1].size) {
                g_spans[n - 1].size = end - g_spans[n - 1].addr;
            }
        } else {
            g_spans[n++] = g_spans[i];
        }
    }
    g_nspans = n;
    return true;
}

/* True if [addr, addr + size) overlaps a pool. */
static bool in_spans(uint64_t addr, uint64_t size)
{
    uint32_t lo = 0, hi = g_nspans;
    while (lo < hi) { /* the first span that ends after addr */
        uint32_t mid = (lo + hi) / 2;
        if (g_spans[mid].addr + g_spans[mid].size <= addr) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo < g_nspans && g_spans[lo].addr < addr + size;
}

/* 1 if the chunk reads all zero, 0 if not, -1 if a page could not be read. */
static int own_chunk_zero(uint64_t addr)
{
    for (uint64_t off = 0; off < OWN_CHUNK; off += OWN_PAGE) {
        int z = o2n_safe_all_zero((const void *)(uintptr_t)(addr + off), OWN_PAGE);
        if (z != 1) {
            return z;
        }
    }
    return 1;
}

/* With own-memory reclaims: consecutive all-zero chunks become runs of at most
   OWN_RUN_MAX for the pass, while there is room and the pass wants more. */
static uint64_t g_own_run, g_own_run_size;

static void own_run_end(void)
{
    if (g_own_run_size && g_nruns < RECLAIM_MAX_RUNS && g_run_bytes < g_scan.want) {
        add_run(NULL, g_own_run, g_own_run_size);
    }
    g_own_run_size = 0;
}

static void own_run_add(uint64_t c)
{
    if (!g_own_on) {
        return;
    }
    if (g_own_run_size && (g_own_run + g_own_run_size != c || g_own_run_size >= OWN_RUN_MAX)) {
        own_run_end();
    }
    if (!g_own_run_size) {
        g_own_run = c;
    }
    g_own_run_size += OWN_CHUNK;
}

/* Reads [from, to) of the game's own memory, at most *budget chunks. Returns
   where it stopped (to if it got there). */
static uint64_t own_scan_part(uint64_t from, uint64_t to, uint32_t *budget)
{
    uint64_t at = from;
    while (at < to && *budget) {
        MemoryInfo mi;
        u32 pi;
        g_own.queries++;
        if (R_FAILED(svcQueryMemory(&mi, &pi, at)) || mi.addr + mi.size <= at) {
            return to;
        }
        uint64_t bend = mi.addr + mi.size < to ? mi.addr + mi.size : to;
        if (mi.type == 0x05 /* Normal: MapPhysicalMemory's */ && mi.perm == Perm_Rw &&
            mi.attr == 0) {
            uint64_t c = (at + OWN_CHUNK - 1) & ~(OWN_CHUNK - 1);
            for (; c + OWN_CHUNK <= bend; c += OWN_CHUNK) {
                if (!*budget || oom_hurry(g_scan_bg)) {
                    return c;
                }
                (*budget)--;
                if (in_spans(c, OWN_CHUNK)) {
                    g_own.pooled += OWN_CHUNK;
                    own_run_end();
                    continue;
                }
                if (o2n_zram_in_store(c, OWN_CHUNK)) {
                    own_run_end(); /* RAM compression's store and its reserve */
                    continue;
                }
                if (o2n_gb_is_out(&g_o2n_gb, c)) {
                    g_own.out += OWN_CHUNK;
                    own_run_end();
                    continue;
                }
                g_own.read += OWN_CHUNK;
                int z = own_chunk_zero(c);
                if (z < 0) {
                    g_own.unread += OWN_CHUNK;
                } else if (z) {
                    g_own.zero += OWN_CHUNK;
                    own_run_add(c);
                    continue;
                }
                own_run_end();
            }
        }
        own_run_end();
        at = mi.addr + mi.size;
    }
    return at < to ? at : to;
}

static void own_scan(void)
{
    memset(&g_own, 0, sizeof(g_own));
    if (!g_own_hi) {
        return;
    }
    if (!own_spans()) {
        g_own.too_many_pools = true;
        return;
    }
    uint32_t budget = RECLAIM_SCAN_CHUNKS;
    /* Star Fox v131072 only. Increase the search range during pressure,
       leaving the pass limits, exclusions and live-page recheck alone. */
    uint64_t available = free_bytes();
    if (available && available < (64ull << 20)) {
        budget += budget / 2;
        static unsigned extended;
        unsigned n=__atomic_add_fetch(&extended,1,__ATOMIC_RELAXED);
        if (n<=3 || !(n%16))
            O2N_INFO("P316: wide scan %u chunks %u left %lu MiB",n,budget,
                     (unsigned long)(available>>20));
    }
    uint64_t start = g_own_cursor >= g_own_lo && g_own_cursor < g_own_hi ? g_own_cursor : g_own_lo;
    g_own_run_size = 0;
    uint64_t at = own_scan_part(start, g_own_hi, &budget);
    if (at >= g_own_hi && budget && start > g_own_lo) {
        at = own_scan_part(g_own_lo, start, &budget);
    }
    own_run_end();
    g_own_cursor = at >= g_own_hi ? g_own_lo : at;
}

/* While the game is paused (batch): the ranges SVCs in flight name, for the
   own runs (the lazy heap's go into g_skip). */
#define OWN_MAX_HELD 512
static Run g_held_own[OWN_MAX_HELD];
static uint32_t g_nheld_own;
static bool g_held_full;

static void held_range(void *ctx, uint64_t addr, uint64_t size)
{
    skip_range(ctx, addr, size);
    if (!g_own_on || !size) {
        return;
    }
    if (g_nheld_own < OWN_MAX_HELD) {
        g_held_own[g_nheld_own].addr = addr;
        g_held_own[g_nheld_own].size = size;
        g_nheld_own++;
    } else {
        g_held_full = true;
    }
}

static bool held_by_svc(uint64_t addr, uint64_t size)
{
    for (uint32_t i = 0; i < g_nheld_own; i++) {
        const Run *h = &g_held_own[i];
        if (h->addr < addr + size && addr < h->addr + h->size) {
            return true;
        }
    }
    return false;
}

/* Runs of zero pages outside the pools, while the game runs (a page may be
   written after this; the pass checks again with the page read-only). Goes
   on from where the last one stopped. */
static void prescan(uint64_t want, bool background)
{
    g_scan_bg = background;
    g_nruns = 0;
    g_run_bytes = 0;
    memset(&g_scan, 0, sizeof(g_scan));
    g_scan.want = want;
    g_block_lo = g_block_hi = 0; /* the memory map changed since the last prescan */
    memset(g_skip, 0, g_skip_words * sizeof(uint64_t));
    o2n_nvn_pool_spans(skip_range, NULL);
    o2n_commit_scan(&g_o2n_commit, &g_cursor, scan_chunk, NULL);
    own_scan();
}

/* A pass without a look for zero pages: no runs, and the pools as they are
   now for RAM compression's candidates. */
static void prescan_none(void)
{
    g_nruns = 0;
    g_run_bytes = 0;
    memset(&g_scan, 0, sizeof(g_scan));
    memset(g_skip, 0, g_skip_words * sizeof(uint64_t));
    o2n_nvn_pool_spans(skip_range, NULL);
}

static void log_scan(void)
{
    O2N_INFO("memory reclaim: last scan read %lu chunks (%lu in NVN pools passed over; %lu pages "
             "not mapped or not readable, %lu memory queries): %lu MiB in all-zero pages, %lu "
             "MiB of them in %u runs of %u pages or more (wanted %lu MiB)",
             (unsigned long)g_scan.chunks, (unsigned long)g_scan.pooled,
             (unsigned long)g_scan.unread, (unsigned long)g_scan.queries,
             (unsigned long)((g_scan.zero_pages * O2N_COMMIT_PAGE) >> 20),
             (unsigned long)(g_run_bytes >> 20), g_nruns, RECLAIM_MIN_PAGES,
             (unsigned long)(g_scan.want >> 20));
    if (g_own.too_many_pools) {
        O2N_INFO("memory reclaim: the game's own memory was not read (more than %u NVN pools)",
                 OWN_MAX_SPANS);
    } else if (g_own.read || g_own.pooled || g_own.out) {
        O2N_INFO_LONG("memory reclaim: the game's own memory (MapPhysicalMemory): the last scan read "
                 "%lu MiB outside the NVN pools (%lu MiB in pools passed over, %lu MiB given "
                 "back already, %lu MiB not readable, %lu memory queries): %lu MiB in all-zero "
                 "64 KiB chunks (%s)",
                 (unsigned long)(g_own.read >> 20), (unsigned long)(g_own.pooled >> 20),
                 (unsigned long)(g_own.out >> 20), (unsigned long)(g_own.unread >> 20),
                 (unsigned long)g_own.queries, (unsigned long)(g_own.zero >> 20),
                 g_own_on ? "own-memory reclaims: given back" : "counted, not given back");
    }
    if (g_own_on) {
        O2N_INFO_LONG("memory reclaim: own memory: %lu MiB of the game's own memory given back in all "
                 "(%lu runs; %lu kept by the kernel, %lu written meanwhile, %lu failed unmaps, "
                 "%lu in a pool or named by an SVC, %lu left out by a batch that could not list "
                 "them); %lu chunks touched and mapped again so far (all give-backs)",
                 (unsigned long)(g_stat.own_bytes >> 20), (unsigned long)g_stat.own_runs,
                 (unsigned long)g_stat.own_busy, (unsigned long)g_stat.own_not_zero,
                 (unsigned long)g_stat.own_failed, (unsigned long)g_stat.own_skipped,
                 (unsigned long)g_stat.own_refused,
                 (unsigned long)__atomic_load_n(&g_o2n_gb.faults, __ATOMIC_RELAXED));
        if (g_stat.kept_runs || g_stat.kept_changed || g_stat.kept_busy || g_stat.kept_failed ||
            g_stat.kept_refused || g_stat.kept_locked || g_stat.kept_reused_left) {
            O2N_INFO_LONG("memory reclaim: data finalized pools left: %lu MiB given back in all "
                          "(%lu runs, %lu of them made over again before, for a map that "
                          "failed; %lu passed over because a pool was made over them again; "
                          "%lu forgotten because their bytes changed, %lu because "
                          "they are no plain memory now, %lu failed unmaps, %lu passed over in "
                          "a live pool or named by an SVC, %lu batches that could not check "
                          "them, %lu that found the list busy)",
                          (unsigned long)(g_stat.kept_bytes >> 20),
                          (unsigned long)g_stat.kept_runs, (unsigned long)g_stat.kept_reused_runs,
                          (unsigned long)g_stat.kept_reused_left,
                          (unsigned long)g_stat.kept_changed,
                          (unsigned long)g_stat.kept_busy, (unsigned long)g_stat.kept_failed,
                          (unsigned long)g_stat.kept_skipped, (unsigned long)g_stat.kept_refused,
                          (unsigned long)g_stat.kept_locked);
        }
    }
}

/* Every block of the range plain. With the heap as aliases a chunk whose
   holes were shown again stays two blocks or more (the kernel does not merge
   a code alias's head), so one block is not asked for. */
static bool plain(uint64_t addr, uint64_t size)
{
    const bool heap = o2n_heap_inside(addr, size);
    for (uint64_t a = addr; a < addr + size;) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || mi.addr + mi.size <= a) {
            return false;
        }
        if (!(mi.type == 0x05 /* Normal: MapPhysicalMemory's (self-test) */ ||
              (mi.type == MemType_ModuleCodeMutable && heap)) ||
            mi.perm != Perm_Rw || mi.attr != 0) {
            return false;
        }
        a = mi.addr + mi.size;
    }
    return true;
}

static uint32_t protect(uint64_t addr, uint64_t size, bool writable)
{
    return svcSetMemoryPermission((void *)(uintptr_t)addr, size, writable ? Perm_Rw : Perm_R);
}

/* Plain reads: the range was checked mapped and readable, and nothing can
   unmap it meanwhile. A fault here would wait for the user exception slot,
   which a paused game thread may hold. */
static int plain_all_zero(const void *p, size_t n)
{
    const volatile uint64_t *w = p;
    for (size_t i = 0; i < n / 8; i++) {
        if (w[i]) {
            return 0;
        }
    }
    return 1;
}

static const O2nReclaimOps k_ops = {plain, protect, o2n_heap_unmap, plain_all_zero};

const O2nReclaimOps *o2n_reclaim_ops(void)
{
    return &k_ops;
}

/* With the game paused (batch): gives back the data finalized pools left
   (o2n/giveback.h O2nGbKeep), oldest first from run *next, until want is met
   or the time is up. A run a live pool covers or an SVC names stays noted;
   one whose bytes changed, or that is no plain memory any more, is forgotten
   (the game uses that memory again); a failed unmap leaves it noted. A run
   the game made a pool over again before (o2n/giveback.h reused) goes only
   with reused (a map failed): the game makes its pools again over what it
   left, and such a pool would read zero. Returns 1 if runs are left to try,
   2 if the list was busy (the service thread notes a pool), 0 if not. */
static int kept_batch(uint32_t *next, uint64_t want, uint64_t *got, u64 t0, uint64_t pause_ns,
                      bool reused)
{
    if (!o2n_nvn_kept_trylock()) {
        g_stat.kept_locked++;
        return 2;
    }
    O2nGbKeep *k = &g_o2n_gb_keep;
    uint32_t i = *next;
    int more = 0;
    while (i < k->n && *got < want) {
        const O2nGbKept e = k->e[i];
        if (in_spans(e.addr, e.size) || held_by_svc(e.addr, e.size)) {
            g_stat.kept_skipped++;
            i++;
            continue;
        }
        bool was_reused = o2n_gb_kept_reused(k, &g_o2n_gb, e.addr, e.size);
        if (was_reused && !reused) {
            g_stat.kept_reused_left++;
            i++;
            continue;
        }
        switch (o2n_gb_reclaim_kept(k, &g_o2n_gb, &e, &k_ops, o2n_gb_hash)) {
        case O2N_RECLAIM_DONE:
            *got += e.size;
            g_stat.kept_runs++;
            g_stat.kept_reused_runs += was_reused;
            g_stat.kept_bytes += e.size;
            o2n_nvn_kept_given(e.size);
            o2n_gb_keep_remove(k, &g_o2n_gb, i);
            break;
        case O2N_RECLAIM_NOT_ZERO:
            g_stat.kept_changed++;
            o2n_gb_keep_remove(k, &g_o2n_gb, i);
            break;
        case O2N_RECLAIM_BUSY:
            g_stat.kept_busy++;
            o2n_gb_keep_remove(k, &g_o2n_gb, i);
            break;
        case O2N_RECLAIM_FAILED:
            g_stat.kept_failed++;
            i++;
            break;
        }
        if (armTicksToNs(armGetSystemTick() - t0) >= pause_ns) {
            more = i < k->n && *got < want;
            break;
        }
    }
    o2n_nvn_kept_unlock();
    *next = i;
    return more;
}

/* RAM compression (o2n/zram.h): the chunks of a round and their copies in
   the store (0: none). Up to ZRAM_BATCH chunks a round, ZRAM_ROUNDS rounds a
   pass; a lap (every candidate had its turn) lets chunks brought back go
   again, at most every ZRAM_LAP_NS. */
#define ZRAM_BATCH 32
#define ZRAM_ROUNDS 32

/* Probation (how long a chunk is left alone before it is cold, how many a
   pass puts on it) comes from the pace (o2n/rpace.h): each chunk on it that
   is touched comes back with a fault of about 25 us. */
static uint64_t g_zc[ZRAM_BATCH], g_zcursor;
static uint32_t g_zr[ZRAM_BATCH], g_nzc;
static u64 g_zlap;

/* One pause: the game's threads stopped, the runs from *next on reclaimed
   until the time is up or want is met (kept: the data finalized pools left
   instead, 1 without the reused runs and 2 with them, *more as kept_batch
   returns; 3: the compressed copies of the round from *next on). Returns
   false if the game could not be paused safely (the pass stops). */
static bool batch(uint32_t *next, uint64_t want, uint64_t *got, uint64_t pause_ns, int kept,
                  int *more)
{
    uint32_t handles[O2N_GATE_MAX_THREADS];
    bool paused[O2N_GATE_MAX_THREADS];
    uint32_t n = o2n_gate_threads(handles, O2N_GATE_MAX_THREADS);
    bool ok = true;
    u64 self = 0;
    svcGetThreadId(&self, CUR_THREAD_HANDLE);
    uint32_t later[O2N_GATE_MAX_THREADS], nlater = 0;
    g_o2n_reclaim_step = "the pause lock";
    o2n_pause_lock();
    g_o2n_reclaim_step = "pausing the game's threads";
    u64 t0 = armGetSystemTick();
    for (uint32_t i = 0; i < n; i++) {
        u64 tid = 0;
        paused[i] = false;
        if (R_SUCCEEDED(svcGetThreadId(&tid, handles[i])) && tid == self) {
            g_stat.last_rc = 0xffffffff; /* a game thread cannot pause the game */
            ok = false;
            continue;
        }
        Result rc = svcSetThreadActivity(handles[i], ThreadActivity_Paused);
        paused[i] = R_SUCCEEDED(rc);
        if (paused[i] || rc == KERNELRESULT(InvalidHandle)) {
            continue; /* a closed handle: the thread exited */
        }
        /* A thread that has exited (its handle is signalled) cannot be
           paused, and does not run; one not started yet is tried again
           once the others are paused; anything else stops the pass. */
        s32 idx = -1;
        if (R_FAILED(svcWaitSynchronization(&idx, &handles[i], 1, 0))) {
            if (rc == KERNELRESULT(InvalidState)) {
                later[nlater++] = i; /* not started yet: tried again below */
                continue;
            }
            g_stat.last_rc = rc;
            ok = false;
        }
    }
    /* A thread not started yet cannot be paused (InvalidState). With every
       other game thread paused nothing starts it now, and one started
       meanwhile is paused here. A game may make a thread it never starts,
       and the pass must not stop at it. */
    for (uint32_t k = 0; ok && k < nlater; k++) {
        uint32_t i = later[k];
        Result rc = svcSetThreadActivity(handles[i], ThreadActivity_Paused);
        paused[i] = R_SUCCEEDED(rc);
        if (!paused[i] && rc != KERNELRESULT(InvalidState) && rc != KERNELRESULT(InvalidHandle)) {
            g_stat.last_rc = rc;
            ok = false;
        }
    }
    bool own_ok = false;
    g_o2n_reclaim_step = "giving back, the game paused";
    if (ok) {
        memset(g_skip, 0, g_skip_words * sizeof(uint64_t));
        o2n_nvn_pool_spans(skip_range, NULL);
        g_nheld_own = 0;
        g_held_full = false;
        if (!o2n_gate_inflight(held_range, NULL)) {
            g_stat.refused++;
            ok = false;
        }
        /* The pools as they are now, for the own runs (sorted, no lock). */
        own_ok = ok && g_own_on && !g_held_full && own_spans();
    }
    if (ok && kept == 3) {
        g_stat.pauses++;
        while (*next < g_nzc) {
            uint32_t i = (*next)++;
            if (skipped(g_zc[i])) {
                o2n_zram_forget(g_zr[i]); /* now in a pool or named by an SVC */
            } else {
                *got += o2n_zram_commit(g_zc[i], g_zr[i], &k_ops);
            }
            g_zr[i] = 0;
            if (armTicksToNs(armGetSystemTick() - t0) >= pause_ns) {
                break;
            }
        }
    } else if (ok && kept) {
        g_stat.pauses++;
        if (own_ok) {
            *more = kept_batch(next, want, got, t0, pause_ns, kept == 2);
        } else {
            g_stat.kept_refused++;
            *more = 0;
        }
    } else if (ok) {
        g_stat.pauses++;
        while (*next < g_nruns && *got < want) {
            const Run *r = &g_runs[(*next)++];
            if (!o2n_commit_inside(&g_o2n_commit, r->addr)) {
                /* The game's own memory (own-memory reclaims). */
                if (!own_ok) {
                    g_stat.own_refused++;
                    continue;
                }
                if (in_spans(r->addr, r->size) || held_by_svc(r->addr, r->size) ||
                    o2n_zram_in_store(r->addr, r->size)) {
                    g_stat.own_skipped++;
                    continue;
                }
                switch (o2n_gb_reclaim(&g_o2n_gb, r->addr, r->size, &k_ops)) {
                case O2N_RECLAIM_DONE:
                    *got += r->size;
                    g_stat.own_runs++;
                    g_stat.own_bytes += r->size;
                    break;
                case O2N_RECLAIM_BUSY:
                    g_stat.own_busy++;
                    break;
                case O2N_RECLAIM_NOT_ZERO:
                    g_stat.own_not_zero++;
                    break;
                case O2N_RECLAIM_FAILED:
                    g_stat.own_failed++;
                    break;
                }
                if (armTicksToNs(armGetSystemTick() - t0) >= pause_ns) {
                    break;
                }
                continue;
            }
            if (skipped(r->addr)) {
                g_stat.skipped++;
                continue;
            }
            switch (o2n_commit_reclaim(&g_o2n_commit, r->addr, r->size, &k_ops)) {
            case O2N_RECLAIM_DONE:
                *got += r->size;
                g_stat.runs++;
                break;
            case O2N_RECLAIM_BUSY:
                g_stat.busy++;
                break;
            case O2N_RECLAIM_NOT_ZERO:
                g_stat.not_zero++;
                break;
            case O2N_RECLAIM_FAILED:
                g_stat.failed++;
                break;
            }
            if (armTicksToNs(armGetSystemTick() - t0) >= pause_ns) {
                break;
            }
        }
    }
    g_o2n_reclaim_step = "resuming the game's threads";
    for (uint32_t i = 0; i < n; i++) {
        if (paused[i]) {
            svcSetThreadActivity(handles[i], ThreadActivity_Runnable);
        }
    }
    uint64_t ns = armTicksToNs(armGetSystemTick() - t0);
    o2n_pause_unlock();
    g_o2n_reclaim_step = "between pauses";
    __atomic_add_fetch(&g_stat.pause_ns_total, ns, __ATOMIC_RELAXED);
    if (ns > g_stat.pause_ns_max) {
        g_stat.pause_ns_max = ns;
    }
    return ok;
}

/* A background pass's work while the game runs: at a low priority on any
   application core, then the thread's priority and cores as they were. */
typedef struct {
    s32 prio, ideal;
    u64 mask;
    bool low, wide;
} LowPrio;

/* 1 while a background pass has the supervisor at RECLAIM_SCAN_PRIORITY, 2
   once the run watchdog gave it its own priority back (boot.c) because it
   got no CPU there: later passes keep its priority. */
volatile uint32_t g_o2n_reclaim_low;

static void lower(LowPrio *l, u32 prio, s32 core)
{
    l->prio = -1;
    l->ideal = 0;
    l->mask = 0;
    bool have_prio = R_SUCCEEDED(svcGetThreadPriority(&l->prio, CUR_THREAD_HANDLE));
    bool have_mask = R_SUCCEEDED(svcGetThreadCoreMask(&l->ideal, &l->mask, CUR_THREAD_HANDLE));
    /* Cores first (core -3: keep the ideal one): lowered on core 0 alone, it
       can get no CPU for many seconds while the game loads. */
    l->wide = have_mask && R_SUCCEEDED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, core,
                                                            RECLAIM_SCAN_CORES));
    uint32_t off = 0;
    l->low = have_prio && __atomic_compare_exchange_n(&g_o2n_reclaim_low, &off, 1, false,
                                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    if (l->low && R_FAILED(svcSetThreadPriority(CUR_THREAD_HANDLE, prio))) {
        l->low = false;
        __atomic_store_n(&g_o2n_reclaim_low, 0, __ATOMIC_RELEASE);
    }
}

static void low_enter(LowPrio *l)
{
    lower(l, RECLAIM_SCAN_PRIORITY, -3);
}

/* A whole pass that makes no pauses (the heap as aliases), off the core of
   the game's main thread. One for a waiting thread also runs below the main
   thread, but above the game's workers: some thread waits for it. The fast
   parts of a background pass keep their priority on the other two cores. */
static void aside_enter(LowPrio *l, bool urgent)
{
    if (urgent) {
        lower(l, RECLAIM_WAIT_PRIORITY, RECLAIM_ASIDE_CORE);
        return;
    }
    l->low = false;
    l->wide = R_SUCCEEDED(svcGetThreadCoreMask(&l->ideal, &l->mask, CUR_THREAD_HANDLE)) &&
              R_SUCCEEDED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, RECLAIM_ASIDE_CORE,
                                               RECLAIM_ASIDE_CORES));
}

/* The priority first, then the cores: the reverse of low_enter. Back on core
   0 alone while still low, the supervisor waits there behind the game's
   threads, and a background pass leaves once for every chunk it packs: in
   a battle that held a pass for over 5 s, with enough CPU now and then that
   the run watchdog never saw it starve. */
static void low_leave(const LowPrio *l)
{
    if (l->low) {
        svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)l->prio);
        uint32_t on = 1; /* 2 stays */
        __atomic_compare_exchange_n(&g_o2n_reclaim_low, &on, 0, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE);
    }
    if (l->wide) {
        svcSetThreadCoreMask(CUR_THREAD_HANDLE, l->ideal, (u32)l->mask);
    }
}

static void prescan_low(uint64_t want)
{
    LowPrio lp;
    low_enter(&lp);
    prescan(want, true);
    low_leave(&lp);
    bool low = lp.low, wide = lp.wide;
    if (!g_stat.bg_noted) {
        g_stat.bg_noted = true;
        O2N_INFO("memory reclaim: background passes prescan at priority 0x%x on cores 0x%lx "
                 "(%s, %s) and pause the game %lu us at a time, %lu ms apart with %lu MiB "
                 "or more free, else %lu ms at a time, %lu ms apart; only a pass for a thread "
                 "waiting for memory runs as before",
                 RECLAIM_SCAN_PRIORITY, (unsigned long)RECLAIM_SCAN_CORES,
                 low ? "priority set" : "priority unchanged",
                 wide ? "cores set" : "cores unchanged",
                 (unsigned long)(RECLAIM_LIGHT_PAUSE_NS / 1000ull),
                 (unsigned long)(RECLAIM_LIGHT_GAP_NS / 1000000ull),
                 (unsigned long)(RECLAIM_LIGHT >> 20),
                 (unsigned long)(RECLAIM_BG_PAUSE_NS / 1000000ull),
                 (unsigned long)(RECLAIM_BG_GAP_NS / 1000000ull));
    }
}

extern uint64_t g_o2n_launcher_tid;

/* A once-only line before a step, written to the card at once on the
   launcher thread (the only one that writes the log file): a log that ends
   at it shows the step never ended. */
static void mark(bool *done, const char *what)
{
    if (*done) {
        return;
    }
    *done = true;
    u64 tid = 0;
    svcGetThreadId(&tid, CUR_THREAD_HANDLE);
    O2N_INFO("memory reclaim: %s (thread %lu; if the log ends here, that step never ended)", what,
             (unsigned long)tid);
    if (tid == g_o2n_launcher_tid) {
        o2n_logfile_pump();
    }
}

static bool g_mark_pass, g_mark_copy, g_mark_give;

/* The last pass for a failed map: when it ended, and what it gave back. */
static u64 g_oom_pass_at;
static uint64_t g_oom_pass_got;

bool o2n_reclaim_oom_ready(void)
{
    if (!g_oom_pass_at) {
        return true;
    }
    uint64_t since = armTicksToNs(armGetSystemTick() - g_oom_pass_at);
    return since >= (g_oom_pass_got ? RECLAIM_OOM_GAP_NS : RECLAIM_OOM_EMPTY_GAP_NS);
}

/* RAM compression's candidates (o2n_commit_scan): marked mapped, outside the
   pools the last refresh saw, without holes, not compressed and not in use. */
static uint32_t g_hot_left; /* chunks the game kept using that a pass may still pick */
static bool zram_pick(void *ctx, uint64_t addr)
{
    (void)ctx;
    uint64_t idx = (addr - g_o2n_commit.base) >> g_o2n_commit.shift;
    if (!skipped(addr) && !o2n_commit_has_holes(&g_o2n_commit, addr) && o2n_zram_candidate(idx)) {
        if (o2n_zram_hot_before(idx)) {
            if (!g_hot_left) {
                return true;
            }
            g_hot_left--;
        }
        g_zc[g_nzc++] = addr;
    }
    return g_nzc < ZRAM_BATCH;
}

/* After a scan: a lap if one is due (o2n/zlap.h), so chunks kept out
   since the last one may go again. */
static void zram_lap_check(O2nZlapLevel level)
{
    u64 now = armGetSystemTick();
    if (!g_zlap) {
        g_zlap = now; /* the first lap counts from the first scan */
        return;
    }
    if (o2n_zlap_due(level, g_nzc, ZRAM_BATCH, armTicksToNs(now - g_zlap))) {
        g_zlap = now;
        o2n_zram_lap(level == O2N_ZLAP_WAITING, level == O2N_ZLAP_WAITING && !g_nzc);
    }
}

/* The pace of the supervisor's pass that runs now (o2n/rpace.h). */
static O2nRpace g_pace;
/* reclaim_urgent_below_mib (o2n/config.h), bytes; 0: off. */
static uint64_t g_urgent_below;

void o2n_reclaim_set_urgent_below(uint32_t mib)
{
    g_urgent_below = (uint64_t)mib << 20;
}

/* The last background look for zero pages: when it began, and what the pass
   then gave back of them. */
static u64 g_scan_at;
static uint64_t g_scan_gave;

static bool past(u64 until)
{
    return until && armGetSystemTick() >= until;
}

/* Whether the pass for waiting threads gave them what they need; false for
   other passes (oom NULL). */
static bool oom_done(O2nOomPass *oom, uint64_t got)
{
    return oom && o2n_oompass_done(
                      oom, __atomic_load_n(&g_o2n_commit.oom_waits, __ATOMIC_ACQUIRE), got);
}

/* After the zero pages: chunks compressed until want is met. Each round
   makes its copies while the game runs (low priority in a background pass),
   then gives the chunks back in pauses. With the heap as code-memory
   aliases there is no pause: a background pass puts chunks on probation
   and gives back those left alone g_pace.probe_ns (o2n/zram.h, o2n/rpace.h); a pass for a
   thread waiting for memory, or a failed map, also compresses
   chunks straight away (o2n_zram_squeeze). until: the tick no chunk or
   round starts after (0: none). oom: ends it too once no thread waits any
   more (NULL: want alone does). */
static void zram_pass(uint64_t want, uint64_t *got, uint64_t pause_ns, uint64_t gap_ns,
                      bool background, bool waiting, u64 until, O2nOomPass *oom)
{
    const O2nZlapLevel level = waiting                          ? O2N_ZLAP_WAITING
                               : background && !g_pace.short_laps ? O2N_ZLAP_CALM
                                                                  : O2N_ZLAP_SHORT;
    /* The heap as code-memory aliases: chunks go back without a pause
       (o2n_zram_commit_live), each checked against the pools here and the
       SVCs in flight there. */
    const bool live = o2n_heap_alias_on();
    uint32_t probed = 0, empty = 0;
    g_hot_left = !background || !live ? UINT32_MAX
                 : o2n_zram_calm()    ? RECLAIM_HOT_PROBES
                                      : 0;
    /* A background pass with the heap as aliases makes no pause: its rounds
       and the gap between them come from the pace (o2n/rpace.h). */
    const uint32_t rounds = background && live ? g_pace.zram_rounds : ZRAM_ROUNDS;
    const uint64_t zgap = background && live ? g_pace.zram_gap_ns : gap_ns;
    for (uint32_t round = 0; round < rounds && *got < want && !oom_hurry(background) &&
                             !oom_done(oom, *got) && !past(until) &&
                             resource_left() > RECLAIM_RESOURCE_SPARE &&
                             o2n_zram_may_give(!background || g_pace.ignore_hold);
         round++) {
        if (background && live) {
            g_stat.zr_rounds++;
        }
        if (live) {
            /* Copies left in the reserve move out of it while memory allows
               (it stops at the first map that fails), so that the next
               squeeze finds room there. */
            o2n_zram_tidy();
            memset(g_skip, 0, g_skip_words * sizeof(uint64_t));
            /* Only the pools' memory the GPU may read (zram_pools); each
               take checks again (zram.c may_take). */
            o2n_nvn_gpu_spans(skip_range, NULL);
            /* Cold chunks first: copied while the game runs, then given
               back. A pass for a thread waiting for memory takes every
               chunk on probation, however long it has been there. */
            uint32_t n = o2n_zram_cold(g_zc, ZRAM_BATCH, background ? g_pace.probe_ns : 0);
            if (n && !background) {
                /* For a thread waiting for memory: each given back before
                   its copy's store pages are mapped (there may be no memory
                   left for them first). */
                for (uint32_t i = 0; i < n; i++) {
                    *got += o2n_zram_squeeze(g_zc[i], false);
                    o2n_zram_let_by();
                }
                svcSleepThread(gap_ns);
                continue;
            }
            if (n) {
                mark(&g_mark_copy, "first RAM compression copies");
                for (uint32_t i = 0; i < n; i++) {
                    g_zr[i] = 0;
                    if (oom_hurry(background) || !o2n_zram_copy_cold(g_zc[i])) {
                        continue;
                    }
                    LowPrio lp;
                    if (background) {
                        low_enter(&lp);
                    }
                    g_zr[i] = o2n_zram_pack_copied(g_zc[i]);
                    if (background) {
                        low_leave(&lp);
                    }
                }
                mark(&g_mark_give, "first compressed chunks given back");
                for (uint32_t i = 0; i < n; i++) {
                    *got += o2n_zram_evict(g_zc[i], g_zr[i]); /* without a copy: shown again */
                    g_zr[i] = 0;
                }
                if (oom_hurry(background)) {
                    return;
                }
                svcSleepThread(zgap);
                continue;
            }
            /* None cold yet: more chunks on probation, as much as is still
               wanted; the next passes give back those left alone. */
            if (background) {
                if (((uint64_t)o2n_zram_probing() << g_o2n_commit.shift) >= want - *got ||
                    probed >= g_pace.probe_step) {
                    return;
                }
                probed += ZRAM_BATCH;
                g_nzc = 0;
                o2n_commit_scan(&g_o2n_commit, &g_zcursor, zram_pick, NULL);
                zram_lap_check(level);
                for (uint32_t i = 0; i < g_nzc; i++) {
                    o2n_zram_probe(g_zc[i]);
                }
                if (!g_nzc) {
                    if (g_pace.ignore_hold && g_hot_left && o2n_zram_hot_backoff() &&
                        ++empty < RECLAIM_OOM_EMPTY_SCANS) {
                        /* Little memory left and only chunks the game used:
                           those out longest are tried again. */
                        o2n_zram_lap(true, true);
                        continue;
                    }
                    return;
                }
                svcSleepThread(zgap);
                continue;
            }
        }
        g_nzc = 0;
        o2n_commit_scan(&g_o2n_commit, &g_zcursor, zram_pick, NULL);
        zram_lap_check(level);
        if (!g_nzc) {
            if (live && waiting && o2n_zram_hot_backoff() && ++empty < RECLAIM_OOM_EMPTY_SCANS) {
                continue; /* the lap let the next chunks go */
            }
            return;
        }
        empty = 0;
        if (live && !background) {
            for (uint32_t i = 0; i < g_nzc && *got < want && !past(until); i++) {
                *got += o2n_zram_squeeze(g_zc[i], true);
                o2n_zram_let_by();
            }
            svcSleepThread(gap_ns);
            continue;
        }
        mark(&g_mark_copy, "first RAM compression copies");
        LowPrio lp;
        if (background) {
            low_enter(&lp);
        }
        for (uint32_t i = 0; i < g_nzc; i++) {
            g_zr[i] = oom_hurry(background) ? 0 : o2n_zram_prepare(g_zc[i]);
        }
        if (background) {
            low_leave(&lp);
        }
        uint32_t next = 0;
        int more = 0;
        mark(&g_mark_give, "first compressed chunks given back");
        if (live) {
            /* At the supervisor's own priority: a chunk is busy from its
               take to its unmap, and a game thread that touches it waits. */
            for (; next < g_nzc; next++) {
                if (oom_hurry(background) || *got >= want) {
                    break;
                }
                *got += o2n_zram_commit_live(g_zc[next], g_zr[next]);
                g_zr[next] = 0;
            }
            for (; next < g_nzc; next++) {
                o2n_zram_forget(g_zr[next]);
                g_zr[next] = 0;
            }
            if (oom_hurry(background)) {
                return;
            }
            svcSleepThread(gap_ns);
            continue;
        }
        while (next < g_nzc) {
            if (oom_hurry(background) || !batch(&next, want, got, pause_ns, 3, &more)) {
                for (; next < g_nzc; next++) {
                    o2n_zram_forget(g_zr[next]);
                    g_zr[next] = 0;
                }
                return;
            }
            svcSleepThread(gap_ns);
        }
    }
}

/* failed: a map has failed (the game's, or the runtime's own of given-back
   memory): the reused runs of the kept data may go too, last. */
/* An urgent pass that took this long gets a line with its parts (log
   only). */
#define PASS_SLOW_MS 20u
#define PASS_SLOW_LINES 128u

static uint64_t ms_between(u64 a, u64 b)
{
    return armTicksToNs(b - a) / 1000000ull;
}

/* How a pass for a waiting thread ended. */
typedef enum {
    PASS_NOT_RUN, /* another thread's pass runs, or none is possible */
    PASS_CUT,     /* a refusal, a thread it could not pause or SVCs in flight it could
                     not read kept it from part of the memory */
    PASS_WHOLE,
} PassEnd;

static uint64_t pass(uint64_t want, bool background, bool light, bool failed, O2nOomPass *oom,
                     const char *who, PassEnd *end)
{
    *end = PASS_NOT_RUN;
    if (!g_ready || !g_o2n_commit.enabled || !want ||
        __atomic_exchange_n(&g_busy, 1, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    const uint64_t refused0 = g_stat.refused, blind0 = o2n_zram_blind();
    const uint32_t rc0 = g_stat.last_rc; /* kept for its log line, unless this pass sets one */
    g_stat.last_rc = 0;
    const u64 p0 = armGetSystemTick();
    if (want > RECLAIM_MAX_PASS) {
        want = RECLAIM_MAX_PASS;
    }
    mark(&g_mark_pass, "first pass starts");
    uint64_t got = 0;
    if (failed && !background && o2n_zram_on() && o2n_heap_alias_on()) {
        g_o2n_reclaim_step = "compressing first";
        zram_pass(want, &got, RECLAIM_PAUSE_NS, RECLAIM_GAP_NS, false, true,
                  p0 + armNsToTicks(RECLAIM_OOM_FIRST_NS), oom);
    }
    /* The threads have what they need: nothing else to look for. */
    const bool enough = failed && !background && (got >= want || oom_done(oom, got));
    const u64 p_first = armGetSystemTick();
    const uint64_t got_first = got;
    g_o2n_reclaim_step = "scanning";
    const bool look = !enough &&
                      (!background || !g_scan_at ||
                       o2n_rpace_scan(&g_pace, armTicksToNs(p_first - g_scan_at), g_scan_gave));
    if (!look) {
        prescan_none();
        g_stat.bg_unscanned += background;
    } else if (background) {
        g_scan_at = p_first;
        prescan_low(want + want / 4);
        g_stat.bg_scans++;
        g_stat.bg_scan_ns += armTicksToNs(armGetSystemTick() - p_first);
    } else {
        prescan(want + want / 4, false);
    }
    const u64 p_scan = armGetSystemTick();
    light = light && background;
    uint64_t pause_ns = light        ? RECLAIM_LIGHT_PAUSE_NS
                        : background ? RECLAIM_BG_PAUSE_NS
                                     : RECLAIM_PAUSE_NS;
    uint64_t gap_ns = light ? RECLAIM_LIGHT_GAP_NS : background ? RECLAIM_BG_GAP_NS : RECLAIM_GAP_NS;
    if (light) {
        g_stat.light_passes++;
    }
    if (!background) {
        __atomic_add_fetch(&g_stat.urgent_passes, 1, __ATOMIC_RELAXED);
        o2n_nvn_kept_flush_ask(); /* gpu_block_reuse: the kept blocks' memory is wanted */
        if (failed) {
            __atomic_add_fetch(&g_stat.waited_passes, 1, __ATOMIC_RELAXED);
        }
    }
    uint32_t next = 0;
    bool stopped = false;
    int more = 0;
    while (next < g_nruns && got < want && resource_left() > RECLAIM_RESOURCE_SPARE) {
        if (oom_hurry(background)) {
            stopped = true;
            break;
        }
        uint64_t got0 = got;
        bool ok = batch(&next, want, &got, pause_ns, 0, &more);
        if (got != got0) {
            o2n_commit_oom_freed(&g_o2n_commit); /* a thread waiting for memory maps again */
        }
        if (!ok) {
            stopped = true;
            break;
        }
        svcSleepThread(gap_ns); /* let the game run between pauses */
    }
    const u64 p_zero = armGetSystemTick();
    const uint64_t got_zero = got;
    if (background && look) {
        g_scan_gave = got_zero - got_first;
    }
    /* Then the data finalized pools left (o2n/giveback.h O2nGbKeep): only
       when memory must be found (a thread waiting, a failed map, the
       runtime's own map, or a background pass under O2N_RPACE_LOW). A game
       may make a pool over that data again and use it, so it goes last:
       first the runs it never made a pool over again, then, only for a map
       that failed, the others. No pause when nothing is noted. */
    for (int kind = 1; kind <= (failed ? 2 : 1); kind++) {
        if ((background && !g_pace.ignore_hold) || !g_own_on || stopped || enough ||
            !__atomic_load_n(&g_o2n_gb_keep.n, __ATOMIC_RELAXED)) {
            break;
        }
        uint32_t knext = 0, locked = 0;
        more = 1;
        while (more && got < want && resource_left() > RECLAIM_RESOURCE_SPARE) {
            if (oom_hurry(background)) {
                stopped = true;
                break;
            }
            uint64_t got0 = got;
            bool ok = batch(&knext, want, &got, pause_ns, kind, &more);
            if (got != got0) {
                o2n_commit_oom_freed(&g_o2n_commit);
            }
            if (!ok) {
                stopped = true;
                break;
            }
            if (more == 2 && ++locked > 8) {
                break;
            }
            if (more) {
                svcSleepThread(gap_ns);
            }
        }
    }
    const u64 p_keep = armGetSystemTick();
    const uint64_t got_keep = got;
    if (!stopped && !enough && got < want && o2n_zram_on()) {
        g_o2n_reclaim_step = "compressing";
        uint64_t r0 = g_stat.zr_rounds;
        u64 z0 = armGetSystemTick();
        zram_pass(want, &got, pause_ns, gap_ns, background, failed, 0, oom);
        uint64_t zr = g_stat.zr_rounds - r0, zns = armTicksToNs(armGetSystemTick() - z0);
        uint64_t slept = zr * g_pace.zram_gap_ns;
        g_stat.zr_work_ns += zns > slept ? zns - slept : 0;
    }
    if (oom_hurry(background)) {
        g_stat.yielded++;
    }
    if (got) {
        o2n_commit_oom_freed(&g_o2n_commit); /* RAM compression's part (its squeezes signal too) */
    }
    g_stat.passes++;
    g_stat.bytes += got;
    g_stat.last_bytes = got;
    *end = g_stat.refused != refused0 || g_stat.last_rc || o2n_zram_blind() != blind0 ? PASS_CUT
                                                                                      : PASS_WHOLE;
    if (!g_stat.last_rc) {
        g_stat.last_rc = rc0;
    }
    g_o2n_reclaim_step = "none";
    const u64 p_end = armGetSystemTick();
    const uint64_t chunks = g_scan.chunks, queries = g_scan.queries;
    const uint32_t nruns = g_nruns;
    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
    static uint32_t slow_told;
    if (!background && ms_between(p0, p_end) >= PASS_SLOW_MS && slow_told < PASS_SLOW_LINES) {
        slow_told++;
        O2N_INFO_LONG("memory reclaim: an urgent pass %s took %lu ms: first RAM compression %lu ms "
                      "(%lu KiB), scan %lu ms (%lu chunks, %lu "
                      "memory queries, %u runs of zero pages), zero pages %lu ms (%lu MiB), "
                      "finalized pools' data %lu ms (%lu MiB), RAM compression %lu ms (%lu MiB)%s",
                      who, (unsigned long)ms_between(p0, p_end),
                      (unsigned long)ms_between(p0, p_first), (unsigned long)(got_first >> 10),
                      (unsigned long)ms_between(p_first, p_scan), (unsigned long)chunks,
                      (unsigned long)queries, nruns, (unsigned long)ms_between(p_scan, p_zero),
                      (unsigned long)((got_zero - got_first) >> 20),
                      (unsigned long)ms_between(p_zero, p_keep),
                      (unsigned long)((got_keep - got_zero) >> 20),
                      (unsigned long)ms_between(p_keep, p_end),
                      (unsigned long)((got - got_keep) >> 20),
                      stopped ? "; stopped early" : "");
    }
    return got;
}

/* A pass for a waiting thread, or none possible, is over: gave back got
   bytes; whole: it looked at all it could take (one cut short says nothing
   when it gave nothing). */
static void oom_answer(uint64_t got, bool whole)
{
    O2nCommit *c = &g_o2n_commit;
    if (got) {
        __atomic_store_n(&c->oom_live, __atomic_load_n(&c->oom_empty, __ATOMIC_RELAXED),
                         __ATOMIC_RELEASE);
    } else if (whole) {
        __atomic_add_fetch(&c->oom_empty, 1, __ATOMIC_RELEASE);
    }
    if (got || whole) {
        __atomic_add_fetch(&c->oom_answers, 1, __ATOMIC_RELEASE);
    }
}

/* The run of waits in the exception entry (o2n/commit.h oom_run) ends when a
   map goes through there. A thread that left the entry and found its chunk
   mapped by another never comes back, so a run that has not moved for this
   long is over too: its waits must not count for the next thread. */
#define OOM_RUN_OVER_NS 1000000000ull

static void oom_run_check(u64 now)
{
    static uint32_t seen;
    static u64 since;
    uint32_t run = __atomic_load_n(&g_o2n_commit.oom_run, __ATOMIC_RELAXED);
    if (run != seen) {
        seen = run;
        since = now;
    } else if (run && armTicksToNs(now - since) >= OOM_RUN_OVER_NS) {
        __atomic_compare_exchange_n(&g_o2n_commit.oom_run, &run, 0, false, __ATOMIC_RELAXED,
                                    __ATOMIC_RELAXED);
    }
}

/* Whether it answered a waiting thread. */
static bool tick(void)
{
    u64 t = armGetSystemTick();
    if (!g_heap_sampled || armTicksToNs(t - g_heap_sampled) >= HEAP_SAMPLE_NS) {
        g_heap_sampled = t;
        struct mallinfo mi = mallinfo();
        if ((uint64_t)mi.uordblks > g_heap_used) {
            g_heap_used = (uint64_t)mi.uordblks;
        }
        if ((uint64_t)mi.arena > g_heap_most) {
            g_heap_most = (uint64_t)mi.arena;
        }
    }
    oom_run_check(t);
    uint64_t left = free_bytes();
    uint32_t frame = __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED);
    if (left < g_low_win) {
        g_low_win = left;
        g_low_win_frame = frame;
    }
    if (left < g_low_run) {
        g_low_run = left;
        g_low_run_frame = frame;
    }
    /* A map failed and a game thread waits for memory (o2n/commit.h): a
       pass now, whatever the free memory reads (the kernel's limit is what
       failed). */
    bool oom = __atomic_exchange_n(&g_o2n_commit.oom_want, 0, __ATOMIC_ACQ_REL) != 0;
    if (!g_ready || (left >= RECLAIM_BELOW && !oom)) {
        if (g_ready && g_o2n_commit.enabled && o2n_heap_alias_on()) {
            o2n_zram_tidy(); /* no pass runs: room for the reserve's copies */
        }
        if (oom) {
            oom_answer(0, true);
        }
        return oom;
    }
    u64 now = armGetSystemTick();
    /* The spacing comes from the pace (o2n/rpace.h): under 256 MiB, 2 s
       between passes lets a save's buffers take the rest before the next
       pass, so passes come every 250 ms there while they give back 32 MiB
       or more or chunks wait out their probation. An urgent prescan four
       times a second that finds nothing would stutter. While a restore hold
       runs, no chunk leaves probation: they do not count then. */
    g_pace = o2n_rpace(left, o2n_zram_may_give(false) ? o2n_zram_probing() : 0, g_last_got);
    /* Star Fox: rescan sooner only under pressure. Keep all pause caps. */
    if (!oom && left < O2N_RPACE_SHORT) {
        g_pace.scan_ns = 500000000ull;
        if (g_pace.every_ns > g_pace.scan_ns) g_pace.every_ns = g_pace.scan_ns;
        static bool noted;
        if (!noted) {
            noted = true;
            O2N_INFO("P316: background scan interval 500 ms at %lu MiB", left >> 20);
        }
    }
    uint64_t every = g_pace.every_ns;
    if (!oom && g_last_pass && armTicksToNs(now - g_last_pass) < every) {
        return false;
    }
    g_last_pass = now;
    if (oom) {
        g_stat.oom_passes++;
    }
    uint64_t want = left < RECLAIM_BELOW ? RECLAIM_BELOW - left : 0;
    want += oom ? RECLAIM_OOM_WANT : (64ull << 20);
    uint64_t refused0 = g_stat.refused;
    bool old_form = left < g_urgent_below; /* reclaim_urgent_below_mib */
    PassEnd end;
    static uint64_t spare; /* the last such pass's */
    if (oom) {
        spare = o2n_oompass_spare(g_oom_pass_at ? spare : 0, armTicksToNs(now - g_oom_pass_at));
    }
    O2nOomPass waiting = {spare, __atomic_load_n(&g_o2n_commit.oom_waits, __ATOMIC_ACQUIRE), 0};
    LowPrio aside;
    const bool no_pauses = o2n_heap_alias_on();
    if (no_pauses) {
        aside_enter(&aside, oom);
    }
    uint64_t got = pass(want, !oom && !old_form, g_pace.light && !oom && !old_form, oom,
                        oom ? &waiting : NULL,
                        oom ? "of the supervisor for a failed map" : "of the supervisor", &end);
    if (no_pauses) {
        low_leave(&aside);
    }
    g_last_got = got;
    if (oom && end != PASS_NOT_RUN) {
        g_oom_pass_at = armGetSystemTick();
        g_oom_pass_got = got;
        g_last_pass = 0; /* a background pass next, to make room before the next wait */
    }
    uint32_t why = g_stat.refused != refused0 ? o2n_gate_inflight_why() & ~g_refused_told : 0;
    g_refused_told |= why;
    if (why & O2N_GATE_REFUSED_NO_SLOT) {
        O2N_INFO("memory reclaim: pass refused: a game thread was in the gate without an "
                 "in-flight slot (all %u taken)",
                 O2N_GATE_MAX_THREADS);
    }
    if (why & O2N_GATE_REFUSED_THREADS) {
        O2N_ERR("memory reclaim: pass refused: the game has a thread the runtime's list of %u "
                "could not hold; no pass runs from here on",
                O2N_GATE_MAX_THREADS);
    }
    if (why & O2N_GATE_REFUSED_IPC) {
        O2N_INFO("memory reclaim: pass refused: a game thread's IPC message in flight could not "
                 "be read");
    }
    if (oom) {
        /* The waiting thread set it again every 5 ms during this pass; one
           that still fails sets it again within 5 ms, so the next tick runs
           no second urgent pass for a map that has succeeded meanwhile. */
        __atomic_store_n(&g_o2n_commit.oom_want, 0, __ATOMIC_RELEASE);
        oom_answer(got, end == PASS_WHOLE || !g_o2n_commit.enabled);
    }
    if (got < (1ull << 20) && (g_stat.passes & (g_stat.passes - 1))) {
        return oom; /* little to say: logged at passes 1, 2, 4, 8, ... */
    }
    O2N_INFO("memory reclaim: %lu MiB free, %lu MiB of zero pages given back (%lu runs so far: %lu "
             "kept by the kernel, %lu written meanwhile, %lu failed, %lu named by SVCs; %lu "
             "passes refused); longest pause %lu us",
             (unsigned long)(left >> 20), (unsigned long)(got >> 20), (unsigned long)g_stat.runs,
             (unsigned long)g_stat.busy, (unsigned long)g_stat.not_zero,
             (unsigned long)g_stat.failed, (unsigned long)g_stat.skipped,
             (unsigned long)g_stat.refused, (unsigned long)(g_stat.pause_ns_max / 1000));
    log_scan();
    if (g_stat.last_rc) {
        O2N_INFO("memory reclaim: a game thread could not be paused (0x%x); that pass stopped",
                 g_stat.last_rc);
        g_stat.last_rc = 0;
    }
    return oom;
}

bool o2n_reclaim_tick(void)
{
    const bool served = tick();
    /* A thread that began to wait during a background pass, which stopped
       for it, gets the next one. */
    return served || __atomic_load_n(&g_o2n_commit.oom_want, __ATOMIC_ACQUIRE);
}

uint64_t o2n_reclaim_urgent_passes(void)
{
    return __atomic_load_n(&g_stat.urgent_passes, __ATOMIC_RELAXED);
}

uint64_t o2n_reclaim_waited_passes(void)
{
    return __atomic_load_n(&g_stat.waited_passes, __ATOMIC_RELAXED);
}

uint64_t o2n_reclaim_bytes(void)
{
    return __atomic_load_n(&g_stat.bytes, __ATOMIC_RELAXED);
}

uint64_t o2n_reclaim_pause_ns(void)
{
    return __atomic_load_n(&g_stat.pause_ns_total, __ATOMIC_RELAXED);
}

uint64_t o2n_reclaim_pauses(void)
{
    return __atomic_load_n(&g_stat.pauses, __ATOMIC_RELAXED);
}

bool o2n_reclaim_ran_short(void)
{
    return __atomic_load_n(&g_low_run, __ATOMIC_RELAXED) < RECLAIM_BELOW;
}

uint64_t o2n_reclaim_now(uint64_t want, bool failed)
{
    if (!g_ready) {
        return 0;
    }
    u64 now = armGetSystemTick();
    if (g_last_now && armTicksToNs(now - g_last_now) < RECLAIM_NOW_EVERY_NS) {
        return 0;
    }
    g_last_now = now;
    PassEnd end;
    return pass(want, false, false, failed, NULL, "on the graphics service thread for a GPU map", &end);
}

/* The largest block one allocation gets, to 64 KiB, below hi. */
static uint64_t largest_block(uint64_t hi)
{
    uint64_t lo = 0;
    while (hi - lo > (64u << 10)) {
        uint64_t mid = ((lo + hi) / 2) & ~(uint64_t)0xFFFF;
        if (mid <= lo) {
            break;
        }
        void *p = malloc(mid);
        if (p) {
            free(p);
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return lo;
}

void o2n_heap_text(char *buf, size_t cap, bool largest)
{
    struct mallinfo mi = mallinfo();
    uint64_t arena = (uint64_t)mi.arena, inside = (uint64_t)mi.fordblks;
    int n = snprintf(buf, cap, "%lu of %lu KiB taken, %lu in use, %lu free in it",
                     (unsigned long)(arena >> 10), (unsigned long)(O2N_LAUNCHER_HEAP >> 10),
                     (unsigned long)((uint64_t)mi.uordblks >> 10),
                     (unsigned long)(inside >> 10));
    if (largest && n > 0 && (size_t)n < cap) {
        uint64_t left = arena < O2N_LAUNCHER_HEAP ? O2N_LAUNCHER_HEAP - arena : 0;
        snprintf(buf + n, cap - (size_t)n, ", largest block %lu KiB",
                 (unsigned long)(largest_block(left + inside + (64u << 10)) >> 10));
    }
}

bool o2n_heap_room(uint64_t a, uint64_t b, uint64_t margin)
{
    void *pa = a ? memalign(0x1000, a) : NULL;
    void *pb = b && (pa || !a) ? memalign(0x1000, b) : NULL;
    void *pm = margin && (pa || !a) && (pb || !b) ? malloc(margin) : NULL;
    bool ok = (pa || !a) && (pb || !b) && (pm || !margin);
    free(pm);
    free(pb);
    free(pa);
    return ok;
}

/* The pages a chunk with holes still has, of 16 chunks spread over the heap:
   on average, in tenths. */
static uint32_t hole_pages(void)
{
    const O2nCommit *c = &g_o2n_commit;
    const uint64_t size = 1ull << c->shift, chunks = c->limit >> c->shift;
    uint64_t pages = 0;
    uint32_t n = 0;
    for (uint32_t part = 0; c->holes && part < 16; part++) {
        for (uint64_t k = chunks * part / 16; k < chunks * (part + 1) / 16; k++) {
            const uint64_t at = c->base + (k << c->shift);
            if (!o2n_commit_mapped(c, at) || !o2n_commit_has_holes(c, at)) {
                continue;
            }
            n++;
            for (uint64_t a = o2n_heap_b(at), end = a + size; a < end;) {
                MemoryInfo mi;
                u32 pi;
                if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || mi.addr + mi.size <= a) {
                    break;
                }
                const uint64_t to = mi.addr + mi.size < end ? mi.addr + mi.size : end;
                pages += mi.type == MemType_Unmapped ? 0 : (to - a) / O2N_COMMIT_PAGE;
                a = to;
            }
            break;
        }
    }
    return n ? (uint32_t)(pages * 10 / n) : 0;
}

/* The memory of the chunks that could not be taken, by what the kernel says
   of it. */
typedef struct {
    uint64_t lo, hi; /* the memory block last asked for */
    uint32_t attr, perm;
    uint64_t dev, ipc, other, plain; /* bytes */
    uint32_t part, looked, zero;     /* of the device's chunks: one in HELD_PARTS read */
    struct {
        uint64_t at, size;
        uint32_t attr, perm;
    } run, top[4]; /* the longest three (and one that falls out) */
} HeldBy;

/* Reads one chunk in this many a census, others each time: a device keeps its
   memory mapped, so how much of it holds only zeros shows what the game
   asked for and never filled. */
#define HELD_PARTS 64u

static void held_run_end(HeldBy *h)
{
    for (uint32_t k = 0; k < 3; k++) {
        if (h->run.size > h->top[k].size) {
            memmove(&h->top[k + 1], &h->top[k], (3 - k) * sizeof(h->top[0]));
            h->top[k] = h->run;
            break;
        }
    }
    h->run.size = 0;
}

static void held_by(void *ctx, uint64_t addr, uint64_t size)
{
    HeldBy *h = ctx;
    if (addr < h->lo || addr >= h->hi) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) {
            return;
        }
        h->lo = mi.addr;
        h->hi = mi.addr + mi.size;
        h->attr = mi.attr;
        h->perm = mi.perm;
    }
    *(h->attr & MemAttr_IsDeviceMapped ? &h->dev
      : h->attr & MemAttr_IsIpcMapped  ? &h->ipc
      : h->attr || h->perm != Perm_Rw  ? &h->other
                                       : &h->plain) += size;
    if ((h->attr & MemAttr_IsDeviceMapped) && (h->perm & Perm_R) && addr + size <= h->hi &&
        (addr / size) % HELD_PARTS == h->part) {
        h->looked++;
        h->zero += o2n_safe_all_zero((const void *)(uintptr_t)addr, size) == 1;
    }
    if (h->run.size && (h->run.at + h->run.size != addr || h->run.attr != h->attr ||
                        h->run.perm != h->perm)) {
        held_run_end(h);
    }
    if (!h->run.size) {
        h->run.at = addr;
        h->run.attr = h->attr;
        h->run.perm = h->perm;
    }
    h->run.size += size;
}

/* The heap by why its memory is there (o2n/zram.h O2nZramCensus). */
static void log_census(void)
{
    if (!o2n_zram_on() || !g_skip || __atomic_exchange_n(&g_busy, 1, __ATOMIC_ACQUIRE)) {
        return;
    }
    O2nZramCensus z;
    memset(g_skip, 0, g_skip_words * sizeof(uint64_t));
    o2n_nvn_gpu_spans(skip_range, NULL);
    o2n_zram_census(g_skip, &z);
    static HeldBy h;
    static uint32_t part, looked, zero; /* of the whole run */
    memset(&h, 0, sizeof(h));
    h.part = part++ % HELD_PARTS;
    o2n_zram_each_held(g_skip, held_by, &h);
    held_run_end(&h);
    looked += h.looked;
    zero += h.zero;
    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
    const uint32_t s = 20 - g_o2n_commit.shift, pages = hole_pages();
    O2N_INFO_LONG("memory: the heap's %u MiB: %u compressed, %u on probation, %u the GPU may read, "
                  "%u in chunks with pages given back (%u.%u of 16 there on average), %u do not "
                  "compress, %u in use again and again, %u could not be taken, %u out for this "
                  "lap, %u may be taken",
                  z.all >> s, z.packed >> s, z.probing >> s, z.gpu >> s, z.holes >> s, pages / 10,
                  pages % 10, z.hard >> s, z.used >> s, z.held >> s, z.lap >> s, z.left >> s);
    O2N_INFO_LONG("memory: of the %u MiB that could not be taken a device (audio, GPU) maps %lu "
                  "(only zeros in %u of %u chunks read so far), an IPC request %lu, %lu have "
                  "another state, %lu are plain now; the longest ranges: 0x%lx +%lu KiB (attr "
                  "0x%x perm %u), 0x%lx +%lu KiB (0x%x %u), 0x%lx +%lu KiB (0x%x %u)",
                  z.held >> s, (unsigned long)(h.dev >> 20), zero, looked,
                  (unsigned long)(h.ipc >> 20), (unsigned long)(h.other >> 20),
                  (unsigned long)(h.plain >> 20), (unsigned long)h.top[0].at,
                  (unsigned long)(h.top[0].size >> 10), h.top[0].attr, h.top[0].perm,
                  (unsigned long)h.top[1].at, (unsigned long)(h.top[1].size >> 10),
                  h.top[1].attr, h.top[1].perm, (unsigned long)h.top[2].at,
                  (unsigned long)(h.top[2].size >> 10), h.top[2].attr, h.top[2].perm);
}

void o2n_reclaim_log_status(bool final)
{
    if (g_low_win != UINT64_MAX && (g_low_win < RECLAIM_BELOW || final)) {
        O2N_INFO("memory: least free %lu MiB since the last status line (at %u frames "
                 "presented); least in the run %lu MiB (at %u frames)",
                 (unsigned long)(g_low_win >> 20), g_low_win_frame,
                 (unsigned long)(g_low_run >> 20), g_low_run_frame);
    }
    g_low_win = UINT64_MAX;
    if (g_heap_most > g_heap_logged || final) {
        g_heap_logged = g_heap_most;
        O2N_INFO("memory: the runtime heap had at most %lu KiB taken (of %lu MiB), %lu KiB in use",
                 (unsigned long)(g_heap_most >> 10), (unsigned long)(O2N_LAUNCHER_HEAP >> 20),
                 (unsigned long)(g_heap_used >> 10));
    }
    if (!g_ready || !g_stat.passes) {
        return;
    }
    O2N_INFO("memory reclaim: %lu MiB given back in %lu passes (%lu light; %lu pauses, longest "
             "%lu us; %lu for a failed map, %lu stopped for one); %lu MiB free, system resource "
             "%lu KiB left%s",
             (unsigned long)(g_stat.bytes >> 20), (unsigned long)g_stat.passes,
             (unsigned long)g_stat.light_passes, (unsigned long)g_stat.pauses,
             (unsigned long)(g_stat.pause_ns_max / 1000),
             (unsigned long)g_stat.oom_passes, (unsigned long)g_stat.yielded,
             (unsigned long)(free_bytes() >> 20),
             (unsigned long)(resource_left() >> 10), final ? "; final" : "");
    if (g_stat.bg_scans) {
        O2N_INFO("memory reclaim: background passes looked for zero pages %lu times, %lu ms of "
                 "time in all; %lu passes went without a look",
                 (unsigned long)g_stat.bg_scans, (unsigned long)(g_stat.bg_scan_ns / 1000000ull),
                 (unsigned long)g_stat.bg_unscanned);
    }
    if (g_stat.zr_rounds) {
        O2N_INFO("memory reclaim: background RAM compression rounds %lu, %lu us of work a round "
                 "on average; urgent passes %lu (%lu for a thread waiting or a failed map)",
                 (unsigned long)g_stat.zr_rounds,
                 (unsigned long)(g_stat.zr_work_ns / g_stat.zr_rounds / 1000ull),
                 (unsigned long)g_stat.urgent_passes, (unsigned long)g_stat.waited_passes);
    }
    log_scan();
    log_census();
}

typedef struct {
    uint64_t addr;
    uint32_t rc;
} RestoreArg;

static void restore_later(void *p)
{
    RestoreArg *a = p;
    svcSleepThread(5000000);
    a->rc = svcSetMemoryPermission((void *)(uintptr_t)a->addr, O2N_COMMIT_PAGE, Perm_Rw);
}

/* At boot, on the first two chunks of the heap range: a part of a chunk and
   a whole chunk given back and touched again (the exception entry maps the
   hole, or the chunk), and a write to a read-only page that another thread
   makes writable 5 ms later (the entry retries the permission fault).
   Everything is undone. A failure turns reclaims off; a broken exception
   entry stops the boot here (the summary says so). */
static bool self_test(void)
{
    O2nCommit *c = &g_o2n_commit;
    uint64_t chunk = 1ull << c->shift, base = c->base, page = O2N_COMMIT_PAGE;
    if (chunk < 16 * page || c->limit || !c->enabled) {
        O2N_INFO("memory reclaim self-test: skipped (chunk 0x%lx, limit 0x%lx, enabled %u)",
                 (unsigned long)chunk, (unsigned long)c->limit, c->enabled);
        return false;
    }
    o2n_summary_write("Stopped in the memory reclaim self-test at boot (a touch of a page it gave "
                      "back did not resume). See last.log.");
    O2N_INFO("memory reclaim self-test: on 0x%lx (if the log ends here, the exception entry does "
             "not map a reclaimed page again)",
             (unsigned long)base);
    o2n_logfile_pump();
    __atomic_store_n(&c->limit, 2 * chunk, __ATOMIC_RELEASE);
    bool ok = o2n_commit_range(c, base, 2 * chunk) == 0;
    volatile uint64_t *w = (volatile uint64_t *)(uintptr_t)base;
    MemoryInfo mi;
    u32 pi;
    uint64_t rep0 = c->repeats;
    O2nReclaimResult part = O2N_RECLAIM_BUSY, whole = O2N_RECLAIM_BUSY, again = O2N_RECLAIM_BUSY;
    uint32_t hole_type = 0xff, perm_rc = 0xffffffff;
    uint64_t back = 1;
    if (ok) {
        w[0] = 0x0123456789abcdefull; /* page 0 is not zero */
        part = o2n_commit_reclaim(c, base + 4 * page, 4 * page, &k_ops);
        svcQueryMemory(&mi, &pi, base + 5 * page);
        hole_type = mi.type;
        back = w[(5 * page) / 8 + 1];            /* a hole: mapped again by the entry */
        w[(6 * page) / 8] = 6;                    /* and written */
        again = o2n_commit_reclaim(c, base + 12 * page, 4 * page, &k_ops);
        whole = o2n_commit_reclaim(c, base + chunk, chunk, &k_ops);
        back |= *(volatile uint64_t *)(uintptr_t)(base + chunk + 64); /* mapped again */
        /* A permission fault the entry retries. */
        RestoreArg ra = {base + 8 * page, 0xffffffff};
        Thread t;
        if (R_SUCCEEDED(svcSetMemoryPermission((void *)(uintptr_t)ra.addr, page, Perm_R)) &&
            R_SUCCEEDED(threadCreate(&t, restore_later, &ra, NULL, 0x2000, 0x2c, -2))) {
            threadStart(&t);
            w[(8 * page) / 8] = 8;
            threadWaitForExit(&t);
            threadClose(&t);
            perm_rc = ra.rc;
        }
        ok = part == O2N_RECLAIM_DONE && hole_type == MemType_Unmapped && back == 0 &&
             w[(6 * page) / 8] == 6 && again == O2N_RECLAIM_DONE && whole == O2N_RECLAIM_DONE &&
             perm_rc == 0 && w[(8 * page) / 8] == 8 && w[0] == 0x0123456789abcdefull;
    }
    O2N_INFO("memory reclaim self-test: part of a chunk %d (then state 0x%x), touched again reads "
             "%s; whole chunk %d; read-only write retried (restore 0x%x); %lu retries -> %s",
             part, hole_type, back ? "not zero" : "zero", whole, perm_rc,
             (unsigned long)(c->repeats - rep0), ok ? "ok" : "FAILED");
    __atomic_store_n(&c->limit, 0, __ATOMIC_RELEASE);
    o2n_commit_release(c, o2n_heap_unmap);
    svcQueryMemory(&mi, &pi, base);
    return ok && mi.type == MemType_Unmapped;
}

/* With own-memory reclaims, at boot, on two chunks near the top of the side range
   (inside the give-back's range, below the NVN self-test's 4 MiB, before any
   queue uses the range): a run that is not all zero is kept and stays
   writable; a zero chunk is given back and touched (the exception entry maps
   it again, it reads zero, its bit is cleared); a write to a read-only page
   that another thread makes writable 5 ms later is retried (`own` set).
   Everything is undone, the counters too. A failure leaves own-memory reclaims off;
   a broken exception entry stops the boot here (the summary says so). */
static bool own_self_test(void)
{
    O2nGiveback *g = &g_o2n_gb;
    uint64_t side = g_o2n_gate.lazy_side, page = O2N_COMMIT_PAGE;
    uint64_t a = side ? side + O2N_SIDE_SIZE - (4ull << 20) - 4 * OWN_CHUNK : 0;
    if (!a || !g->bits || a < g->base || a + 2 * OWN_CHUNK > g->base + g->size) {
        O2N_INFO("memory reclaim: own-memory self-test: skipped (side range 0x%lx, give-back "
                 "range 0x%lx+0x%lx)",
                 (unsigned long)side, (unsigned long)g->base, (unsigned long)g->size);
        return false;
    }
    uint32_t mrc = o2n_commit_svc_map(a, 2 * OWN_CHUNK);
    if (mrc) {
        O2N_INFO("memory reclaim: own-memory self-test: MapPhysicalMemory(0x%lx) -> 0x%x",
                 (unsigned long)a, mrc);
        return false;
    }
    uint64_t given0 = g->given, peak0 = g->peak, taken0 = g->taken, faults0 = g->faults,
             reclaimed0 = g->reclaimed, rep0 = g_o2n_commit.repeats;
    o2n_summary_write("Stopped in the own-memory self-test at boot (a touch of a chunk it gave "
                      "back did not resume). See last.log.");
    O2N_INFO("memory reclaim: own-memory self-test on 0x%lx (if the log ends here, the exception "
             "entry does not map a chunk given back again)",
             (unsigned long)a);
    o2n_logfile_pump();
    __atomic_store_n(&g->own, 1, __ATOMIC_RELEASE);
    volatile uint64_t *w = (volatile uint64_t *)(uintptr_t)a;
    const uint64_t second = OWN_CHUNK / 8;
    w[second + 3] = 0x5a5a5a5a; /* the second chunk is not zero */
    O2nReclaimResult nz = o2n_gb_reclaim(g, a, 2 * OWN_CHUNK, &k_ops);
    w[second + 4] = 4; /* writable again */
    O2nReclaimResult done = o2n_gb_reclaim(g, a, OWN_CHUNK, &k_ops);
    MemoryInfo mi;
    u32 pi;
    svcQueryMemory(&mi, &pi, a);
    uint32_t gone = mi.type;
    bool marked = o2n_gb_is_out(g, a);
    uint64_t back = w[7]; /* the entry maps it again: reads zero */
    bool cleared = !o2n_gb_is_out(g, a) && g->faults == faults0 + 1;
    RestoreArg ra = {a + 2 * page, 0xffffffff};
    Thread t;
    if (R_SUCCEEDED(svcSetMemoryPermission((void *)(uintptr_t)ra.addr, page, Perm_R)) &&
        R_SUCCEEDED(threadCreate(&t, restore_later, &ra, NULL, 0x2000, 0x2c, -2))) {
        threadStart(&t);
        w[(2 * page) / 8] = 8;
        threadWaitForExit(&t);
        threadClose(&t);
    }
    bool ok = nz == O2N_RECLAIM_NOT_ZERO && done == O2N_RECLAIM_DONE &&
              gone == MemType_Unmapped && marked && back == 0 && cleared && ra.rc == 0 &&
              w[(2 * page) / 8] == 8 && w[second + 3] == 0x5a5a5a5a && w[second + 4] == 4;
    O2N_INFO("memory reclaim: own-memory self-test: not zero %d, zero chunk %d (then state 0x%x, "
             "%s), touched again reads %s (%s); read-only write retried (restore 0x%x); %lu "
             "retries -> %s",
             nz, done, gone, marked ? "marked" : "not marked", back ? "not zero" : "zero",
             cleared ? "mark cleared" : "mark kept", ra.rc,
             (unsigned long)(g_o2n_commit.repeats - rep0), ok ? "ok" : "FAILED");
    uint32_t urc = o2n_commit_svc_unmap(a, 2 * OWN_CHUNK);
    (void)o2n_gb_forget(g, a, 2 * OWN_CHUNK);
    g->given = given0;
    g->peak = peak0;
    g->taken = taken0;
    g->faults = faults0;
    g->reclaimed = reclaimed0;
    svcQueryMemory(&mi, &pi, a);
    ok = ok && urc == 0 && mi.type == MemType_Unmapped;
    if (!ok) {
        __atomic_store_n(&g->own, 0, __ATOMIC_RELEASE);
    }
    return ok;
}

void o2n_reclaim_own(void)
{
    if (!g_ready || !g_own_hi) {
        O2N_INFO("memory reclaim: the memory the game maps itself is not given back (reclaims "
                 "are off, or there is no range for it)");
        return;
    }
    if (!o2n_nvn_gb_ready()) {
        O2N_INFO("memory reclaim: the memory the game maps itself is not given back (the "
                 "give-back cannot cover the alias region)");
        return;
    }
    if (!own_self_test()) {
        O2N_ERR("memory reclaim: own-memory self-test failed; the memory the game maps itself "
                "is only counted");
        return;
    }
    g_own_on = true;
    O2N_INFO("memory reclaim: own memory: passes also give back all-zero 64 KiB chunks of the "
             "memory the game maps itself (0x%lx..0x%lx) outside the NVN pools, in runs of at "
             "most %lu KiB",
             (unsigned long)g_own_lo, (unsigned long)g_own_hi,
             (unsigned long)(OWN_RUN_MAX >> 10));
}

bool o2n_reclaim_init(void)
{
    O2nCommit *c = &g_o2n_commit;
    if (!c->bitmap) {
        return false;
    }
    size_t words = o2n_commit_bitmap_words(c->cap, c->shift);
    uint64_t *holes = calloc(words, sizeof(uint64_t));
    g_skip = calloc(words, sizeof(uint64_t));
    if (!holes || !g_skip) {
        free(holes);
        free(g_skip);
        g_skip = NULL;
        O2N_ERR("memory reclaim: no memory for its bitmaps (%zu words); reclaims are off", words);
        return false;
    }
    g_skip_words = words;
    own_range();
    o2n_commit_set_holes(c, holes);
    if (!self_test()) {
        o2n_commit_set_holes(c, NULL);
        free(holes);
        O2N_ERR("memory reclaim: self-test failed; reclaims are off");
        return false;
    }
    g_ready = true;
    return true;
}
