/*
 * SVC gate dispatcher. Runs on game threads: see the rules in gate.h.
 * Built with -mgeneral-regs-only.
 */

#include "o2n/gate.h"

#include <switch/types.h>
#include <switch/kernel/svc.h>
#include <switch/arm/counter.h>
#include <switch/arm/tls.h>
#include <switch/result.h>

#include "o2n/blockkeep.h"
#include "o2n/config.h"
#include "o2n/ipc.h"
#include "o2n/log.h"
#include "o2n/commit.h"
#include "o2n/commit_boot.h"
#include "o2n/gfx.h"
#include "o2n/giveback.h"
#include "o2n/spin.h"
#include "o2n/lockspin.h"
#include "o2n/sched.h"
#include "o2n/util.h"

#define RC_NOT_IMPLEMENTED 0x4201u /* kernel NotImplemented */
#define RC_INVALID_SIZE 0xCA01u    /* kernel InvalidSize */
#define RC_OUT_OF_RESOURCE 0xCE01u /* kernel OutOfResource */
#define RC_OUT_OF_MEMORY 0xD001u   /* kernel OutOfMemory */
#define RC_INVALID_CURRENT_MEMORY 0xD401u /* kernel InvalidCurrentMemory: range in use */
#define RC_INVALID_MEMORY_REGION 0xDC01u  /* kernel InvalidMemoryRegion */

/* Physical memory kept back from the game's view (GetInfo UsedMemorySize).
 * The game sizes its heap as "free minus 1 MiB"; the launcher needs room for
 * the heap-start correction below and its own allocations. */
#define HEAP_HEADROOM (8ULL << 20)
/* What a game yield (svcSleepThread 0, -1, -2) becomes; see case 0x0B. */
#define YIELD_SLEEP_NS O2N_GATE_YIELD_SLEEP_NS
static bool g_yield_told;
O2nGateSleeps g_o2n_gate_sleeps;

#define STATE_CODE 0x03
#define STATE_CODE_DATA 0x04
#define STATE_ALIAS_CODE 0x08
#define STATE_ALIAS_CODE_DATA 0x09
#define STATE_INACCESSIBLE 0x10

O2nGateConfig g_o2n_gate;
O2nStopInfo g_o2n_stop;
O2nGateStats g_o2n_gate_stats;
uint32_t g_o2n_lock_spin_mode;
bool g_o2n_lock_spin_on;
uint64_t g_o2n_frame_tls;
uint64_t g_o2n_feed_tls;
O2nFrameWaits g_o2n_feed_waits;
O2nFrameWaits g_o2n_frame_waits;
uint64_t g_o2n_hid_shmem;

static int g_stop_claimed;
static uint32_t g_svc_logged[0x100];
static uint32_t g_unimpl_logged[0x80];
static uint32_t g_untold_logged; /* refused map picks answered as in use, logged */

static const char *const k_svc_names[0x37] = {
    [0x01] = "SetHeapSize",
    [0x02] = "SetMemoryPermission",
    [0x03] = "SetMemoryAttribute",
    [0x04] = "MapMemory",
    [0x05] = "UnmapMemory",
    [0x06] = "QueryMemory",
    [0x07] = "ExitProcess",
    [0x08] = "CreateThread",
    [0x09] = "StartThread",
    [0x0A] = "ExitThread",
    [0x0B] = "SleepThread",
    [0x0C] = "GetThreadPriority",
    [0x0D] = "SetThreadPriority",
    [0x0E] = "GetThreadCoreMask",
    [0x0F] = "SetThreadCoreMask",
    [0x10] = "GetCurrentProcessorNumber",
    [0x11] = "SignalEvent",
    [0x12] = "ClearEvent",
    [0x13] = "MapSharedMemory",
    [0x14] = "UnmapSharedMemory",
    [0x15] = "CreateTransferMemory",
    [0x16] = "CloseHandle",
    [0x17] = "ResetSignal",
    [0x18] = "WaitSynchronization",
    [0x19] = "CancelSynchronization",
    [0x1A] = "ArbitrateLock",
    [0x1B] = "ArbitrateUnlock",
    [0x1C] = "WaitProcessWideKeyAtomic",
    [0x1D] = "SignalProcessWideKey",
    [0x1E] = "GetSystemTick",
    [0x1F] = "ConnectToNamedPort",
    [0x20] = "SendSyncRequestLight",
    [0x21] = "SendSyncRequest",
    [0x22] = "SendSyncRequestWithUserBuffer",
    [0x23] = "SendAsyncRequestWithUserBuffer",
    [0x24] = "GetProcessId",
    [0x25] = "GetThreadId",
    [0x26] = "Break",
    [0x27] = "OutputDebugString",
    [0x28] = "ReturnFromException",
    [0x29] = "GetInfo",
    [0x2A] = "FlushEntireDataCache",
    [0x2B] = "FlushDataCache",
    [0x2C] = "MapPhysicalMemory",
    [0x2D] = "UnmapPhysicalMemory",
    [0x2E] = "GetDebugFutureThreadInfo",
    [0x2F] = "GetLastThreadInfo",
    [0x30] = "GetResourceLimitLimitValue",
    [0x31] = "GetResourceLimitCurrentValue",
    [0x32] = "SetThreadActivity",
    [0x33] = "GetThreadContext3",
    [0x34] = "WaitForAddress",
    [0x35] = "SignalToAddress",
    [0x36] = "SynchronizePreemptionState",
};

static const char *svc_name(uint32_t n)
{
    if (n < O2N_ARRAY_SIZE(k_svc_names) && k_svc_names[n]) {
        return k_svc_names[n];
    }
    return "?";
}

const char *o2n_gate_svc_name(uint32_t n)
{
    return svc_name(n);
}

/* 0: free slot. A closed handle is cleared; a value the kernel reuses for
   another object fails the stall report's thread calls, which skip it. */
static uint32_t g_threads[O2N_GATE_MAX_THREADS];
static uint32_t g_threads_full; /* a game thread the list could not hold */
/* Its thread id (0: not known) and its own priority (gate.h
   o2n_gate_own_priority): written before the thread starts, the id last, and
   the id cleared before the slot is free again. */
static uint64_t g_thread_id[O2N_GATE_MAX_THREADS];
static int32_t g_thread_prio[O2N_GATE_MAX_THREADS];

void o2n_gate_note_thread(uint32_t handle)
{
    for (uint32_t i = 0; handle && i < O2N_GATE_MAX_THREADS; i++) {
        uint32_t z = 0;
        if (__atomic_compare_exchange_n(&g_threads[i], &z, handle, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            u64 tid = 0;
            s32 prio = -1;
            if (R_SUCCEEDED(svcGetThreadId(&tid, handle)) &&
                R_SUCCEEDED(svcGetThreadPriority(&prio, handle))) {
                __atomic_store_n(&g_thread_prio[i], prio, __ATOMIC_RELAXED);
                __atomic_store_n(&g_thread_id[i], tid, __ATOMIC_RELEASE);
            }
            return;
        }
    }
    if (handle) {
        /* A reclaim could not pause it: none runs from here on. */
        __atomic_store_n(&g_threads_full, 1, __ATOMIC_RELEASE);
    }
}

static void forget_thread(uint32_t handle)
{
    for (uint32_t i = 0; handle && i < O2N_GATE_MAX_THREADS; i++) {
        uint32_t h = handle;
        if (__atomic_load_n(&g_threads[i], __ATOMIC_ACQUIRE) == handle) {
            __atomic_store_n(&g_thread_id[i], 0, __ATOMIC_RELEASE);
        }
        __atomic_compare_exchange_n(&g_threads[i], &h, 0, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_RELAXED);
    }
}

/* The place of the thread with that id, or O2N_GATE_MAX_THREADS. */
static uint32_t thread_place(uint64_t tid)
{
    uint32_t i = 0;
    while (i < O2N_GATE_MAX_THREADS &&
           (!tid || __atomic_load_n(&g_thread_id[i], __ATOMIC_ACQUIRE) != tid)) {
        i++;
    }
    return i;
}

int32_t o2n_gate_own_priority(uint64_t *tid)
{
    u64 id = 0;
    if (R_FAILED(svcGetThreadId(&id, CUR_THREAD_HANDLE))) {
        id = 0;
    }
    if (tid) {
        *tid = id;
    }
    uint32_t i = thread_place(id);
    return i < O2N_GATE_MAX_THREADS ? __atomic_load_n(&g_thread_prio[i], __ATOMIC_ACQUIRE) : -1;
}

uint32_t o2n_gate_threads(uint32_t *out, uint32_t max)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < O2N_GATE_MAX_THREADS && n < max; i++) {
        uint32_t h = __atomic_load_n(&g_threads[i], __ATOMIC_ACQUIRE);
        if (h) {
            out[n++] = h;
        }
    }
    return n;
}

void o2n_gate_reset(void)
{
    o2n_memset(&g_o2n_gate, 0, sizeof(g_o2n_gate));
    o2n_memset(&g_o2n_stop, 0, sizeof(g_o2n_stop));
    o2n_memset(&g_o2n_gate_stats, 0, sizeof(g_o2n_gate_stats));
    o2n_memset(g_svc_logged, 0, sizeof(g_svc_logged));
    o2n_memset(g_unimpl_logged, 0, sizeof(g_unimpl_logged));
    o2n_memset(g_threads, 0, sizeof(g_threads));
    o2n_memset(g_thread_id, 0, sizeof(g_thread_id));
    o2n_memset(g_thread_prio, 0, sizeof(g_thread_prio));
    __atomic_store_n(&g_stop_claimed, 0, __ATOMIC_RELEASE);
}

static uint64_t raw_info(uint32_t id);

void o2n_gate_lazy_setup(uint64_t base, uint64_t b, uint64_t cap, uint64_t heap,
                         uint64_t alias)
{
    g_o2n_gate.lazy_base = base;
    g_o2n_gate.lazy_b = b;
    g_o2n_gate.lazy_cap = cap;
    g_o2n_gate.lazy_alias = alias;
    g_o2n_gate.lazy_heap = heap;
    g_o2n_gate.lazy_used7 = raw_info(7) + HEAP_HEADROOM;
    g_o2n_gate.lazy_used22 = raw_info(22) + HEAP_HEADROOM;
    __atomic_store_n(&g_o2n_gate.lazy, true, __ATOMIC_RELEASE);
}

uint64_t g_o2n_self_start, g_o2n_self_end; /* the runtime NSO, set at startup */

void o2n_gate_describe(uint64_t addr, char *out, unsigned outsz)
{
    if (addr >= g_o2n_self_start && addr < g_o2n_self_end) {
        o2n_snprintf(out, outsz, "o2n+0x%lx", (unsigned long)(addr - g_o2n_self_start));
        return;
    }
    for (uint32_t k = 0; k < g_o2n_gate.module_count; k++) {
        const O2nGateModule *m = &g_o2n_gate.modules[k];
        if (addr >= m->start && addr < m->end) {
            o2n_snprintf(out, outsz, "%s+0x%lx", m->name, (unsigned long)(addr - m->start));
            return;
        }
    }
    if (addr >= g_o2n_gate.cave_start && addr < g_o2n_gate.cave_end) {
        o2n_snprintf(out, outsz, "cave+0x%lx", (unsigned long)(addr - g_o2n_gate.cave_start));
        return;
    }
    for (uint32_t k = 0; k < g_o2n_gate.hidden_count; k++) {
        const O2nGateModule *m = &g_o2n_gate.hidden[k];
        if (addr >= m->start && addr < m->end) {
            o2n_snprintf(out, outsz, "%s+0x%lx", m->name, (unsigned long)(addr - m->start));
            return;
        }
    }
    o2n_snprintf(out, outsz, "0x%lx", (unsigned long)addr);
}

/* True if [addr, addr + size) is plain read-write heap memory. */
static bool heap_usable(uint64_t addr, uint64_t size, MemoryInfo *mi)
{
    u32 pi;
    if (R_FAILED(svcQueryMemory(mi, &pi, addr))) {
        o2n_memset(mi, 0, sizeof(*mi));
        return false;
    }
    return mi->type == MemType_Heap && (mi->perm & Perm_Rw) == Perm_Rw && mi->attr == 0 &&
           mi->addr <= addr && mi->addr + mi->size >= addr + size;
}

static uint64_t raw_info(uint32_t id)
{
    uint64_t a[8];
    o2n_memset(a, 0, sizeof(a));
    a[1] = id;
    a[2] = CUR_PROCESS_HANDLE;
    o2n_svc_invoke(a, 0x29);
    if ((uint32_t)a[0]) {
        return 0;
    }
    uint64_t own = id == 7 || id == 22 ? g_o2n_gate.own_bytes : 0;
    return a[1] > own ? a[1] - own : 0;
}

/* Start of the game's heap: the first byte after the launcher's reserve. */
static uint64_t game_heap_start(void)
{
    return g_o2n_gate.heap_base + g_o2n_gate.heap_reserve;
}

static bool mapped_with(uint64_t addr, uint64_t size, u32 perm)
{
    if (!size || addr + size < addr) {
        return false;
    }
    uint64_t end = addr + size;
    while (addr < end) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, addr)) || (mi.perm & perm) != perm ||
            mi.type == 0) {
            return false;
        }
        uint64_t next = mi.addr + mi.size;
        if (next <= addr) {
            return false;
        }
        addr = next;
    }
    return true;
}

bool o2n_gate_readable(uint64_t addr, uint64_t size)
{
    return mapped_with(addr, size, Perm_R);
}

bool o2n_gate_writable(uint64_t addr, uint64_t size)
{
    return mapped_with(addr, size, Perm_Rw);
}

static void stop(int reason, uint64_t code, uint64_t arg0, uint64_t arg1, uint64_t site,
                 const char *what)
{
    int expected = 0;
    if (__atomic_compare_exchange_n(&g_stop_claimed, &expected, 1, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
        u64 tid = 0;
        svcGetThreadId(&tid, CUR_THREAD_HANDLE);
        g_o2n_stop.code = code;
        g_o2n_stop.arg0 = arg0;
        g_o2n_stop.arg1 = arg1;
        g_o2n_stop.site = site;
        g_o2n_stop.thread_id = tid;
        o2n_strlcpy(g_o2n_stop.what, what ? what : "", sizeof(g_o2n_stop.what));
        __atomic_store_n(&g_o2n_stop.reason, reason, __ATOMIC_RELEASE);
    }
}

void o2n_gate_stop(int reason, uint64_t code, uint64_t arg0, uint64_t arg1, uint64_t site)
{
    stop(reason, code, arg0, arg1, site, NULL);
}

void o2n_gate_stop_what(int reason, uint64_t code, uint64_t arg0, uint64_t site,
                        const char *what)
{
    stop(reason, code, arg0, 0, site, what);
}

void o2n_gate_park(void)
{
    for (;;) {
        svcSleepThread(1000000000000000000LL);
    }
}

void o2n_gate_log_backtrace(int level, uint64_t fp)
{
    for (int depth = 0; depth < 12 && fp && !(fp & 0xF); depth++) {
        if (!o2n_gate_readable(fp, 16)) {
            break;
        }
        const uint64_t *frame = (const uint64_t *)(uintptr_t)fp;
        char where[48];
        o2n_gate_describe(frame[1], where, sizeof(where));
        o2n_log(level, "  #%-2d %s", depth, where);
        if (frame[0] <= fp) {
            break;
        }
        fp = frame[0];
    }
}

/* Stop a game thread that keeps retrying a command the system rejects.
   game_fp is the game's x29 at the SVC. The SVC wrappers are leaf functions,
   so the first backtrace entry is the caller of the wrapper's caller. */
static void retry_check(const O2nIpcCall *c, uint64_t site, uint64_t game_fp)
{
    if (!g_o2n_gate.retry_stop || c->streak < g_o2n_gate.retry_stop) {
        return;
    }
    char where[48];
    o2n_gate_describe(site, where, sizeof(where));
    if (c->req.domain) {
        O2N_ERR("game retried ipc %s.%u cmd %u %u times, failing every time (last 0x%x), "
                "at %s; stopping it",
                c->name, c->req.object_id, c->req.cmd, c->streak, c->result, where);
    } else {
        O2N_ERR("game retried ipc %s cmd %u %u times, failing every time (last 0x%x), at %s; "
                "stopping it",
                c->name, c->req.cmd, c->streak, c->result, where);
    }
    o2n_gate_log_backtrace(O2N_LOG_ERROR, game_fp);
    o2n_gate_stop(O2N_STOP_RETRY, c->result, c->req.cmd, c->handle, site);
    o2n_gate_park();
}

void o2n_gate_on_return(void);
void o2n_gate_on_return(void)
{
    O2N_ERR("game entry returned to the launcher");
    o2n_gate_stop(O2N_STOP_RETURNED, 0, 0, 0, 0);
    o2n_gate_park();
}

static inline uint64_t tls_base(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(v));
    return v;
}

bool o2n_gate_may_svc(void)
{
    return *(const volatile uint16_t *)(uintptr_t)(tls_base() + 0x100) == 0;
}

/* The stub's `blr` returns to its `ldp x29, x30`; the word after it is
 * `b site+4`. */
static uint64_t site_of(const O2nGateFrame *f)
{
    const uint32_t *p = (const uint32_t *)(uintptr_t)f->lr;
    uint32_t b = p[1];
    if ((b & 0xFC000000u) != 0x14000000u) {
        return 0;
    }
    int64_t off = (int64_t)((uint64_t)(b & 0x3FFFFFFu) << 38) >> 36;
    return f->lr + 4 + (uint64_t)off - 4;
}

/* The stub pushed the game's x29/x30 just above the frame. */
static uint64_t caller_of(const O2nGateFrame *f)
{
    return ((const uint64_t *)(const void *)(f + 1))[1];
}

static uint64_t scale_tick(uint64_t t)
{
    /* 19.2 MHz -> 31.25 MHz. Overflows only after ~48 years of uptime. */
    return t / 384 * 625 + (t % 384) * 625 / 384;
}

static bool allowed(uint32_t n)
{
    return n < 0x100 && ((g_o2n_gate.svc_allowed[n / 8] >> (n % 8)) & 1);
}

/* Lazy heap: unmapped chunks of the heap are reported as heap memory, the
   rest of the range as inaccessible, and a free block below it ends where it
   starts. Returns true if addr is in the range. */
static bool fix_meminfo_lazy(MemoryInfo *mi, uint64_t addr)
{
    uint64_t b = g_o2n_gate.lazy_base, end = b + g_o2n_gate.lazy_cap;
    uint64_t lim = b + __atomic_load_n(&g_o2n_commit.limit, __ATOMIC_ACQUIRE);
    if (addr < b || addr >= end) {
        if (addr < b && mi->addr + mi->size > b) {
            mi->size = b - mi->addr;
        }
        return false;
    }
    if (addr < lim) {
        uint64_t lo = mi->addr < b ? b : mi->addr;
        uint64_t hi = mi->addr + mi->size > lim ? lim : mi->addr + mi->size;
        if (mi->type == MemType_Unmapped) {
            mi->type = MemType_Heap;
            mi->perm = Perm_Rw;
            mi->attr = 0;
            mi->ipc_refcount = 0;
            mi->device_refcount = 0;
        } else if (mi->type == MemType_ModuleCodeMutable || mi->type == MemType_ModuleCodeStatic) {
            /* the heap as code-memory aliases (o2n/heapalias.h): heap to the
               game; a chunk being shown (0x08, no access for a moment) reads
               as heap too. A shown one keeps its permission (the game may
               have protected it). */
            if (mi->type == MemType_ModuleCodeStatic && mi->perm == Perm_None) {
                mi->perm = Perm_Rw;
            }
            mi->type = MemType_Heap;
        }
        mi->addr = lo;
        mi->size = hi - lo;
    } else {
        mi->addr = lim;
        mi->size = end - lim;
        mi->type = STATE_INACCESSIBLE;
        mi->perm = 0;
        mi->attr = 0;
        mi->ipc_refcount = 0;
        mi->device_refcount = 0;
    }
    return true;
}

/* [addr, addr + size) overlaps the kernel's heap or alias region where the
   game is told another one: its heap region is the lazy heap range or the
   part after the launcher's reserve (svc_get_info), and with the lazy heap
   its alias region ends early. The game does not know these parts are
   there, and the free parts of them look free to it. */
static bool in_untold_region(uint64_t addr, uint64_t size)
{
    uint64_t end = addr + size;
    uint64_t h = raw_info(4), hs = raw_info(5), a = raw_info(2), as = raw_info(3);
    return (hs && addr < h + hs && h < end) || (as && addr < a + as && a < end);
}

static void fix_meminfo(MemoryInfo *mi, uint64_t addr)
{
    if (g_o2n_gate.lazy && fix_meminfo_lazy(mi, addr)) {
        return;
    }
    for (uint32_t k = 0; k < g_o2n_gate.hidden_count; k++) {
        const O2nGateModule *h = &g_o2n_gate.hidden[k];
        if (addr >= h->start && addr < h->end) {
            mi->addr = h->start;
            mi->size = h->end - h->start;
            mi->type = STATE_INACCESSIBLE;
            mi->attr = 0;
            mi->perm = 0;
            mi->ipc_refcount = 0;
            mi->device_refcount = 0;
            return;
        }
    }
    /* A kernel block may run into a hidden range (heap blocks merge): clip it
       so the game never sees part of one. */
    for (uint32_t k = 0; k < g_o2n_gate.hidden_count; k++) {
        const O2nGateModule *h = &g_o2n_gate.hidden[k];
        uint64_t end = mi->addr + mi->size;
        if (h->end <= addr && mi->addr < h->end) {
            mi->addr = h->end;
            mi->size = end - h->end;
        } else if (h->start > addr && end > h->start) {
            mi->size = h->start - mi->addr;
        }
    }
    if (addr >= g_o2n_gate.modules_start && addr < g_o2n_gate.modules_end) {
        if (mi->type == STATE_ALIAS_CODE) {
            mi->type = STATE_CODE;
        } else if (mi->type == STATE_ALIAS_CODE_DATA) {
            mi->type = STATE_CODE_DATA;
        }
    }
}

/* A Switch 1 application has cores 0-2 (APP_CORES). A Switch 2 game also
   names core 3 and up: those fold onto 0..2 (n % 3), which keeps a per-core
   worker pool spread evenly. A thread of the main thread's priority or
   higher that this would put on the main thread's core goes to the other
   two cores instead, as there it would preempt the main thread or, at the
   same priority, hold the core from it.

   With fourth_core (g_o2n_gate.core3) the game's core 3 is the console's
   core 3, where Horizon runs its system services and which the title's NPDM
   allows. Cores 4 and up still fold. This helps a game with a worker for
   each of its cores 1 to 5: folded onto three cores, the five would share
   cores 1 and 2 while core 3 ran none of the game. */
#define APP_CORES 0x7ULL

static uint64_t own_cores(void)
{
    return g_o2n_gate.core3 ? APP_CORES | 8u : APP_CORES;
}

static uint64_t spare_cores(void)
{
    uint64_t m = APP_CORES & ~(1ULL << g_o2n_gate.main_core);
    return m ? m : APP_CORES;
}

/* prio < 0: not known. */
static bool keep_off_main(int32_t prio)
{
    return prio >= 0 && prio <= g_o2n_gate.main_prio;
}

static uint64_t fold_mask(uint64_t mask, int32_t prio)
{
    uint64_t low = mask & own_cores(), high = 0;
    for (unsigned i = 3; i < 64; i++) {
        if (((mask & ~low) >> i) & 1) {
            high |= 1ULL << (i % 3);
        }
    }
    uint64_t main_bit = 1ULL << g_o2n_gate.main_core;
    if ((high & main_bit) && !(low & main_bit) && keep_off_main(prio)) {
        high = (high & ~main_bit) | spare_cores();
    }
    return low | high;
}

static int32_t fold_core(int32_t core, int32_t prio)
{
    if (core < 3 || (core == 3 && g_o2n_gate.core3)) {
        return core;
    }
    int32_t c = core % 3;
    if (c == g_o2n_gate.main_core && keep_off_main(prio)) {
        uint64_t m = spare_cores();
        uint32_t k = (uint32_t)(core / 3 - 1) % (uint32_t)__builtin_popcountll(m);
        for (int32_t i = 0; i < 3; i++) {
            if (((m >> i) & 1) && k-- == 0) {
                return i;
            }
        }
    }
    return c;
}

/* The game's core numbers. A thread the game pins to one of the Switch 2's
   cores 3 and up runs on a folded core, but GetCurrentProcessorNumber gives
   it the core it asked for: the game keys per-core data (job contexts,
   heaps) by that number, and two threads it keeps on separate cores would
   otherwise share the data without a lock. A one-word cache per thread's
   TLS address saves a GetThreadId per call. ExitThread clears it, as a new
   thread may get the same TLS. */
#define VCORE_MAX 256
static struct {
    uint64_t tid;
    int32_t core;
} g_vcore[VCORE_MAX];
static uint32_t g_vcore_n;
static O2nSpin g_vcore_lock;
static uint64_t g_vcore_tls[64]; /* (tls >> 9) << 32 | tid */

static void vcore_set(uint32_t handle, uint64_t mask)
{
    u64 tid = 0;
    if (R_FAILED(svcGetThreadId(&tid, (Handle)handle))) {
        return;
    }
    int32_t core = mask && !(mask & (mask - 1)) && __builtin_ctzll(mask) >= 3
                       ? __builtin_ctzll(mask)
                       : -1;
    o2n_spin_lock(&g_vcore_lock);
    uint32_t i = 0, n = g_vcore_n;
    for (; i < n && g_vcore[i].tid != tid; i++) {
    }
    if (i < n || (core >= 0 && n < VCORE_MAX)) {
        __atomic_store_n(&g_vcore[i].core, core, __ATOMIC_RELAXED);
        if (i == n) {
            g_vcore[i].tid = tid;
            __atomic_store_n(&g_vcore_n, n + 1, __ATOMIC_RELEASE);
        }
    }
    o2n_spin_unlock(&g_vcore_lock);
}

int32_t o2n_gate_vcore_of(uint64_t tid)
{
    uint32_t n = __atomic_load_n(&g_vcore_n, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; i++) {
        if (g_vcore[i].tid == tid) {
            return __atomic_load_n(&g_vcore[i].core, __ATOMIC_RELAXED);
        }
    }
    return -1;
}

static const char *g_own_names[O2N_GATE_OWN_MAX];
static uint32_t g_own_handles[O2N_GATE_OWN_MAX];
static uint32_t g_own_n;

void o2n_gate_note_own_thread(const char *name, uint32_t handle)
{
    uint32_t i = __atomic_fetch_add(&g_own_n, 1, __ATOMIC_ACQ_REL);
    if (i >= O2N_GATE_OWN_MAX || !handle) {
        return;
    }
    g_own_names[i] = name;
    __atomic_store_n(&g_own_handles[i], handle, __ATOMIC_RELEASE);
}

uint32_t o2n_gate_own_threads(const char **names, uint32_t *handles, uint32_t max)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < O2N_GATE_OWN_MAX && n < max; i++) {
        uint32_t h = __atomic_load_n(&g_own_handles[i], __ATOMIC_ACQUIRE);
        if (h) {
            names[n] = g_own_names[i];
            handles[n++] = h;
        }
    }
    return n;
}

static int32_t vcore_get(void)
{
    uint32_t n = __atomic_load_n(&g_vcore_n, __ATOMIC_ACQUIRE);
    if (!n) {
        return -1;
    }
    uint64_t key = tls_base() >> 9, *slot = &g_vcore_tls[key & 63];
    uint64_t e = __atomic_load_n(slot, __ATOMIC_RELAXED), tid = (uint32_t)e;
    if (e >> 32 != key) {
        if (R_FAILED(svcGetThreadId(&tid, CUR_THREAD_HANDLE))) {
            return -1;
        }
        if (key >> 32 == 0 && tid >> 32 == 0) {
            __atomic_store_n(slot, key << 32 | tid, __ATOMIC_RELAXED);
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        if (g_vcore[i].tid == tid) {
            return __atomic_load_n(&g_vcore[i].core, __ATOMIC_RELAXED);
        }
    }
    return -1;
}

static void vcore_forget(void)
{
    uint64_t key = tls_base() >> 9;
    uint64_t *slot = &g_vcore_tls[key & 63], e = __atomic_load_n(slot, __ATOMIC_RELAXED);
    if (e >> 32 == key) {
        __atomic_compare_exchange_n(slot, &e, 0, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
}

static void copy_name(char *dst, size_t dstsz, uint64_t src, size_t max)
{
    dst[0] = 0;
    o2n_gate_commit(src, max); /* in the lazy heap: brought in first */
    if (!o2n_gate_readable(src, 1)) {
        return;
    }
    size_t k = 0;
    const char *s = (const char *)(uintptr_t)src;
    while (k + 1 < dstsz && k < max && o2n_gate_readable(src + k, 1) && s[k]) {
        char c = s[k];
        dst[k++] = (c >= 0x20 && c < 0x7F) ? c : '?';
    }
    dst[k] = 0;
}

static void trace(uint32_t n, const uint64_t *in, const uint64_t *out, uint64_t site,
                  const char *note)
{
    int mode = g_o2n_gate.svc_trace;
    if (mode == O2N_TRACE_OFF) {
        return;
    }
    uint32_t seen = __atomic_fetch_add(&g_svc_logged[n & 0xFF], 1, __ATOMIC_RELAXED);
    if (mode == O2N_TRACE_FIRST && seen >= 4) {
        return;
    }
    char where[48];
    o2n_gate_describe(site, where, sizeof(where));
    o2n_log(O2N_LOG_INFO, "svc %02x %s @%s (%lx %lx %lx %lx) -> %x %lx%s%s", n, svc_name(n), where,
            (unsigned long)in[0], (unsigned long)in[1], (unsigned long)in[2],
            (unsigned long)in[3], (uint32_t)out[0], (unsigned long)out[1], note[0] ? " " : "",
            note);
}

/* Lazy heap: the alias region ends where the heap range starts (or the
   runtime's side range or RAM compression's store below it), the heap
   region is the range, and the memory totals let the game size a lazy_heap
   heap (used memory counts the heap as the game sized it, not what is
   mapped). Returns false for other IDs. */
static bool lazy_info(uint32_t id, uint64_t *r, const char **note)
{
    const O2nGateConfig *g = &g_o2n_gate;
    uint64_t v;
    switch (id) {
    case 3: /* AliasRegionSize */
        v = (g->lazy_store ? g->lazy_store : g->lazy_side ? g->lazy_side : g->lazy_b) -
            g->lazy_alias;
        break;
    case 4: /* HeapRegionAddress */
        v = g->lazy_base;
        break;
    case 5: /* HeapRegionSize */
        v = g->lazy_cap;
        break;
    case 6: /* TotalMemorySize */
        v = g->lazy_used7 + g->lazy_heap;
        break;
    case 21: /* TotalNonSystemMemorySize */
        v = g->lazy_used22 + g->lazy_heap;
        break;
    case 7:    /* UsedMemorySize */
    case 22: { /* UsedNonSystemMemorySize */
        uint64_t raw = raw_info(id), mapped = o2n_commit_bytes(&g_o2n_commit);
        v = (raw > mapped ? raw - mapped : 0) + HEAP_HEADROOM +
            __atomic_load_n(&g_o2n_commit.limit, __ATOMIC_ACQUIRE);
        break;
    }
    default:
        return false;
    }
    r[0] = 0;
    r[1] = v;
    *note = "(lazy heap)";
    return true;
}

static void svc_get_info(uint64_t *r, const char **note)
{
    uint32_t id0 = (uint32_t)r[1];
    if (g_o2n_gate.lazy && r[2] == CUR_PROCESS_HANDLE && r[3] == 0 &&
        lazy_info(id0, r, note)) {
        return;
    }
    switch (id0) {
    case 0: /* CoreMask */
        /* The title's NPDM may also allow the console's core 3
           (fourth_core). The game is still told a Switch 1 application's
           cores: only the threads it pins to its core 3 go there. */
        if (r[2] == CUR_PROCESS_HANDLE) {
            o2n_svc_invoke(r, 0x29);
            if ((uint32_t)r[0] == 0) {
                r[1] &= APP_CORES;
            }
            return;
        }
        break;
    case 29:
    case 30: {
        /* Switch 2 kernel only. Answered as an empty region right after the
         * alias region, as emulators answer it. */
        uint64_t a[8], s[8];
        o2n_memset(a, 0, sizeof(a));
        o2n_memset(s, 0, sizeof(s));
        a[1] = 2; /* AliasRegionAddress */
        a[2] = r[2];
        s[1] = 3; /* AliasRegionSize */
        s[2] = r[2];
        o2n_svc_invoke(a, 0x29);
        o2n_svc_invoke(s, 0x29);
        r[0] = (uint32_t)a[0] ? a[0] : s[0];
        r[1] = id0 == 29 ? a[1] + s[1] : 0;
        *note = "(gate answer, unverified)";
        return;
    }
    case 31:
    case 32:
        r[0] = 0;
        r[1] = 0;
        *note = "(gate answer, unverified)";
        return;
    case 33:
        r[0] = 0;
        r[1] = 0x1000;
        *note = "(gate answer, unverified)";
        return;
    case 4: /* HeapRegionAddress */
    case 5: /* HeapRegionSize */
        if (r[2] == CUR_PROCESS_HANDLE) {
            /* The game's heap region starts after the launcher's reserve. */
            uint64_t a[8], s[8];
            o2n_memset(a, 0, sizeof(a));
            o2n_memset(s, 0, sizeof(s));
            a[1] = 4;
            a[2] = r[2];
            s[1] = 5;
            s[2] = r[2];
            o2n_svc_invoke(a, 0x29);
            o2n_svc_invoke(s, 0x29);
            r[0] = (uint32_t)a[0] ? a[0] : s[0];
            uint64_t gstart = game_heap_start(), kend = a[1] + s[1];
            r[1] = id0 == 4 ? gstart : (kend > gstart ? kend - gstart : 0);
            *note = "(virtualized)";
            return;
        }
        break;
    case 7: /* UsedMemorySize */
        if (r[2] == CUR_PROCESS_HANDLE) {
            o2n_svc_invoke(r, 0x29);
            if ((uint32_t)r[0] == 0) {
                r[1] = (r[1] > g_o2n_gate.own_bytes ? r[1] - g_o2n_gate.own_bytes : 0) +
                       HEAP_HEADROOM;
                *note = "(+8 MiB launcher headroom)";
            }
            return;
        }
        break;
    case 22: /* UsedNonSystemMemorySize */
        if (r[2] == CUR_PROCESS_HANDLE) {
            o2n_svc_invoke(r, 0x29);
            if ((uint32_t)r[0] == 0) {
                r[1] = r[1] > g_o2n_gate.own_bytes ? r[1] - g_o2n_gate.own_bytes : 0;
            }
            return;
        }
        break;
    default:
        break;
    }
    o2n_svc_invoke(r, 0x29);
    if ((uint32_t)r[0] == 0 && g_o2n_gate.scale_ticks && (id0 == 10 || id0 == 25)) {
        r[1] = scale_tick(r[1]);
        *note = "(ticks scaled)";
    }
}

/* --- lazy heap: memory the kernel is handed must be mapped first ----------
   The kernel answers unmapped memory in an SVC argument with an error, not a
   fault, so these ranges are mapped before the call. Rows: register with the
   address, register with the size (-1: fixed), the fixed size or the size
   register's unit, and 1 where the kernel refuses memory a device maps
   (kept GPU blocks go first, kept_ahead). */
typedef struct {
    uint8_t svc;
    int8_t addr;
    int8_t size;
    uint16_t unit;
    uint8_t attr;
} LazyArg;

static const LazyArg k_lazy_args[] = {
    {0x02, 0, 1, 1, 1},      /* SetMemoryPermission(addr, size, perm) */
    {0x03, 0, 1, 1, 1},      /* SetMemoryAttribute(addr, size, mask, attr) */
    {0x04, 1, 2, 1, 1},      /* MapMemory(dst, src, size): the source */
    {0x06, 0, -1, 0x28, 0},  /* QueryMemory(info out, -, addr) */
    {0x15, 1, 2, 1, 1},      /* CreateTransferMemory(-, addr, size, perm) */
    {0x18, 1, 2, 4, 0},      /* WaitSynchronization(-, handles, count, timeout) */
    {0x1A, 1, -1, 4, 0},     /* ArbitrateLock(owner, addr, tag) */
    {0x1B, 0, -1, 4, 0},     /* ArbitrateUnlock(addr) */
    {0x1C, 0, -1, 4, 0},     /* WaitProcessWideKeyAtomic(addr, key, tag, timeout) */
    {0x1C, 1, -1, 4, 0},
    {0x1D, 0, -1, 4, 0},     /* SignalProcessWideKey(key, count) */
    {0x2B, 0, 1, 1, 0},      /* FlushDataCache(addr, size) */
    {0x33, 0, -1, 0x320, 0}, /* GetThreadContext3(out, thread) */
    {0x34, 0, -1, 4, 0},     /* WaitForAddress(addr, type, value, timeout) */
    {0x35, 0, -1, 4, 0},     /* SignalToAddress(addr, type, value, count) */
    {0x43, 1, 2, 4, 0},      /* ReplyAndReceive(-, handles, count, target, timeout) */
    {0x44, 1, 2, 1, 1},      /* ReplyAndReceiveWithUserBuffer(-, buf, size, handles, count, ...) */
    {0x44, 3, 4, 4, 0},
    {0x4B, 1, 2, 1, 1},      /* CreateCodeMemory(-, addr, size) */
    {0x5D, 1, 2, 1, 0},      /* Flush/Store/InvalidateProcessDataCache(process, addr, size) */
    {0x5E, 1, 2, 1, 0},
    {0x5F, 1, 2, 1, 0},
    {0x65, 1, 2, 8, 0},      /* GetProcessList(-, ids, max) */
    {0x66, 1, 2, 8, 0},      /* GetThreadList(-, ids, max, debug) */
};

static uint32_t g_lazy_fail_logged, g_lazy_missed_logged[0x80];

/* Memory a GPU-only pool gave back (o2n/giveback.h) in an SVC argument or
   an IPC buffer: mapped again first, as lazy memory is, since the kernel
   answers unmapped memory there with an error, not a fault. Raw SVCs and
   atomics only. Returns the last map's result. */
static const O2nGbOps k_gate_gb_ops = {o2n_commit_svc_unmap, o2n_commit_svc_map,
                                       o2n_safe_all_zero};
static uint32_t g_gb_fail_logged;

static uint32_t gb_ahead(uint64_t addr, uint64_t size, uint32_t svc)
{
    if (!size || !__atomic_load_n(&g_o2n_gb.bits, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    uint32_t rc = o2n_gb_back(&g_o2n_gb, addr, size, &k_gate_gb_ops);
    O2nOomWaits w = {0};
    while (o2n_commit_rc_waits(rc) && o2n_commit_oom_more(&g_o2n_commit, &w)) {
        rc = o2n_gb_back(&g_o2n_gb, addr, size, &k_gate_gb_ops);
    }
    if (rc && __atomic_fetch_add(&g_gb_fail_logged, 1, __ATOMIC_RELAXED) == 0) {
        O2N_ERR("game memory: mapping what a GPU-only pool gave back in [0x%lx, +0x%lx) before "
                "svc 0x%x failed: 0x%x",
                (unsigned long)addr, (unsigned long)size, svc, rc);
    }
    return rc;
}

/* Before the game unmaps [addr, +size) itself: the given-back chunks it
   covers in part are mapped again (o2n_gb_back_edges), with gb_ahead's
   waits. A failure leaves them given back, as before. */
static void gb_edges(uint64_t addr, uint64_t size)
{
    if (!size || !__atomic_load_n(&g_o2n_gb.bits, __ATOMIC_ACQUIRE)) {
        return;
    }
    uint32_t rc = o2n_gb_back_edges(&g_o2n_gb, addr, size, &k_gate_gb_ops);
    O2nOomWaits w = {0};
    while (o2n_commit_rc_waits(rc) && o2n_commit_oom_more(&g_o2n_commit, &w)) {
        rc = o2n_gb_back_edges(&g_o2n_gb, addr, size, &k_gate_gb_ops);
    }
    if (rc && __atomic_fetch_add(&g_gb_fail_logged, 1, __ATOMIC_RELAXED) == 0) {
        O2N_ERR("game memory: mapping the given-back chunks at the ends of [0x%lx, +0x%lx) "
                "before UnmapPhysicalMemory failed: 0x%x",
                (unsigned long)addr, (unsigned long)size, rc);
    }
}

static void lazy_map(uint64_t addr, uint64_t size, uint32_t svc)
{
    (void)gb_ahead(addr, size, svc);
    uint64_t chunk = 0;
    uint32_t rc = o2n_commit_try_range(&g_o2n_commit, addr, size, &chunk);
    /* Out of memory: ask the supervisor for a reclaim pass and try again, as
       the exception entry does (o2n/commit.h). This thread holds its
       in-flight slot, so the pass leaves its arguments alone. */
    O2nOomWaits w = {0};
    while (o2n_commit_rc_waits(rc) && o2n_commit_oom_more(&g_o2n_commit, &w)) {
        rc = o2n_commit_try_range(&g_o2n_commit, addr, size, &chunk);
    }
    if (rc) {
        o2n_commit_note_fail(&g_o2n_commit, chunk, rc);
    }
    if (rc && __atomic_fetch_add(&g_lazy_fail_logged, 1, __ATOMIC_RELAXED) == 0) {
        O2N_ERR("lazy memory: mapping [0x%lx, +0x%lx) before svc 0x%x failed: 0x%x, %lu MiB "
                "mapped",
                (unsigned long)addr, (unsigned long)size, svc, rc,
                (unsigned long)(o2n_commit_bytes(&g_o2n_commit) >> 20));
    }
}

/* gpu_block_reuse (o2n/blockkeep.h): a GPU block kept over memory the
   kernel is handed in an IPC buffer or a memory SVC goes first (the kernel
   refuses memory a device maps there). Runs on the service thread, with the
   NVN calls' timeout (nvn_priv.h NVN_RPC_MS): a timeout marks presenting
   stuck, and the service thread may be busy for seconds (a GPU map that
   waits for memory). */
#define KEPT_DROP_MS 20000u

static void kept_ahead(uint64_t addr, uint64_t size)
{
    if (o2n_bk_pub_overlap(&g_o2n_bk_pub, addr, size)) {
        uint64_t r[2] = {addr, size};
        (void)o2n_gfx_run(o2n_nvn_kept_drop, r, KEPT_DROP_MS);
    }
}

static void lazy_args(uint32_t n, const uint64_t *r)
{
    for (size_t k = 0; k < O2N_ARRAY_SIZE(k_lazy_args); k++) {
        const LazyArg *a = &k_lazy_args[k];
        if (a->svc != n) {
            continue;
        }
        uint64_t size = a->size >= 0 ? r[a->size] * a->unit : a->unit;
        if (a->attr) {
            kept_ahead(r[a->addr], size);
        }
        lazy_map(r[a->addr], size, n);
    }
}

typedef struct {
    uint32_t svc;
} LazyIpc;

/* A service may keep using memory a request only points at, such as audio
   samples named by address in a small buffer (audout's AppendAudioOutBuffer):
   every heap address in the words of the message or of a buffer of up to
   0x100 bytes leaves out the 256 KiB from its page on. */
#define INFLIGHT_POINTER_SPAN 0x40000u
#define INFLIGHT_SCAN_MAX 0x100u

/* True if v lies in the game's own memory while reclaims give it back
   (own-memory reclaims, o2n/giveback.h own). */
static bool own_inside(uint64_t v)
{
    return __atomic_load_n(&g_o2n_gb.own, __ATOMIC_ACQUIRE) &&
           v - g_o2n_gb.base < g_o2n_gb.size;
}

/* With own-memory reclaims: what reclaims gave back from the 256 KiB at each address
   of the game's own memory in the words of [addr, addr + size) (a small
   buffer or the message) is mapped again first, as the reclaim leaves those
   spans alone while the request is in flight. */
static void own_pointers(uint64_t addr, uint64_t size, uint32_t svc)
{
    if (!__atomic_load_n(&g_o2n_gb.own, __ATOMIC_ACQUIRE) || !size ||
        size > INFLIGHT_SCAN_MAX || (addr & 7) || !o2n_gate_readable(addr, size)) {
        return;
    }
    for (uint64_t p = addr; p + 8 <= addr + size; p += 8) {
        uint64_t v = o2n_rd64((const void *)(uintptr_t)p);
        if (own_inside(v)) {
            (void)gb_ahead(v & ~0xFFFull, INFLIGHT_POINTER_SPAN, svc);
        }
    }
}

static void lazy_ipc_range(void *ctx, uint64_t addr, uint64_t size)
{
    kept_ahead(addr, size);
    lazy_map(addr, size, ((LazyIpc *)ctx)->svc);
    own_pointers(addr, size, ((LazyIpc *)ctx)->svc);
}

/* A request's message when it is a user buffer. */
static void lazy_msg(uint32_t svc, const void *msg, size_t cap)
{
    kept_ahead((uint64_t)(uintptr_t)msg, cap);
    lazy_map((uint64_t)(uintptr_t)msg, cap, svc);
}

/* The buffers an IPC request names (X, A, B, W, C), and the message itself
   when it is a user buffer. */
static void lazy_ipc(uint32_t svc, const void *msg, size_t cap, bool user_buffer)
{
    LazyIpc ctx = {svc};
    if (user_buffer) {
        lazy_msg(svc, msg, cap);
    }
    o2n_ipc_buffers(msg, cap, lazy_ipc_range, &ctx);
    own_pointers((uint64_t)(uintptr_t)msg, cap < INFLIGHT_SCAN_MAX ? cap : INFLIGHT_SCAN_MAX,
                 svc);
}

/* --- SVCs in flight, for memory reclaims ----------------------------------
   Each game thread's SVC while the thread is in the gate: its number and
   arguments. A reclaim pass (src/runtime/reclaim.c) pauses the game's
   threads and leaves out the memory these name: what the kernel may still
   read or write for a thread blocked in an SVC (IPC buffers, the mutex word
   of a condition variable wait), and what the gate mapped for an SVC the
   thread has not entered yet. */
#define INFLIGHT_MSG 0x100u

typedef struct {
    uint64_t owner; /* the thread's TLS address; 0: free */
    uint32_t ready; /* svc, r and msg are written */
    uint32_t svc;
    uint64_t r[8];
    /* SendSyncRequest: the message as the game sent it. A request the runtime
       answers itself may send its own requests from the same TLS meanwhile
       (a RomFS file opened at its first read, then read into the game's
       buffer), and the TLS then no longer names the game's buffers. */
    uint8_t msg[INFLIGHT_MSG];
} Inflight;

static Inflight g_inflight[O2N_GATE_MAX_THREADS];
static uint32_t g_inflight_unknown; /* threads in the gate without a slot */
static uint32_t g_inflight_why;     /* O2N_GATE_REFUSED_*: the last false return */

static Inflight *inflight_claim(uint32_t n, const uint64_t *r)
{
    uint64_t tls = (uint64_t)(uintptr_t)armGetTls();
    uint32_t start = (uint32_t)(tls >> 9) % O2N_GATE_MAX_THREADS;
    for (uint32_t k = 0; k < O2N_GATE_MAX_THREADS; k++) {
        Inflight *e = &g_inflight[(start + k) % O2N_GATE_MAX_THREADS];
        uint64_t zero = 0;
        if (__atomic_load_n(&e->owner, __ATOMIC_RELAXED) == 0 &&
            __atomic_compare_exchange_n(&e->owner, &zero, tls, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            e->svc = n;
            o2n_memcpy(e->r, r, sizeof(e->r));
            if (n == 0x21) {
                o2n_memcpy(e->msg, (const void *)(uintptr_t)tls, sizeof(e->msg));
            }
            __atomic_store_n(&e->ready, 1, __ATOMIC_RELEASE);
            return e;
        }
    }
    __atomic_fetch_add(&g_inflight_unknown, 1, __ATOMIC_ACQ_REL);
    return NULL;
}

static void inflight_release(Inflight *e)
{
    if (!e) {
        __atomic_fetch_sub(&g_inflight_unknown, 1, __ATOMIC_ACQ_REL);
        return;
    }
    __atomic_store_n(&e->ready, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&e->owner, 0, __ATOMIC_RELEASE);
}

typedef struct {
    O2nGateRangeFn fn;
    void *ctx;
    bool ok;
} InflightWalk;

/* Who the walk is reporting (o2n_gate_inflight_namer). */
static O2nGateNamer g_namer;

static void inflight_pointers(InflightWalk *w, uint64_t addr, uint64_t size)
{
    if (!size || size > INFLIGHT_SCAN_MAX || (addr & 7) || !o2n_gate_readable(addr, size)) {
        return;
    }
    for (uint64_t p = addr; p + 8 <= addr + size; p += 8) {
        uint64_t v = o2n_rd64((const void *)(uintptr_t)p);
        if (o2n_commit_inside(&g_o2n_commit, v) || own_inside(v)) {
            g_namer.kind = O2N_GATE_NAMED_PTR;
            w->fn(w->ctx, v & ~0xFFFull, INFLIGHT_POINTER_SPAN);
        }
    }
}

static void inflight_buffer(void *ctx, uint64_t addr, uint64_t size)
{
    InflightWalk *w = ctx;
    g_namer.kind = O2N_GATE_NAMED_BUF;
    w->fn(w->ctx, addr, size);
    inflight_pointers(w, addr, size);
}

void o2n_gate_inflight_namer(O2nGateNamer *out)
{
    *out = g_namer;
}

void o2n_gate_inflight_slots(uint32_t *taken, uint32_t *without)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < O2N_GATE_MAX_THREADS; i++) {
        n += __atomic_load_n(&g_inflight[i].owner, __ATOMIC_RELAXED) != 0;
    }
    *taken = n;
    *without = __atomic_load_n(&g_inflight_unknown, __ATOMIC_RELAXED);
}

/* The buffers of an IPC message and the pointers in it; false if it cannot
   be read (a user buffer the kernel holds during the request). */
static bool inflight_ipc(InflightWalk *w, uint64_t msg, uint64_t cap)
{
    if (!cap || cap > 0x10000 || !o2n_gate_readable(msg, cap)) {
        return false;
    }
    if (o2n_ipc_buffers((const void *)(uintptr_t)msg, (size_t)cap, inflight_buffer, w) < 0) {
        return false;
    }
    inflight_pointers(w, msg, cap < INFLIGHT_SCAN_MAX ? cap : INFLIGHT_SCAN_MAX);
    return true;
}

/* Memory a runtime thread is about to hand to the kernel (ldr:ro's image and
   bss): kept from reclaims like an SVC's arguments. */
static struct {
    uint64_t addr, size;
} g_held[2];

void o2n_gate_hold(uint64_t a, uint64_t a_size, uint64_t b, uint64_t b_size)
{
    __atomic_store_n(&g_held[0].size, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_held[1].size, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_held[0].addr, a, __ATOMIC_RELAXED);
    __atomic_store_n(&g_held[1].addr, b, __ATOMIC_RELAXED);
    __atomic_store_n(&g_held[0].size, a_size, __ATOMIC_RELEASE);
    __atomic_store_n(&g_held[1].size, b_size, __ATOMIC_RELEASE);
}

uint32_t o2n_gate_commit(uint64_t addr, uint64_t size)
{
    uint32_t grc = gb_ahead(addr, size, 0);
    if (grc) {
        return grc;
    }
    if (!g_o2n_gate.lazy || !size) {
        return 0;
    }
    uint64_t chunk = 0;
    uint32_t rc = o2n_commit_try_range(&g_o2n_commit, addr, size, &chunk);
    O2nOomWaits w = {0};
    while (o2n_commit_rc_waits(rc) && o2n_commit_oom_more(&g_o2n_commit, &w)) {
        rc = o2n_commit_try_range(&g_o2n_commit, addr, size, &chunk);
    }
    if (rc) {
        o2n_commit_note_fail(&g_o2n_commit, chunk, rc);
    }
    return rc;
}

uint32_t o2n_gate_inflight_why(void)
{
    return __atomic_load_n(&g_inflight_why, __ATOMIC_ACQUIRE);
}

bool o2n_gate_inflight(O2nGateRangeFn fn, void *ctx)
{
    uint32_t why = 0;
    if (__atomic_load_n(&g_inflight_unknown, __ATOMIC_ACQUIRE)) {
        why |= O2N_GATE_REFUSED_NO_SLOT;
    }
    if (__atomic_load_n(&g_threads_full, __ATOMIC_ACQUIRE)) {
        why |= O2N_GATE_REFUSED_THREADS;
    }
    if (why) {
        __atomic_store_n(&g_inflight_why, why, __ATOMIC_RELEASE);
        return false;
    }
    g_namer = (O2nGateNamer){0, O2N_GATE_NAMED_HOLD, 0};
    for (uint32_t k = 0; k < 2; k++) {
        uint64_t size = __atomic_load_n(&g_held[k].size, __ATOMIC_ACQUIRE);
        if (size) {
            fn(ctx, __atomic_load_n(&g_held[k].addr, __ATOMIC_RELAXED), size);
        }
    }
    InflightWalk w = {fn, ctx, true};
    for (uint32_t i = 0; i < O2N_GATE_MAX_THREADS; i++) {
        const Inflight *e = &g_inflight[i];
        uint64_t owner = __atomic_load_n(&e->owner, __ATOMIC_ACQUIRE);
        if (!owner || !__atomic_load_n(&e->ready, __ATOMIC_ACQUIRE)) {
            continue; /* paused before its arguments were written: nothing mapped yet */
        }
        uint32_t n = e->svc;
        const uint64_t *r = e->r;
        g_namer = (O2nGateNamer){n, O2N_GATE_NAMED_ARG, owner};
        for (size_t k = 0; k < O2N_ARRAY_SIZE(k_lazy_args); k++) {
            const LazyArg *a = &k_lazy_args[k];
            if (a->svc == n) {
                g_namer.kind = O2N_GATE_NAMED_ARG;
                fn(ctx, r[a->addr], a->size >= 0 ? r[a->size] * a->unit : a->unit);
            }
        }
        switch (n) {
        case 0x21: /* SendSyncRequest: the message is in the thread's TLS */
            w.ok &= inflight_ipc(&w, owner, INFLIGHT_MSG);
            w.ok &= inflight_ipc(&w, (uint64_t)(uintptr_t)e->msg, sizeof(e->msg));
            break;
        case 0x43: /* ReplyAndReceive */
            w.ok &= inflight_ipc(&w, owner, INFLIGHT_MSG);
            break;
        case 0x22: /* SendSyncRequestWithUserBuffer(buf, size, handle) */
            g_namer.kind = O2N_GATE_NAMED_MSG;
            fn(ctx, r[0], r[1]);
            w.ok &= inflight_ipc(&w, r[0], r[1]);
            break;
        case 0x23: /* SendAsyncRequestWithUserBuffer(-, buf, size, handle) */
        case 0x44: /* ReplyAndReceiveWithUserBuffer(-, buf, size, ...) */
            g_namer.kind = O2N_GATE_NAMED_MSG;
            fn(ctx, r[1], r[2]);
            w.ok &= inflight_ipc(&w, r[1], r[2]);
            break;
        case 0x2C: /* MapPhysicalMemory(addr, size) */
        case 0x2D: /* UnmapPhysicalMemory(addr, size) */
            /* Until phys_call has forgotten the range's given-back marks. A
               pass between the kernel's map and that forget could give back
               chunks the map had just made (they read zero); the forget then
               cleared their marks, and the game's first write there faulted
               with nothing to map it again. Not in k_lazy_args: the gate
               must not map this range ahead. */
            g_namer.kind = O2N_GATE_NAMED_ARG;
            fn(ctx, r[0], r[1]);
            break;
        default:
            break;
        }
    }
    if (!w.ok) {
        __atomic_store_n(&g_inflight_why, O2N_GATE_REFUSED_IPC, __ATOMIC_RELEASE);
    }
    return w.ok;
}

static uint64_t gate_tick(void)
{
    return armGetSystemTick();
}

/* game.ini lock_spin: svcArbitrateLock(owner, addr, tag) in r. True when the
   lock word stopped reading owner | wait bit within O2N_LOCK_SPIN_NS; then
   the call is answered with success, as the kernel answers it when it finds
   the word changed, and the SDK's lock loop tries again (o2n/lockspin.h).
   The game's SDK has just written the word, so it is mapped and readable. */
static bool lock_spin(uint64_t *r)
{
    uint64_t addr = r[1];
    if (addr & 3) {
        return false; /* the kernel answers a word that is not aligned */
    }
    static uint64_t limit;
    if (!limit) {
        limit = armNsToTicks(O2N_LOCK_SPIN_NS);
    }
    uint64_t spent = 0;
    uint32_t seen = 0;
    bool changed = o2n_lock_spin((const volatile uint32_t *)(uintptr_t)addr,
                                 (uint32_t)r[0] | O2N_LOCK_WAIT_BIT, limit, gate_tick, &spent,
                                 &seen);
    __atomic_fetch_add(&g_o2n_gate_stats.lock_spins, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_o2n_gate_stats.lock_spin_ticks, spent, __ATOMIC_RELAXED);
    if (changed) {
        /* Freed (0), or another owner: the kernel handed the lock to a
           thread that waits there, or a thread took it in between. */
        __atomic_fetch_add(seen ? &g_o2n_gate_stats.lock_spin_moved
                                : &g_o2n_gate_stats.lock_spin_freed,
                           1, __ATOMIC_RELAXED);
        r[0] = 0;
    }
    return changed;
}

/* An SVC failed with a memory result while an argument points at an unmapped
   heap chunk: a row is missing above. Logged once per SVC. */
static void lazy_check(uint32_t n, const uint64_t *in, const uint64_t *out)
{
    uint32_t rc = (uint32_t)out[0];
    if (rc != 0xD401 && rc != 0xCC01 && rc != 0xE601 && rc != 0xDC01 && rc != 0x20401) {
        return; /* InvalidCurrentMemory, InvalidAddress, InvalidPointer,
                   InvalidMemoryRegion, ReceiveListBroken */
    }
    for (int k = 0; k < 6; k++) {
        if (own_inside(in[k]) && o2n_gb_is_out(&g_o2n_gb, in[k])) {
            if (n < 0x80 && __atomic_fetch_add(&g_lazy_missed_logged[n], 1, __ATOMIC_RELAXED) == 0) {
                O2N_ERR("game memory: svc 0x%x (%s) failed with 0x%x and x%d = 0x%lx is in a chunk "
                        "own-memory reclaims gave back; nothing mapped it before the call",
                        n, svc_name(n), rc, k, (unsigned long)in[k]);
            }
            return;
        }
        if (o2n_commit_inside(&g_o2n_commit, in[k]) && !o2n_commit_mapped(&g_o2n_commit, in[k])) {
            if (n < 0x80 && __atomic_fetch_add(&g_lazy_missed_logged[n], 1, __ATOMIC_RELAXED) == 0) {
                O2N_ERR("lazy memory: svc 0x%x (%s) failed with 0x%x and x%d = 0x%lx is an "
                        "unmapped heap chunk; nothing mapped it before the call",
                        n, svc_name(n), rc, k, (unsigned long)in[k]);
            }
            return;
        }
    }
}

/* --- the game's own physical memory (o2n/gate.h O2nGatePhys) ------------ */

O2nGatePhys g_o2n_gate_phys;
static uint32_t g_phys_fail_logged, g_phys_big_logged, g_phys_oom_logged;
#define PHYS_BIG_MAP (32ull << 20) /* maps this large are logged, the first ones */
#define PHYS_BIG_LOGGED 24u
#define PHYS_FAIL_LOGGED 8u /* then every 64th failure */
#define PHYS_QUERY_MAX 256u

/* Bytes of [addr, addr + size) the kernel has mapped (any state but free);
   UINT64_MAX if QueryMemory failed or the range has too many blocks. */
static uint64_t mapped_in(uint64_t addr, uint64_t size)
{
    uint64_t total = 0, end = addr + size, at = addr;
    for (uint32_t k = 0; at < end && k < PHYS_QUERY_MAX; k++) {
        MemoryInfo mi;
        uint64_t q[8];
        o2n_memset(q, 0, sizeof(q));
        q[0] = (uint64_t)(uintptr_t)&mi;
        q[2] = at;
        o2n_svc_invoke(q, 0x06);
        uint64_t bend = mi.addr + mi.size;
        if ((uint32_t)q[0] != 0 || bend <= at) {
            return UINT64_MAX;
        }
        if ((mi.type & 0xff) != 0) { /* not MemType_Unmapped */
            total += (bend < end ? bend : end) - at;
        }
        at = bend;
    }
    return at >= end ? total : UINT64_MAX;
}

static void phys_free_mib(uint64_t *free_mib)
{
    uint64_t total = raw_info(6), used = raw_info(7);
    *free_mib = (total > used ? total - used : 0) >> 20;
}

/* CreateThread (0x08) or CreateTransferMemory (0x15) with arguments args (r
   holds a copy). Both count against limits of the whole process, which boot
   raises (O2N_GATE_THREAD_LIMIT). The SDK takes the kernel's LimitReached for
   a program error and stops the game at once (its result 0x1a03); after an
   OutOfResource it tries a thread again and then tells its caller. So a call
   that meets the limit waits up to LIMIT_WAIT_NS for another thread or
   transfer memory to go, and is then answered OutOfResource. After a wait in
   vain the next calls of that kind get the answer at once for LIMIT_VAIN_NS. */
#define LIMIT_WAIT_NS 3000000000ull
#define LIMIT_VAIN_NS 10000000000ull
#define LIMIT_STEP_NS 10000000ull
#define LIMIT_LOGGED 16u
O2nGateLimits g_o2n_gate_limits;
static uint64_t g_limit_vain_at[2]; /* by kind: tick of the last wait in vain, 0: none */
static uint32_t g_limit_logged;

static void limited_call(uint32_t n, const uint64_t *args, uint64_t *r)
{
    o2n_svc_invoke(r, n);
    if ((uint32_t)r[0] != O2N_COMMIT_RC_LIMIT) {
        return;
    }
    const uint64_t t0 = armGetSystemTick();
    uint64_t *const vain_at = &g_limit_vain_at[n == 0x15];
    const uint64_t vain = __atomic_load_n(vain_at, __ATOMIC_RELAXED);
    const bool wait = !vain || armTicksToNs(t0 - vain) >= LIMIT_VAIN_NS;
    uint64_t ns = 0;
    while (wait && ns < LIMIT_WAIT_NS && (uint32_t)r[0] == O2N_COMMIT_RC_LIMIT) {
        svcSleepThread((s64)LIMIT_STEP_NS);
        for (int i = 0; i < 8; i++) {
            r[i] = args[i];
        }
        o2n_svc_invoke(r, n);
        ns = armTicksToNs(armGetSystemTick() - t0);
    }
    const bool refused = (uint32_t)r[0] == O2N_COMMIT_RC_LIMIT;
    __atomic_add_fetch(refused ? &g_o2n_gate_limits.refused : &g_o2n_gate_limits.waited, 1,
                       __ATOMIC_RELAXED);
    if (refused) {
        if (wait) {
            __atomic_store_n(vain_at, armGetSystemTick(), __ATOMIC_RELAXED);
        }
        r[0] = RC_OUT_OF_RESOURCE;
    }
    if (__atomic_fetch_add(&g_limit_logged, 1, __ATOMIC_RELAXED) < LIMIT_LOGGED) {
        O2N_ERR("limits: the process has as many %s as the kernel allows it; %s after %lu ms",
                n == 0x08 ? "threads" : "transfer memories",
                refused ? "the game is told so" : "one went and the game got its own",
                (unsigned long)(ns / 1000000ull));
    }
}

/* MapPhysicalMemory (0x2C) or UnmapPhysicalMemory (0x2D) with arguments in:
   sends it and counts what it did. */
static void phys_call(uint32_t n, const uint64_t *in, uint64_t *r, uint64_t site)
{
    O2nGatePhys *p = &g_o2n_gate_phys;
    if (n == 0x2D) {
        gb_edges(in[0], in[1]);
    }
    uint64_t before = mapped_in(in[0], in[1]);
    o2n_svc_invoke(r, n);
    uint32_t rc = (uint32_t)r[0];
    /* A map that fails for want of memory waits for reclaim passes, as the
       runtime's own maps do (o2n/commit.h): on the Switch 2 the game has
       far more memory, and its own heap holds pages it never wrote. The
       failure goes to the game once two passes found nothing to give back,
       or after O2N_COMMIT_OOM_TRIES waits (2 s) in which one said anything
       (an SDK may map until a map fails and then trim its caches). With no
       answer at all, the supervisor held up, it waits on, up to
       O2N_COMMIT_OOM_MAX waits. */
    uint32_t tries = 0, timed = 0;
    const uint32_t empty0 = __atomic_load_n(&g_o2n_commit.oom_empty, __ATOMIC_ACQUIRE);
    const uint32_t answers0 = __atomic_load_n(&g_o2n_commit.oom_answers, __ATOMIC_ACQUIRE);
    for (; n == 0x2C && o2n_commit_rc_waits(rc) && timed < O2N_COMMIT_OOM_MAX &&
           __atomic_load_n(&g_o2n_commit.oom_empty, __ATOMIC_ACQUIRE) - empty0 <
               O2N_COMMIT_OOM_EMPTY &&
           (timed < O2N_COMMIT_OOM_TRIES ||
            __atomic_load_n(&g_o2n_commit.oom_answers, __ATOMIC_ACQUIRE) == answers0);
         tries++) {
        timed += o2n_commit_oom_wait(&g_o2n_commit);
        for (int i = 0; i < 8; i++) {
            r[i] = in[i];
        }
        o2n_svc_invoke(r, n);
        rc = (uint32_t)r[0];
    }
    if (tries) {
        __atomic_add_fetch(rc ? &p->oom_failed : &p->oom_waited, 1, __ATOMIC_RELAXED);
        if (__atomic_fetch_add(&g_phys_oom_logged, 1, __ATOMIC_RELAXED) < PHYS_FAIL_LOGGED) {
            char where_oom[48];
            o2n_gate_describe(site, where_oom, sizeof(where_oom));
            O2N_INFO("game memory: MapPhysicalMemory(0x%lx, %lu KiB) at %s %s after %u waits "
                     "of up to %u ms for a reclaim pass",
                     (unsigned long)in[0], (unsigned long)(in[1] >> 10), where_oom,
                     rc ? "still failed" : "succeeded", tries,
                     (unsigned)(O2N_COMMIT_OOM_WAIT_NS / 1000000u));
        }
    }
    char where[48];
    if (rc != 0) {
        if (n != 0x2C) {
            return;
        }
        uint64_t k = __atomic_add_fetch(&p->failed, 1, __ATOMIC_RELAXED);
        uint32_t zero = 0;
        __atomic_compare_exchange_n(&p->first_rc, &zero, rc, false, __ATOMIC_RELAXED,
                                    __ATOMIC_RELAXED);
        uint32_t again = __atomic_exchange_n(&p->pending, 1, __ATOMIC_RELAXED);
        if (__atomic_fetch_add(&g_phys_fail_logged, 1, __ATOMIC_RELAXED) < PHYS_FAIL_LOGGED ||
            (k & 63) == 0) {
            uint64_t free_mib;
            phys_free_mib(&free_mib);
            o2n_gate_describe(site, where, sizeof(where));
            O2N_ERR("game memory: MapPhysicalMemory(0x%lx, %lu KiB) at %s failed with 0x%x "
                    "(failure %lu%s); the game has %lu MiB mapped itself (%lu MiB of it given "
                    "back by the runtime), lazy memory %lu MiB; %lu MiB free in the process",
                    (unsigned long)in[0], (unsigned long)(in[1] >> 10), where, rc,
                    (unsigned long)k, again ? ", the map before failed too" : "",
                    (unsigned long)(__atomic_load_n(&p->mapped, __ATOMIC_RELAXED) >> 20),
                    (unsigned long)(__atomic_load_n(&g_o2n_gb.out, __ATOMIC_RELAXED) >> 20),
                    (unsigned long)(o2n_commit_bytes(&g_o2n_commit) >> 20),
                    (unsigned long)free_mib);
        }
        return;
    }
    uint64_t after = mapped_in(in[0], in[1]), now;
    o2n_nvn_gb_forget(in[0], in[1]); /* no longer given back by the runtime */
    if (n == 0x2C) {
        uint64_t added = before == UINT64_MAX || after == UINT64_MAX || after < before
                             ? in[1]
                             : after - before;
        now = __atomic_add_fetch(&p->mapped, added, __ATOMIC_RELAXED);
        __atomic_add_fetch(&p->maps, 1, __ATOMIC_RELAXED);
        uint64_t peak = __atomic_load_n(&p->peak, __ATOMIC_RELAXED);
        while (now > peak && !__atomic_compare_exchange_n(&p->peak, &peak, now, true,
                                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
        bool after_fail = __atomic_exchange_n(&p->pending, 0, __ATOMIC_RELAXED) != 0;
        if (after_fail ||
            (added >= PHYS_BIG_MAP &&
             __atomic_fetch_add(&g_phys_big_logged, 1, __ATOMIC_RELAXED) < PHYS_BIG_LOGGED)) {
            o2n_gate_describe(site, where, sizeof(where));
            O2N_INFO("game memory: %s%lu MiB mapped at 0x%lx by %s; the game has %lu MiB mapped "
                     "itself (%lu MiB of it given back by the runtime)",
                     after_fail ? "after the failed map(s), " : "",
                     (unsigned long)(added >> 20), (unsigned long)in[0], where,
                     (unsigned long)(now >> 20),
                     (unsigned long)(__atomic_load_n(&g_o2n_gb.out, __ATOMIC_RELAXED) >> 20));
        }
    } else {
        uint64_t gone = before == UINT64_MAX || after == UINT64_MAX || before < after
                            ? in[1]
                            : before - after;
        uint64_t cur = __atomic_load_n(&p->mapped, __ATOMIC_RELAXED);
        while (!__atomic_compare_exchange_n(&p->mapped, &cur, cur > gone ? cur - gone : 0, true,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
        __atomic_add_fetch(&p->unmaps, 1, __ATOMIC_RELAXED);
        if (gone >= PHYS_BIG_MAP &&
            __atomic_fetch_add(&g_phys_big_logged, 1, __ATOMIC_RELAXED) < PHYS_BIG_LOGGED) {
            o2n_gate_describe(site, where, sizeof(where));
            O2N_INFO("game memory: %lu MiB unmapped at 0x%lx by %s", (unsigned long)(gone >> 20),
                     (unsigned long)in[0], where);
        }
    }
}

void o2n_gate_phys_status(bool final)
{
    static uint64_t last; /* supervisor only */
    const O2nGatePhys *p = &g_o2n_gate_phys;
    uint64_t maps = __atomic_load_n(&p->maps, __ATOMIC_RELAXED),
             unmaps = __atomic_load_n(&p->unmaps, __ATOMIC_RELAXED),
             failed = __atomic_load_n(&p->failed, __ATOMIC_RELAXED);
    uint64_t calls = maps + unmaps + failed;
    if (calls == 0 || (!final && calls == last)) {
        return;
    }
    last = calls;
    uint64_t free_mib;
    phys_free_mib(&free_mib);
    O2N_INFO("game memory: %lu MiB mapped by the game itself (MapPhysicalMemory; peak %lu MiB; "
             "%lu maps, %lu unmaps, %lu failed maps%s; %lu maps waited for a reclaim pass and "
             "then succeeded); %lu MiB free in the process",
             (unsigned long)(__atomic_load_n(&p->mapped, __ATOMIC_RELAXED) >> 20),
             (unsigned long)(__atomic_load_n(&p->peak, __ATOMIC_RELAXED) >> 20),
             (unsigned long)maps, (unsigned long)unmaps, (unsigned long)failed,
             failed ? ", see the first ones above" : "",
             (unsigned long)__atomic_load_n(&p->oom_waited, __ATOMIC_RELAXED),
             (unsigned long)free_mib);
}

/* The game sizes its heap from some pair of memory-size IDs. The first use
   of each is logged with the answer. */
static uint32_t g_meminfo_logged[4];

static void log_memory_info(const uint64_t *in, const uint64_t *out, const char *note)
{
    static const uint32_t ids[4] = {6, 7, 21, 22};
    for (int k = 0; k < 4; k++) {
        if ((uint32_t)in[1] == ids[k] &&
            __atomic_fetch_add(&g_meminfo_logged[k], 1, __ATOMIC_RELAXED) == 0) {
            O2N_INFO("game GetInfo %u (handle 0x%lx, sub %lu) -> 0x%x, 0x%lx (%lu MiB) %s; first "
                     "use of this ID",
                     ids[k], (unsigned long)in[2], (unsigned long)in[3], (uint32_t)out[0],
                     (unsigned long)out[1], (unsigned long)(out[1] >> 20), note);
        }
    }
}

/* The runtime's own requests made while it answers a game request (the
   aud:u bridge opening a service): sent from the same message buffer as the
   game's, with the same SVC. */
static uint32_t runtime_send(void *ctx, uint32_t handle, void *msg, size_t cap)
{
    if (*(const uint32_t *)ctx == 0x22) {
        return svcSendSyncRequestWithUserBuffer(msg, cap, handle);
    }
    return svcSendSyncRequest(handle);
}

/* A game request through svc (0x21 or 0x22): traced, renumbered if it is a
   Switch 2 command with a Switch 1 equivalent, and answered by the runtime
   instead of being sent if the service must not see it (o2n_ipc_local). */
/* The longest request a game thread sent to a service since the last
   o2n_ipc_frame_longest, its session and command (o2n/ipc.h). The three
   are not stored together: a request that ties the longest from another
   thread may name the other one's session. */
static uint64_t g_ipc_long_ticks;
static uint32_t g_ipc_long_handle, g_ipc_long_cmd;

void o2n_ipc_frame_longest(uint64_t *ticks, uint32_t *handle, uint32_t *cmd)
{
    *handle = __atomic_load_n(&g_ipc_long_handle, __ATOMIC_RELAXED);
    *cmd = __atomic_load_n(&g_ipc_long_cmd, __ATOMIC_RELAXED);
    *ticks = __atomic_exchange_n(&g_ipc_long_ticks, 0, __ATOMIC_ACQ_REL);
}

static void ipc_long_note(uint64_t ticks, uint32_t handle, uint32_t cmd)
{
    uint64_t cur = __atomic_load_n(&g_ipc_long_ticks, __ATOMIC_RELAXED);
    while (ticks > cur) {
        if (__atomic_compare_exchange_n(&g_ipc_long_ticks, &cur, ticks, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            __atomic_store_n(&g_ipc_long_handle, handle, __ATOMIC_RELAXED);
            __atomic_store_n(&g_ipc_long_cmd, cmd, __ATOMIC_RELAXED);
            return;
        }
    }
}

static void send_request(uint64_t *r, uint32_t svc, uint32_t handle, void *msg, size_t cap,
                         uint64_t site, uint64_t game_fp)
{
    if (g_o2n_gate.lazy) {
        /* A file read into a buffer far larger than the file is cut to the
           file before its buffer is mapped (o2n_ipc_clip_file_read). */
        if (svc == 0x22) {
            lazy_msg(svc, msg, cap);
        }
        (void)o2n_ipc_clip_file_read(handle, msg, cap, runtime_send, &svc);
        lazy_ipc(svc, msg, cap, false);
    }
    O2nIpcCall c;
    o2n_ipc_begin(&c, handle, msg, cap);
    c.send = runtime_send;
    c.send_ctx = &svc;
    o2n_ipc_translate(&c, msg, cap);
    uint32_t closes[O2N_IPC_MAX_HANDLES];
    uint32_t n_close = 0;
    if (o2n_ipc_local(&c, msg, cap, closes, &n_close)) {
        for (uint32_t k = 0; k < n_close; k++) {
            o2n_ipc_forget(closes[k]);
            svcCloseHandle(closes[k]);
        }
        r[0] = c.local_kernel_rc;
    } else if (c.fs) {
        /* The game's clones share one fsp-srv session (ipc.c, fs_clone):
           count the requests that queue behind another one. */
        bool busy = o2n_ipc_fs_enter();
        uint64_t t0 = armGetSystemTick();
        o2n_svc_invoke(r, svc);
        uint64_t dt = armGetSystemTick() - t0;
        o2n_ipc_fs_leave(busy ? (uint32_t)(armTicksToNs(dt) / 1000) : 0);
        ipc_long_note(dt, handle, c.req.cmd);
    } else {
        uint64_t t0 = armGetSystemTick();
        o2n_svc_invoke(r, svc);
        ipc_long_note(armGetSystemTick() - t0, handle, c.req.cmd);
    }
    o2n_ipc_end(&c, (uint32_t)r[0], msg, cap, g_o2n_gate.ipc_trace);
    retry_check(&c, site, game_fp);
}

static void dispatch(O2nGateFrame *f, uint64_t game_fp, const uint64_t *in);

/* One SVC of the presenting thread: its time by kind, and where the longest
   call since the last report came from. Runs on that game thread: tick
   reads, atomics and svcQueryMemory (for the frame chain, only when a call
   is the longest so far). The SVC wrappers are leaf functions: the caller
   of the wrapper is the first origin, game_fp's chain gives the rest. */
static void frame_svc_chain(const O2nGateFrame *f, uint64_t game_fp, uint64_t *at)
{
    at[0] = caller_of(f);
    uint64_t fp = game_fp;
    for (uint32_t i = 1; i < O2N_FW_DEPTH; i++) {
        uint64_t ret = 0;
        if (fp && !(fp & 0xF) && o2n_gate_readable(fp, 16)) {
            const volatile uint64_t *fr = (const volatile uint64_t *)(uintptr_t)fp;
            ret = fr[1];
            fp = fr[0] > fp ? fr[0] : 0;
        } else {
            fp = 0;
        }
        at[i] = ret;
    }
}

static void frame_svc_time(O2nFrameWaits *w, uint32_t n, uint64_t ticks, uint64_t x0,
                           const O2nGateFrame *f, uint64_t game_fp)
{
    uint32_t k = o2n_fw_kind(n);
    __atomic_fetch_add(&w->ticks[k], ticks, __ATOMIC_RELAXED);
    __atomic_fetch_add(&w->calls[k], 1, __ATOMIC_RELAXED);
    if (k == O2N_FW_SLEEP && ticks > __atomic_load_n(&w->sleep_longest, __ATOMIC_ACQUIRE)) {
        frame_svc_chain(f, game_fp, w->sleep_at);
        w->sleep_asked = (int64_t)x0;
        __atomic_store_n(&w->sleep_longest, ticks, __ATOMIC_RELEASE);
    }
    if (ticks <= __atomic_load_n(&w->longest, __ATOMIC_ACQUIRE)) {
        return;
    }
    frame_svc_chain(f, game_fp, w->longest_at);
    w->longest_svc = n;
    __atomic_store_n(&w->longest, ticks, __ATOMIC_RELEASE);
}

void o2n_gate_dispatch(O2nGateFrame *f, uint64_t game_fp)
{
    uint32_t n = (uint32_t)f->num & 0xFFFF;
    uint64_t in[8];
    o2n_memcpy(in, f->x, sizeof(in));
    /* ExitThread and ReturnFromException do not return, so their slot would
       stay taken; they name no memory. With every slot taken, each SVC
       counts as one without a slot and every reclaim pass is refused. */
    const bool track = g_o2n_gate.lazy && n != 0x0A && n != 0x28;
    Inflight *e = track ? inflight_claim(n, in) : NULL;
    const uint64_t me = tls_base();
    O2nFrameWaits *const tw = me == __atomic_load_n(&g_o2n_frame_tls, __ATOMIC_RELAXED)
                                  ? &g_o2n_frame_waits
                              : me == __atomic_load_n(&g_o2n_feed_tls, __ATOMIC_RELAXED)
                                  ? &g_o2n_feed_waits
                                  : NULL;
    const uint64_t t0 = tw ? armGetSystemTick() : 0;
    O2nSchedEv *const se = __atomic_load_n(&g_o2n_sched_on, __ATOMIC_RELAXED)
                               ? o2n_sched_call(n, in, caller_of(f), game_fp)
                               : NULL;
    dispatch(f, game_fp, in);
    if (se) {
        o2n_sched_done(se);
    }
    if (tw) {
        frame_svc_time(tw, n, armGetSystemTick() - t0, in[0], f, game_fp);
    }
    if (track) {
        inflight_release(e);
    }
}

static void dispatch(O2nGateFrame *f, uint64_t game_fp, const uint64_t *in)
{
    uint32_t n = (uint32_t)f->num & 0xFFFF;
    uint64_t *r = f->x;
    const char *note = "";
    __atomic_fetch_add(&g_o2n_gate_stats.svc_calls, 1, __ATOMIC_RELAXED);
    if (n < 0x100) {
        __atomic_fetch_add(&g_o2n_gate_stats.svc_by_num[n], 1, __ATOMIC_RELAXED);
    }

    if (__atomic_load_n(&g_o2n_stop.reason, __ATOMIC_ACQUIRE) != O2N_STOP_NONE) {
        /* The game is stopped. The runtime closes the game's sessions and
           opens its own, which can reuse the same handle numbers: no game
           SVC may run from here on. */
        o2n_gate_park();
    }

    if (!allowed(n)) {
        char where[48];
        o2n_gate_describe(site_of(f), where, sizeof(where));
        O2N_ERR("svc 0x%x at %s is not permitted by the game's NPDM; the real kernel would "
                "raise an exception here",
                n, where);
        o2n_gate_stop(O2N_STOP_BAD_SVC, n, 0, 0, site_of(f));
        o2n_gate_park();
    }

    if (g_o2n_gate.lazy) {
        lazy_args(n, r);
    }

    switch (n) {
    case 0x01: { /* SetHeapSize */
        uint64_t want = r[1];
        if (want > (1ULL << 40)) {
            r[0] = RC_INVALID_SIZE;
            r[1] = 0;
            break;
        }
        if (g_o2n_gate.lazy) {
            note = "(lazy heap)";
            uint64_t old = __atomic_load_n(&g_o2n_commit.limit, __ATOMIC_ACQUIRE);
            if (want & ((2ULL << 20) - 1)) {
                r[0] = RC_INVALID_SIZE;
                r[1] = 0;
                break;
            }
            if (want > g_o2n_gate.lazy_cap) {
                O2N_ERR("game SetHeapSize(0x%lx): larger than the lazy heap range (0x%lx); "
                        "returning OutOfMemory",
                        (unsigned long)want, (unsigned long)g_o2n_gate.lazy_cap);
                r[0] = RC_OUT_OF_MEMORY;
                r[1] = 0;
                break;
            }
            __atomic_store_n(&g_o2n_commit.limit, want, __ATOMIC_RELEASE);
            O2N_INFO("game SetHeapSize(0x%lx): lazy heap at 0x%lx (was 0x%lx), %lu MiB mapped%s",
                     (unsigned long)want, (unsigned long)g_o2n_gate.lazy_base,
                     (unsigned long)old, (unsigned long)(o2n_commit_bytes(&g_o2n_commit) >> 20),
                     want < old ? "; chunks above the new size stay mapped (not released)" : "");
            r[0] = 0;
            r[1] = g_o2n_gate.lazy_base;
            break;
        }
        /* The real heap must end at launcher base + reserve + want, so that
           the game owns exactly [base + reserve, +want). The kernel computes
           the end from its heap region start, which can lie 2 MiB below the
           base the launcher was given: ask again with the corrected size
           until the end is right. */
        note = "(virtualized)";
        uint64_t base = g_o2n_gate.heap_base, game = game_heap_start();
        uint64_t target_end = game + want;
        uint64_t region_before = raw_info(4);
        uint64_t size = g_o2n_gate.heap_reserve + want, start = 0;
        uint32_t rc = 0;
        int tries = 0;
        for (; tries < 3; tries++) {
            uint64_t q[8];
            o2n_memset(q, 0, sizeof(q)); /* not an initializer: GCC would call newlib memset */
            q[1] = size;
            o2n_svc_invoke(q, 0x01);
            rc = (uint32_t)q[0];
            start = q[1];
            if (rc != 0 || start + size == target_end || start > base) {
                break;
            }
            size = target_end - start;
        }
        O2N_INFO("game SetHeapSize(0x%lx): kernel heap start 0x%lx (region 0x%lx before the "
                 "call), launcher base 0x%lx, real size 0x%lx after %d call(s) -> 0x%x",
                 (unsigned long)want, (unsigned long)start, (unsigned long)region_before,
                 (unsigned long)base, (unsigned long)size, tries + 1, rc);
        if (rc != 0) {
            r[0] = rc;
            r[1] = 0;
            break;
        }
        MemoryInfo mi;
        if (start + size != target_end || start > base ||
            (want && !heap_usable(game, want, &mi))) {
            O2N_ERR("heap: cannot give the game [0x%lx, 0x%lx): kernel heap [0x%lx, 0x%lx); "
                    "returning OutOfMemory",
                    (unsigned long)game, (unsigned long)target_end, (unsigned long)start,
                    (unsigned long)(start + size));
            r[0] = RC_OUT_OF_MEMORY;
            r[1] = 0;
            break;
        }
        r[0] = 0;
        r[1] = game;
        break;
    }
    case 0x06: /* QueryMemory */
        o2n_svc_invoke(r, 0x06);
        if ((uint32_t)r[0] == 0) {
            fix_meminfo((MemoryInfo *)(uintptr_t)in[0], in[2]);
        }
        break;
    case 0x07: { /* ExitProcess */
        char where[48];
        o2n_gate_describe(caller_of(f), where, sizeof(where));
        O2N_INFO("game called svcExitProcess (caller %s); backtrace:", where);
        o2n_gate_log_backtrace(O2N_LOG_INFO, game_fp);
        o2n_gate_stop(O2N_STOP_EXIT, 0, 0, 0, site_of(f));
        o2n_gate_park();
    }
    case 0x08: { /* CreateThread */
        int32_t core = (int32_t)r[5];
        int32_t sent = core >= 3 ? fold_core(core, (int32_t)in[4]) : core;
        r[5] = (uint32_t)sent;
        uint64_t args[8];
        o2n_memcpy(args, r, sizeof(args));
        limited_call(0x08, args, r);
        __atomic_fetch_add(&g_o2n_gate_stats.threads_created, 1, __ATOMIC_RELAXED);
        char entry[48];
        o2n_gate_describe(in[1], entry, sizeof(entry));
        u64 tid = 0;
        const char *how = sent != core ? " (folded)" : "";
        if (r[0] == 0) {
            svcGetThreadId(&tid, (Handle)r[1]);
            o2n_gate_note_thread((uint32_t)r[1]);
            if (core >= 3) {
                vcore_set((uint32_t)r[1], 1ULL << core);
            }
            /* -2: the process's default core, which the kernel makes the
               thread's only core. The game's main thread is pinned there
               too, and the kernel never switches between threads of one
               priority on a core, so a busy worker of the main thread's
               priority can hold that core for seconds. All application
               cores let the kernel move such a worker to a core that goes
               idle. It still starts on the default core, and a mask the
               game sets later replaces this one. */
            if (core == -2) {
                how = R_SUCCEEDED(svcSetThreadCoreMask((Handle)r[1], -3, APP_CORES))
                          ? " (any core)"
                          : " (any core refused)";
            }
        }
        O2N_INFO("game thread: entry %s prio %d core %d%s -> 0x%x handle 0x%x id %lu", entry,
                 (int32_t)in[4], core, how, (uint32_t)r[0], (uint32_t)r[1],
                 (unsigned long)tid);
        break;
    }
    case 0x0B: /* SleepThread */
        /* 0, -1 and -2 are yields, which hand the core only to threads of
           the same priority. The game spins on locks with yields (its
           nn::os::YieldThread), sized for more cores than the three a
           Switch 1 application has: a spinning thread can starve a
           lower-priority lock holder on its core for good. A short sleep
           lets every thread on the core run. */
        if ((int64_t)r[0] <= 0) {
            if (__atomic_exchange_n(&g_yield_told, true, __ATOMIC_RELAXED) == false) {
                O2N_INFO("game yields (svcSleepThread %ld) become %u us sleeps, so a spinning "
                         "thread cannot starve lower-priority threads on its core",
                         (long)(int64_t)r[0], (unsigned)(YIELD_SLEEP_NS / 1000));
            }
            r[0] = YIELD_SLEEP_NS;
            note = "(yield made a short sleep)";
            __atomic_fetch_add(&g_o2n_gate_sleeps.yields, 1, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&g_o2n_gate_sleeps.sleeps, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_o2n_gate_sleeps.sleep_ns, r[0], __ATOMIC_RELAXED);
        }
        o2n_svc_invoke(r, 0x0B);
        break;
    case 0x0D: { /* SetThreadPriority */
        /* Noted before the call: a thread that puts its own priority back at
           this moment (gfx.c unboost_caller) reads the new one, or reads it
           after it wrote the old one and writes again. */
        u64 tid = 0;
        uint32_t at = O2N_GATE_MAX_THREADS;
        if (R_SUCCEEDED(svcGetThreadId(&tid, (Handle)in[0]))) {
            at = thread_place(tid);
        }
        int32_t was = at < O2N_GATE_MAX_THREADS
                          ? __atomic_exchange_n(&g_thread_prio[at], (int32_t)in[1],
                                                __ATOMIC_ACQ_REL)
                          : -1;
        o2n_svc_invoke(r, 0x0D);
        if ((uint32_t)r[0] != 0 && at < O2N_GATE_MAX_THREADS) {
            __atomic_store_n(&g_thread_prio[at], was, __ATOMIC_RELEASE);
        }
        break;
    }
    case 0x0F: { /* SetThreadCoreMask */
        int32_t core = (int32_t)r[1];
        uint64_t mask = r[2];
        if (core >= 3 || (mask >> 3) != 0) {
            int32_t prio = -1;
            svcGetThreadPriority(&prio, (Handle)in[0]);
            uint64_t nm = fold_mask(mask, prio);
            core = fold_core(core, prio);
            if (core >= 0) {
                nm |= 1ULL << core;
            }
            if (nm != mask || core != (int32_t)r[1]) {
                note = "(cores folded)";
            }
            r[1] = (uint32_t)core;
            r[2] = nm;
        }
        {
            int32_t sent_core = (int32_t)r[1];
            uint64_t sent_mask = r[2];
            o2n_svc_invoke(r, 0x0F);
            if ((uint32_t)r[0] == 0) {
                vcore_set((uint32_t)in[0], in[2]);
            }
            u64 tid = 0;
            svcGetThreadId(&tid, (Handle)in[0]);
            O2N_INFO("game thread %lu: core mask 0x%lx, ideal core %d -> mask 0x%lx, ideal %d: "
                     "0x%x",
                     (unsigned long)tid, (unsigned long)in[2], (int32_t)in[1],
                     (unsigned long)sent_mask, sent_core, (uint32_t)r[0]);
        }
        break;
    }
    case 0x0A: /* ExitThread */
        vcore_forget();
        o2n_svc_invoke(r, 0x0A);
        break;
    case 0x10: { /* GetCurrentProcessorNumber */
        o2n_svc_invoke(r, 0x10);
        int32_t v = vcore_get();
        if (v >= 0) {
            r[0] = (uint32_t)v;
        }
        break;
    }
    case 0x16: /* CloseHandle */
        /* One of several game references to a shared fsp-srv session
           (ipc.c, fs_clone): only the last one closes it. */
        if (o2n_ipc_release_alias((uint32_t)r[0])) {
            r[0] = 0;
            break;
        }
        o2n_ipc_forget((uint32_t)r[0]);
        forget_thread((uint32_t)r[0]);
        o2n_svc_invoke(r, 0x16);
        break;
    case 0x1A: /* ArbitrateLock(owner, addr, tag) */
        if (__atomic_load_n(&g_o2n_lock_spin_on, __ATOMIC_RELAXED) && lock_spin(r)) {
            note = "(the lock was freed while the gate checked it)";
            break;
        }
        o2n_svc_invoke(r, 0x1A);
        break;
    case 0x1E: /* GetSystemTick */
        o2n_svc_invoke(r, 0x1E);
        if (g_o2n_gate.scale_ticks) {
            r[0] = scale_tick(r[0]);
        }
        break;
    case 0x1F: { /* ConnectToNamedPort */
        char name[16];
        copy_name(name, sizeof(name), in[1], 12);
        /* The launcher closes its own sm: session just before the game
           starts, and the slot comes back only once sm closes its end too
           (o2n_sm_reopen in loader.c): the game's connect waits for that,
           5 ms a try, up to 1 s, instead of failing with LimitReached. */
        int tries = 0;
        for (;;) {
            o2n_memcpy(r, in, 8 * sizeof(uint64_t));
            o2n_svc_invoke(r, 0x1F);
            if ((uint32_t)r[0] != 0x10801 || o2n_strcmp(name, "sm:") != 0 || ++tries >= 200) {
                break;
            }
            svcSleepThread(5000000LL);
        }
        if (tries) {
            O2N_INFO("game ConnectToNamedPort(\"%s\"): waited %d ms for a session slot", name,
                     tries * 5);
        }
        if ((uint32_t)r[0] == 0) {
            o2n_ipc_name_handle((uint32_t)r[1], name);
        }
        O2N_INFO("game ConnectToNamedPort(\"%s\") -> 0x%x", name, (uint32_t)r[0]);
        break;
    }
    case 0x21: /* SendSyncRequest */
        send_request(r, 0x21, (uint32_t)r[0], (void *)(uintptr_t)tls_base(), 0x100, site_of(f),
                     game_fp);
        break;
    case 0x22: /* SendSyncRequestWithUserBuffer */
        send_request(r, 0x22, (uint32_t)r[2], (void *)(uintptr_t)r[0], (size_t)r[1],
                     site_of(f), game_fp);
        break;
    case 0x23: { /* SendAsyncRequestWithUserBuffer: response arrives later */
        char name[O2N_IPC_NAME_MAX];
        o2n_ipc_handle_name((uint32_t)r[3], name, sizeof(name));
        if (g_o2n_gate.lazy) {
            lazy_ipc(0x23, (const void *)(uintptr_t)r[1], (size_t)r[2], true);
        }
        o2n_svc_invoke(r, 0x23);
        O2N_INFO("ipc %s: async request -> 0x%x (response not traced)", name, (uint32_t)r[0]);
        break;
    }
    case 0x26: { /* Break */
        uint32_t reason = (uint32_t)r[0];
        uint64_t addr = r[1], size = r[2], word = 0;
        if (addr && size >= 4 && size <= 0x1000 && o2n_gate_readable(addr, size)) {
            word = size >= 8 ? o2n_rd64((const void *)(uintptr_t)addr)
                             : o2n_rd32((const void *)(uintptr_t)addr);
        }
        char where[48], caller[48];
        o2n_gate_describe(site_of(f), where, sizeof(where));
        o2n_gate_describe(caller_of(f), caller, sizeof(caller));
        if (reason & 0x80000000u) {
            O2N_INFO("game svcBreak notification 0x%x (buf 0x%lx size 0x%lx) at %s", reason,
                     (unsigned long)addr, (unsigned long)size, where);
            r[0] = 0;
            break;
        }
        O2N_ERR("game called svcBreak(reason 0x%x, buf 0x%lx, size 0x%lx, first word 0x%lx) "
                "at %s, caller %s",
                reason, (unsigned long)addr, (unsigned long)size, (unsigned long)word, where,
                caller);
        /* x29 belongs to the svcBreak wrapper's caller (the wrapper is a
           leaf), so the chain starts at that caller's caller. */
        o2n_gate_log_backtrace(O2N_LOG_ERROR, game_fp);
        o2n_nvn_fault_report_wait(5000);
        o2n_gate_stop(O2N_STOP_BREAK, reason, word, size, site_of(f));
        o2n_gate_park();
    }
    case 0x27: { /* OutputDebugString */
        uint64_t s = r[0], len = r[1];
        if (len > 200) {
            len = 200;
        }
        if (len && o2n_gate_readable(s, len)) {
            const char *p = (const char *)(uintptr_t)s;
            while (len && (p[len - 1] == '\n' || p[len - 1] == '\r')) {
                len--;
            }
            O2N_INFO("game: %.*s", (int)len, p);
        }
        r[0] = 0;
        break;
    }
    case 0x29: /* GetInfo */
        svc_get_info(r, &note);
        log_memory_info(in, r, note);
        break;
    case 0x13: /* MapSharedMemory(handle, addr, size, perm) */
    case 0x51: /* MapTransferMemory(handle, addr, size, perm) */
        /* The SDK maps these at an address it picks at random among the
           ranges it thinks are free, and picks again only on
           InvalidCurrentMemory. Anything else aborts the game. A range in
           a region the game is not told of is refused with
           InvalidMemoryRegion (shared and transfer memory may not lie in
           the heap or alias region), so it is answered as in use. Stacks
           are mapped at random too, but the SDK picks again on any error
           there. */
        o2n_svc_invoke(r, n);
        if (n == 0x13 && (uint32_t)r[0] == 0 && in[2] == O2N_HID_SHMEM_SIZE) {
            uint64_t none = 0;
            __atomic_compare_exchange_n(&g_o2n_hid_shmem, &none, in[1], false, __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED);
        }
        if ((uint32_t)r[0] == RC_INVALID_MEMORY_REGION && in_untold_region(in[1], in[2])) {
            r[0] = RC_INVALID_CURRENT_MEMORY;
            note = "(in a region the game is not told of: answered as in use)";
            if (__atomic_fetch_add(&g_untold_logged, 1, __ATOMIC_RELAXED) < 4) {
                O2N_INFO("svc 0x%x at 0x%lx+0x%lx: in the kernel's heap or alias region, which "
                         "the game is not told of; answered InvalidCurrentMemory so that it "
                         "picks another address",
                         n, (unsigned long)in[1], (unsigned long)in[2]);
            }
        }
        break;
    case 0x15: /* CreateTransferMemory(-, addr, size, perm) */
        limited_call(0x15, in, r);
        break;
    case 0x14: /* UnmapSharedMemory(handle, addr, size) */
        if (in[1] && __atomic_load_n(&g_o2n_hid_shmem, __ATOMIC_RELAXED) == in[1]) {
            __atomic_store_n(&g_o2n_hid_shmem, 0, __ATOMIC_RELEASE); /* before the unmap */
        }
        o2n_svc_invoke(r, n);
        break;
    case 0x2C: /* MapPhysicalMemory(addr, size) */
    case 0x2D: /* UnmapPhysicalMemory(addr, size) */
        phys_call(n, in, r, site_of(f));
        break;
    default:
        if (n >= 0x80) {
            if (__atomic_fetch_add(&g_unimpl_logged[n - 0x80], 1, __ATOMIC_RELAXED) == 0) {
                char where[48];
                o2n_gate_describe(site_of(f), where, sizeof(where));
                O2N_ERR("svc 0x%x at %s has no Switch 1 equivalent; returning 0x%x "
                        "(NotImplemented)",
                        n, where, RC_NOT_IMPLEMENTED);
            }
            r[0] = RC_NOT_IMPLEMENTED;
            note = "(not implemented)";
        } else {
            o2n_svc_invoke(r, n);
        }
        break;
    }
    if (g_o2n_gate.lazy) {
        lazy_check(n, in, r);
    }
    trace(n, in, r, site_of(f), note);
}
