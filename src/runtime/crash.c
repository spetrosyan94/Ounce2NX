/*
 * CPU exception handler. The kernel enters it at the runtime NSO's entry (the
 * process entry point) for any thread that faults, so it also catches game
 * threads. It runs on libnx's single exception stack and must not use libnx
 * thread state: built with -mgeneral-regs-only, logs through the lock-free
 * ring only, then ends the faulting thread so the stack is free again.
 */

#include <switch/types.h>
#include <switch/arm/counter.h>
#include <switch/arm/thread_context.h>
#include <switch/kernel/svc.h>
#include <switch/result.h>

#include "o2n/commit.h"
#include "o2n/gate.h"
#include "o2n/giveback.h"
#include "o2n/log.h"
#include "o2n/util.h"
#include "o2n/zram.h"

alignas(16) u8 __nx_exception_stack[0x8000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);

uint64_t g_o2n_launcher_tid;
static uint32_t g_crash_count;
/* Set by the exception entry (commit_asm.s): the TLS pointer of the thread
   whose crash is reported, and how many other threads faulted meanwhile and
   were parked there. */
uint64_t g_o2n_crash_owner;
uint64_t g_o2n_crash_parked;

bool o2n_gate_readable(uint64_t addr, uint64_t size);

/* Called when the launcher's own main thread faults: writes what is known. */
__attribute__((weak)) void o2n_on_launcher_crash(void)
{
}

static const char *ec_name(uint32_t ec)
{
    switch (ec) {
    case 0x00:
        return "undefined instruction";
    case 0x0E:
        return "illegal execution state";
    case 0x15:
        return "svc";
    case 0x18:
        return "system register trap";
    case 0x20:
    case 0x21:
        return "instruction abort";
    case 0x22:
        return "pc alignment";
    case 0x24:
    case 0x25:
        return "data abort";
    case 0x26:
        return "sp alignment";
    case 0x2F:
        return "serror";
    case 0x3C:
        return "brk";
    default:
        return "other";
    }
}

/* The loads that led to the fault, made again. The window is the run of
   plain loads, adds and moves right before pc (it ends at anything else; a
   branch into its middle is what it cannot see). A register the window does
   not write still holds what the code used, so each load can be repeated
   from the start. A register that then comes out different from the one the
   game had means the memory changed in between: another thread wrote it, or
   the game read a page of a returning chunk before it was filled
   (o2n/zram.h). */
static void replay_loads(const ThreadExceptionDump *ctx)
{
    enum { MAX = 16 };
    uint64_t pc = ctx->pc.x & ~3ULL, reg[32];
    uint32_t op[MAX], known = ~0u, written = 0;
    int n = 0;
    if (!o2n_gate_readable(pc, 4)) {
        return;
    }
    for (; n < MAX && o2n_gate_readable(pc - 4 * (n + 1), 4); n++) {
        uint32_t w = *(const uint32_t *)(uintptr_t)(pc - 4 * (n + 1));
        bool load = (w & 0xbfc00000) == 0xb9400000; /* ldr w/x, [xn, #imm] */
        bool fp = (w & 0xbfc00000) == 0xbd400000;   /* ldr s/d, [xn, #imm] */
        bool add = (w & 0xff800000) == 0x91000000;  /* add xd, xn, #imm */
        bool mov = (w & 0xffe0ffe0) == 0xaa0003e0;  /* mov xd, xm */
        if (!(load || fp || mov || (add && (w & 31) != 31))) {
            break;
        }
        op[n] = w;
        written |= fp ? 0 : 1u << (w & 31);
    }
    for (int r = 0; r < 29; r++) {
        reg[r] = ctx->cpu_gprs[r].x;
    }
    reg[29] = ctx->fp.x;
    reg[30] = ctx->lr.x;
    reg[31] = ctx->sp.x; /* as a base; never a destination here */
    known &= ~(written & 0x7fffffff);
    for (int i = n - 1; i >= 0; i--) {
        uint32_t w = op[i], rd = w & 31, rn = (w >> 5) & 31;
        uint64_t at = pc - 4 * (uint64_t)(i + 1), v = 0;
        bool ok;
        char where[48];
        if ((w & 0xbfc00000) == 0xbd400000) {
            continue;
        }
        if ((w & 0xffe0ffe0) == 0xaa0003e0) {
            rn = (w >> 16) & 31;
            ok = rn != 31 && (known >> rn & 1);
            v = reg[rn];
        } else if ((w & 0xff800000) == 0x91000000) {
            ok = known >> rn & 1;
            v = reg[rn] + ((uint64_t)(w >> 10 & 0xfff) << (w >> 22 & 1 ? 12 : 0));
        } else {
            uint32_t size = w >> 30 & 1 ? 8 : 4;
            uint64_t a = reg[rn] + (uint64_t)(w >> 10 & 0xfff) * size;
            o2n_gate_describe(at, where, sizeof(where));
            ok = (known >> rn & 1) && o2n_gate_readable(a, size);
            if (ok) {
                v = size == 8 ? *(const uint64_t *)(uintptr_t)a : *(const uint32_t *)(uintptr_t)a;
                O2N_ERR("  read again, %s: x%u = [0x%lx] = 0x%lx now", where, rd, (unsigned long)a,
                        (unsigned long)v);
            } else if (known >> rn & 1) {
                O2N_ERR("  read again, %s: x%u = [0x%lx]: not mapped now", where, rd,
                        (unsigned long)a);
            }
        }
        if (rd != 31) {
            reg[rd] = v;
            known = ok ? known | 1u << rd : known & ~(1u << rd);
        }
    }
    /* The verdict is about the register the faulting instruction used as
       its base (a load or store: bits 27 and 25 are 1 and 0). The same
       value now rules out a passing value only: a write lost before the
       read would look the same. */
    uint32_t at_pc = *(const uint32_t *)(uintptr_t)pc, base = at_pc >> 5 & 31;
    bool mem = (at_pc & 0x0a000000) == 0x08000000 && base != 31;
    for (uint32_t r = 0; r < 31; r++) {
        uint64_t had = r < 29 ? ctx->cpu_gprs[r].x : r == 29 ? ctx->fp.x : ctx->lr.x;
        const char *what = mem && r == base ? " (the fault's base)" : "";
        if (!(written >> r & 1)) {
            continue;
        }
        if (!(known >> r & 1)) {
            if (mem && r == base) {
                O2N_ERR("  read again: x%u%s could not be read again", r, what);
            }
        } else if (had != reg[r]) {
            O2N_ERR("  read again: x%u%s was 0x%lx at the crash and comes out 0x%lx now: the "
                    "memory CHANGED in between",
                    r, what, (unsigned long)had, (unsigned long)reg[r]);
        } else if (mem && r == base) {
            O2N_ERR("  read again: x%u%s comes out 0x%lx again: no passing value (a write lost "
                    "before the read would look the same)",
                    r, what, (unsigned long)had);
        }
    }
}

void __libnx_exception_handler(ThreadExceptionDump *ctx)
{
    u64 t_crash = armGetSystemTick();
    uint32_t n = __atomic_fetch_add(&g_crash_count, 1, __ATOMIC_ACQ_REL);
    u64 tid = 0;
    svcGetThreadId(&tid, CUR_THREAD_HANDLE);

    char pc[48], lr[48];
    o2n_gate_describe(ctx->pc.x, pc, sizeof(pc));
    o2n_gate_describe(ctx->lr.x, lr, sizeof(lr));
    uint32_t ec = ctx->esr >> 26;
    O2N_ERR("crash #%u on thread %lu: %s (desc 0x%x, esr 0x%x) at %s, lr %s, far 0x%lx", n,
            (unsigned long)tid, ec_name(ec), ctx->error_desc, ctx->esr, pc, lr,
            (unsigned long)ctx->far.x);
    extern volatile uint64_t sf_fault_record[3];
    u64 sf_total=0,sf_used=0;
    svcGetInfo(&sf_total,InfoType_TotalMemorySize,CUR_PROCESS_HANDLE,0);
    svcGetInfo(&sf_used,InfoType_UsedMemorySize,CUR_PROCESS_HANDLE,0);
    O2N_ERR("P316: CPU chunk 0x%lx rc 0x%lx visitWaits %lu same %u freeKiB %lu",
            sf_fault_record[0],sf_fault_record[2],sf_fault_record[1],
            (unsigned)((ctx->far.x & ~65535ull)==sf_fault_record[0] && sf_fault_record[2]),(sf_total-sf_used)>>10);
    /* A fault in the lazy heap that the exception entry passed on. */
    bool out_of_memory = false;
    if (ec == 0x24 && (ctx->esr & 0x3c) == 0x04 && o2n_commit_inside(&g_o2n_commit, ctx->far.x)) {
        if (g_o2n_commit.fail_count) {
            out_of_memory = true;
            O2N_ERR("lazy memory: no memory for the chunk at 0x%lx (map result 0x%x) with %lu "
                    "MiB mapped: the game ran out of memory here",
                    (unsigned long)g_o2n_commit.fail_addr, g_o2n_commit.fail_rc,
                    (unsigned long)(o2n_commit_bytes(&g_o2n_commit) >> 20));
        } else if (g_o2n_commit.gave_up) {
            O2N_ERR("lazy memory: the chunk is marked mapped but the access kept faulting");
        }
    }
    if (__atomic_load_n(&g_o2n_gate_phys.maps, __ATOMIC_RELAXED)) {
        O2N_ERR("game memory: %lu MiB mapped by the game itself (%lu MiB of it given back by the "
                "runtime; peak %lu MiB), %lu failed map(s)%s",
                (unsigned long)(__atomic_load_n(&g_o2n_gate_phys.mapped, __ATOMIC_RELAXED) >> 20),
                (unsigned long)(__atomic_load_n(&g_o2n_gb.out, __ATOMIC_RELAXED) >> 20),
                (unsigned long)(__atomic_load_n(&g_o2n_gate_phys.peak, __ATOMIC_RELAXED) >> 20),
                (unsigned long)__atomic_load_n(&g_o2n_gate_phys.failed, __ATOMIC_RELAXED),
                __atomic_load_n(&g_o2n_gate_phys.pending, __ATOMIC_RELAXED)
                    ? ", the last one too: no map has succeeded since"
                    : "");
    }

    if (n == 0) {
        for (int r = 0; r < 28; r += 4) {
            O2N_ERR("  x%-2d %016lx %016lx %016lx %016lx", r, (unsigned long)ctx->cpu_gprs[r].x,
                    (unsigned long)ctx->cpu_gprs[r + 1].x, (unsigned long)ctx->cpu_gprs[r + 2].x,
                    (unsigned long)ctx->cpu_gprs[r + 3].x);
        }
        O2N_ERR("  x28 %016lx fp %016lx lr %016lx sp %016lx pstate %x",
                (unsigned long)ctx->cpu_gprs[28].x, (unsigned long)ctx->fp.x,
                (unsigned long)ctx->lr.x, (unsigned long)ctx->sp.x, ctx->pstate);
        /* What each register points at: 6 words, as module offsets where
           they point into a module (a job, its target, a vtable). */
        for (int r = 0; r < 31; r++) {
            uint64_t v = r < 29 ? ctx->cpu_gprs[r].x : (r == 29 ? ctx->fp.x : ctx->sp.x);
            if (v < 0x10000 || (v & 7) || !o2n_gate_readable(v, 48)) {
                continue;
            }
            const uint64_t *w = (const uint64_t *)(uintptr_t)v;
            char d[6][40];
            for (int i = 0; i < 6; i++) {
                o2n_gate_describe(w[i], d[i], sizeof(d[i]));
            }
            char name[8];
            if (r < 29) {
                o2n_snprintf(name, sizeof(name), "x%d", r);
            } else {
                o2n_strlcpy(name, r == 29 ? "fp" : "sp", sizeof(name));
            }
            O2N_ERR("  [%s] %s %s %s %s %s %s", name, d[0], d[1], d[2], d[3], d[4], d[5]);
        }
        uint64_t p = ctx->pc.x & ~3ULL;
        if (o2n_gate_readable(p - 8, 20)) {
            const uint32_t *w = (const uint32_t *)(uintptr_t)(p - 8);
            O2N_ERR("  code at pc-8: %08x %08x [%08x] %08x %08x", w[0], w[1], w[2], w[3], w[4]);
        }
        /* Frame-pointer backtrace. */
        uint64_t fp = ctx->fp.x;
        for (int depth = 0; depth < 24 && fp && !(fp & 0xF); depth++) {
            if (!o2n_gate_readable(fp, 16)) {
                break;
            }
            const uint64_t *frame = (const uint64_t *)(uintptr_t)fp;
            char where[48];
            o2n_gate_describe(frame[1], where, sizeof(where));
            O2N_ERR("  #%-2d %s", depth, where);
            if (frame[0] <= fp) {
                break;
            }
            fp = frame[0];
        }
        /* What the registers point at in the lazy heap, 16 words each: a
           crash on a value read from an object shows the object as it is
           now. A chunk that is compressed is not mapped and is left out. */
        for (int r = 0; r < 29; r++) {
            uint64_t a = ctx->cpu_gprs[r].x;
            if ((a & 7) || !o2n_commit_inside(&g_o2n_commit, a) || !o2n_gate_readable(a, 128)) {
                continue;
            }
            const uint64_t *w = (const uint64_t *)(uintptr_t)a;
            for (int k = 0; k < 16; k += 4) {
                O2N_ERR("  [x%d+0x%02x] %016lx %016lx %016lx %016lx", r, k * 8,
                        (unsigned long)w[k], (unsigned long)w[k + 1], (unsigned long)w[k + 2],
                        (unsigned long)w[k + 3]);
            }
        }
        replay_loads(ctx);
        o2n_zram_log_recent(t_crash);
    }

    uint64_t parked = __atomic_load_n(&g_o2n_crash_parked, __ATOMIC_RELAXED);
    if (parked) {
        O2N_ERR("crash: %lu other thread fault(s) while this one was reported, held until the "
                "game stops", (unsigned long)parked);
    }

    if (tid == g_o2n_launcher_tid) {
        o2n_on_launcher_crash();
        svcBreak(BreakReason_Panic, 0, 0);
    }
    o2n_gate_stop(out_of_memory ? O2N_STOP_MEMORY : O2N_STOP_CRASH, ctx->error_desc, ctx->pc.x,
                  ctx->far.x, ctx->pc.x);
    svcExitThread();
}
