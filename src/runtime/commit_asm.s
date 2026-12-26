/*
 * Lazy memory: the exception entry and its self-test. See o2n/commit.h.
 *
 * For a user exception the kernel enters the process entry point, and
 * libnx's crt0 branches to __libnx_exception_entry with x0 = the exception
 * type and x1 = the kernel's frame (ThreadExceptionFrameA64: x0..x8 at 0x00,
 * lr 0x48, sp 0x50, pc 0x58, pstate 0x60, afsr0/afsr1, esr 0x6c, far 0x70).
 * The link wraps that symbol (-Wl,--wrap), so this entry runs first:
 *
 *  - a data abort with a translation fault inside the lazy heap maps the
 *    chunk (svcMapPhysicalMemory) and calls svcReturnFromException(0). The
 *    kernel then resumes the faulting instruction with x0..x8, lr, sp, pc
 *    and pstate from the frame and every other register as it was at the
 *    svcReturnFromException (mesosphere: CallReturnFromException64 saves
 *    x12..x29, the SVC entry x9..x11 and x18; SIMD/FP state is restored in
 *    full while in a user exception);
 *  - a translation fault in a chunk already marked mapped maps the chunk
 *    again (pages a reclaim unmapped) and resumes, waiting before later
 *    retries; a permission fault inside the heap (a reclaim's read-only
 *    moment) is retried the same way;
 *  - a translation fault in a chunk the runtime gave back from a GPU-only
 *    pool (o2n/giveback.h, g_o2n_gb) maps that chunk again, clears its bit
 *    and resumes: the game's CPU should never touch such a pool, but if it
 *    does it gets fresh zero pages instead of a crash. Out of memory, it
 *    waits for a reclaim pass as the lazy heap does. While reclaims give
 *    back the game's own memory too (g_o2n_gb.own), a permission fault in
 *    that range (a reclaim's read-only moment) and a translation fault in a
 *    chunk whose bit is clear (mapped again by another thread meanwhile)
 *    are retried like the lazy heap's repeats;
 *  - a data abort at o2n_safe_all_zero's or o2n_safe_copy's load resumes at
 *    its fix-up, which returns -1 (diagnostics and RAM compression read
 *    memory the game owns: a buffer in an IPC request is NotMapped until the
 *    reply, and so is a MapMemory source, kern_k_page_table_base.cpp);
 *  - anything else goes to libnx's entry (__real___libnx_exception_entry)
 *    with x0, x1, x9..x30 and sp as the kernel left them, so crash reports
 *    are unchanged.
 *
 * An ordinary SVC return clears x8..x17 (mesosphere SvcHandler64), so
 * x9..x17 are saved around the map. Only x0..x8 are used (the frame holds
 * them). The stack is the kernel's: 0x140 bytes in the process-local region
 * (this entry uses up to 0x80, libnx's 0x90).
 * The kernel lets one thread at a time into a user exception
 * (KProcess::EnterUserException waits), so the shared frame and stack are
 * safe. No locks and no logging: the faulting thread may hold any of the
 * runtime's locks.
 */

/* O2nZramOut (o2n/zram.h; offsets asserted there). */
#define ZO_RC    0x04
#define ZO_IDX   0x08
#define ZO_STACK 0x10
#define ZO_FRAME 0x20
#define ZO_SIZE  0xa0

#define F_LR  0x48
#define F_SP  0x50
#define F_PC  0x58
#define F_ESR 0x6c
#define F_FAR 0x70

#define C_BASE       0x00
#define C_LIMIT      0x08
#define C_BITMAP     0x10
#define C_SHIFT      0x18
#define C_ENABLED    0x1c
#define C_CHUNKS     0x20
#define C_FAULTS     0x28
#define C_REPEATS    0x30
#define C_FAIL_RC    0x38
#define C_FAIL_COUNT 0x3c
#define C_FAIL_ADDR  0x40
#define C_PC_OTHER   0x48
#define C_REP_FAR    0x50
#define C_REP_RUN    0x58
#define C_GAVE_UP    0x5c
#define C_PCS        0x60
#define C_OOM_WANT   0x860
#define C_OOM_GEN    0x864
#define C_OOM_WAITS  0x868
#define C_ZREC       0x870
#define C_OOM_EMPTY  0x878
#define C_OOM_LIVE   0x87c
#define C_OOM_RUN    0x880
#define C_OOM_EMPTY0 0x884
#define C_OOM_LEFT   0x888
#define OOM_TRIES    400             /* O2N_COMMIT_OOM_TRIES */
#define OOM_EMPTY    2               /* O2N_COMMIT_OOM_EMPTY */
#define OOM_MAX      4000            /* O2N_COMMIT_OOM_MAX */
#define OOM_VISIT    20              /* O2N_COMMIT_OOM_VISIT */
#define RC_NOMEM     0xd001          /* O2N_COMMIT_RC_NOMEM; RC_LIMIT is 0x10801 */
#define RC_AGAIN     0x3ff           /* O2N_COMMIT_RC_AGAIN */
#define REPEAT_FAST  8               /* resumed at once */
#define REPEAT_MAX   520             /* then 1 ms waits: about half a second */
#define PC_PROBES    4

/* O2nGiveback (o2n/giveback.h; offsets asserted there). */
#define GB_BASE   0x00
#define GB_SIZE   0x08
#define GB_BITS   0x10
#define GB_OUT    0x18
#define GB_TAKEN  0x30
#define GB_FAULTS 0x38
#define GB_OWN    0x40

    .macro load_state reg
    adrp    \reg, g_o2n_commit
    add     \reg, \reg, :lo12:g_o2n_commit
    .endm

    /* A map failed for want of memory: whether this thread waits once more
       (o2n/commit.h O2N_COMMIT_OOM_TRIES). To \out when the entry's waits are
       spent; to \leave after OOM_VISIT waits since the thread came in (counted
       at [sp + \visit]), so that other threads' faults get in. Else it counts
       the wait and asks for a reclaim pass; oom_wait must follow. x4 the
       state, w0 (the map's result) kept; clobbers x5..x7. */
    .macro oom_more visit, out, leave
    ldr     w5, [x4, #C_OOM_RUN]
    ldr     w6, [x4, #C_OOM_EMPTY]
    cbnz    w5, .Lmore_run\@
    str     w6, [x4, #C_OOM_EMPTY0] /* the first wait since a map went through */
.Lmore_run\@:
    cmp     w5, #OOM_MAX
    b.hs    \out
    cmp     w5, #OOM_TRIES
    b.lo    .Lmore_go\@
    dmb     ishld                   /* oom_live is not older than oom_empty here */
    ldr     w7, [x4, #C_OOM_LIVE]
    sub     w7, w6, w7              /* passes in a row that found nothing; under 0: one gave now */
    cmp     w7, #OOM_EMPTY
    b.lt    .Lmore_go\@
    ldr     w7, [x4, #C_OOM_EMPTY0]
    sub     w7, w6, w7              /* and those since the first wait */
    cmp     w7, #OOM_EMPTY
    b.hs    \out
.Lmore_go\@:
    ldr     x6, [sp, #\visit]
    cmp     x6, #OOM_VISIT
    b.lo    .Lmore_wait\@
    add     x5, x4, #C_OOM_LEFT
    atomic_inc x5
    b       \leave
.Lmore_wait\@:
    add     x6, x6, #1
    str     x6, [sp, #\visit]
    mov     w6, #1
    str     w6, [x4, #C_OOM_WANT]
    add     x5, x4, #C_OOM_WAITS
    atomic_inc x5
    .endm

    /* Wait up to 5 ms for memory: WaitForAddress on oom_gen while it holds
       its value now; with memory_wait_wake on, a reclaim that gives memory
       back raises it and wakes the thread (o2n/commit.h). A wait that ends
       so (success, or InvalidState: oom_gen moved before the wait) does not
       count in the run (oom_run) but in g_o2n_oom_woken: the thread may find
       the memory taken by another, and the run must still add up to 2 s
       before the crash path. Any other result counts, so the thread never
       loops without a wait. It first signals oom_want, which oom_more set,
       to wake the supervisor (boot.c supervise). x4 the state, loaded again
       at the end; clobbers x0..x3, x5..x7 and, across the SVCs, x8..x17. */
    .macro oom_wait
    dmb     ish                     /* oom_waits counted before oom_gen is read (o2n_commit_oom_freed) */
    /* oom_gen before the signal: the supervisor, woken on this core at a
       higher priority, may give memory back before this thread waits. One
       thread at a time is in here, so one word keeps it across the SVC. */
    ldr     w2, [x4, #C_OOM_GEN]
    adrp    x5, g_o2n_oom_gen_seen
    str     w2, [x5, :lo12:g_o2n_oom_gen_seen]
    add     x0, x4, #C_OOM_WANT
    mov     w1, #0                  /* SignalType_Signal */
    mov     w2, #0
    mov     w3, #1                  /* the supervisor (boot.c supervise sleeps on oom_want) */
    svc     #0x35                   /* SignalToAddress: x1..x17 lost */
    load_state x4
    add     x0, x4, #C_OOM_GEN
    mov     w1, #2                  /* ArbitrationType_WaitIfEqual */
    adrp    x5, g_o2n_oom_gen_seen
    ldr     w2, [x5, :lo12:g_o2n_oom_gen_seen]
    movz    x3, #0x4b40
    movk    x3, #0x4c, lsl #16      /* 5000000 ns */
    svc     #0x34                   /* WaitForAddress: clears x8..x17 */
    load_state x4
    cbz     w0, .Loom_woken\@
    mov     w6, #0xfa01             /* InvalidState */
    cmp     w0, w6
    b.eq    .Loom_woken\@
    ldr     w6, [x4, #C_OOM_RUN]
    add     w6, w6, #1
    str     w6, [x4, #C_OOM_RUN]
    b       .Loom_timed\@
.Loom_woken\@:
    adrp    x5, g_o2n_oom_woken
    add     x5, x5, :lo12:g_o2n_oom_woken
    atomic_inc x5
.Loom_timed\@:
    .endm

    /* *(u64 *)addr += 1, atomically. Clobbers x6, w7. */
    .macro atomic_inc addr
1:  ldxr    x6, [\addr]
    add     x6, x6, #1
    stxr    w7, x6, [\addr]
    cbnz    w7, 1b
    .endm

    /* svcMapPhysicalMemory(x0, x1) for lazy heap chunks; with the heap as
       code-memory aliases (o2n/heapalias.h, g_o2n_heap_delta set)
       o2n_heap_map_owned(x0, x1) instead, in C on the runtime's own stack
       through o2n_heap_map_tramp: the chunk's RAM compression word is taken
       first, so a chunk RAM compression took during the hold below (or
       during the waits for memory) is not shown over it (RC_AGAIN, nothing
       done: the fault comes again and reads the word). w0 the result; x2..x17 are lost, as across an SVC
       (which clears x8..x17); x18, x30, sp and the SIMD and FP state are
       kept. */
    .macro heap_map_svc
    /* gpu_map_first (o2n/gpumap.h): while a waiting GPU map's window is
       open, the thread sleeps 1 ms at a time (each counted) and maps once
       it has closed: no try of the out-of-memory waits is spent on it. The
       arguments wait on the stack (an SVC may change x1..x17). */
.Lhm_hold\@:
    adrp    x6, g_o2n_gpu_first
    ldr     x6, [x6, :lo12:g_o2n_gpu_first]
    cbz     x6, .Lhm_go\@
    mrs     x7, cntpct_el0
    cmp     x7, x6
    b.hs    .Lhm_go\@
    adrp    x5, g_o2n_gpu_first_held
    add     x5, x5, :lo12:g_o2n_gpu_first_held
    atomic_inc x5
    stp     x0, x1, [sp, #-16]!
    movz    x0, #0x4240
    movk    x0, #0xf, lsl #16       /* 1000000 ns */
    svc     #0x0B                   /* SleepThread */
    ldp     x0, x1, [sp], #16
    b       .Lhm_hold\@
.Lhm_go\@:
    adrp    x6, g_o2n_heap_delta
    ldr     x6, [x6, :lo12:g_o2n_heap_delta]
    cbnz    x6, .Lhm_c\@
    svc     #0x2C
    b       .Lhm_done\@
.Lhm_c\@:
    adrp    x6, o2n_hsave
    add     x6, x6, :lo12:o2n_hsave
    str     x30, [x6, #0x08]
    adrp    x7, o2n_heap_map_owned
    add     x7, x7, :lo12:o2n_heap_map_owned
    bl      o2n_heap_map_tramp
    adrp    x6, o2n_hsave
    add     x6, x6, :lo12:o2n_hsave
    ldr     x30, [x6, #0x08]
.Lhm_done\@:
    .endm

    .section .text.o2n_commit_entry, "ax", %progbits
    .global __wrap___libnx_exception_entry
    .type   __wrap___libnx_exception_entry, %function
    .balign 4
__wrap___libnx_exception_entry:
    cbz     x1, 90f
    ldr     w2, [x1, #F_ESR]
    lsr     w3, w2, #26
    cmp     w3, #0x24               /* data abort from EL0 */
    b.ne    90f
    ldr     x5, [x1, #F_PC]
    adr     x6, o2n_safe_copy_fix
    adr     x7, o2n_safe_copy_load
    cmp     x5, x7
    b.eq    1f
    adr     x6, o2n_safe_all_zero_fix
    adr     x7, o2n_safe_all_zero_load
    cmp     x5, x7
    b.ne    2f
1:  str     x6, [x1, #F_PC]         /* the kernel takes the frame's pc back */
    mov     w0, #0
    svc     #0x28                   /* ReturnFromException(0) */
    brk     #0
2:  adrp    x7, o2n_zram_out_back
    add     x7, x7, :lo12:o2n_zram_out_back
    cmp     x5, x7
    b.eq    85f                     /* a restore outside this entry is done */
    mrs     x5, tpidrro_el0
    ldrh    w5, [x5, #0x100]        /* the SDK's disable counter (o2n/pinfault.h) */
    cbnz    w5, 80f
    and     w3, w2, #0x3c           /* DFSC[5:2] == 0b0001: translation fault, any level */
    cmp     w3, #0x04
    b.eq    3f
    cmp     w3, #0x0c               /* 0b0011: permission fault, any level */
    b.ne    90f

    /* A permission fault inside the lazy heap: a reclaim (o2n_commit_reclaim)
       has the page read-only while it checks that it is all zero, which
       takes microseconds; then the page is writable again or unmapped (the
       retry then maps a fresh one). Retried like a repeat below, so a write
       to memory that stays read-only still reaches the crash path, about
       half a second later. */
    load_state x4
    ldr     w3, [x4, #C_ENABLED]
    cbz     w3, 90f
    ldr     x2, [x1, #F_FAR]
    ldr     x3, [x4, #C_BASE]
    ldr     x5, [x4, #C_LIMIT]
    sub     x6, x2, x3
    cmp     x6, x5
    b.hs    90f
    b       4f

3:  load_state x4
    ldr     w3, [x4, #C_ENABLED]
    cbz     w3, 90f
    ldr     x2, [x1, #F_FAR]
    ldr     x3, [x4, #C_BASE]
    ldr     x5, [x4, #C_LIMIT]
    sub     x6, x2, x3
    cmp     x6, x5
    b.hs    90f                     /* outside [base, base + limit) */
    ldr     w7, [x4, #C_SHIFT]
    lsr     x8, x6, x7              /* chunk index */

    /* Already marked mapped: another thread mapped it while this one waited
       to enter, or the kernel has the page unmapped for a moment: a cache
       attribute change maps the range invalid while it flushes
       (kern_k_page_table.cpp ChangePermissions with refresh; GPU blocks over
       CPU-uncached pools), and a buffer in an IPC request is NotMapped until
       the reply. Resume at once a few times, then wait (QueryMemory takes
       the page table lock such a change holds; then 1 ms) before each
       retry, and give up after about half a second for one address. */
    ldr     x5, [x4, #C_BITMAP]
    lsr     x6, x8, #6
    ldr     x5, [x5, x6, lsl #3]
    lsr     x5, x5, x8
    tbz     x5, #0, 10f

    /* RAM compression (o2n/zram.h): a chunk whose memory was given back for
       a compressed copy. Busy (being given back or brought back): retried
       like a repeat. Else o2n_zram_fault brings it back, in C on the
       runtime's own stack (one thread at a time is in here, so one stack and
       one save area do), with x9..x18, x30 and every SIMD register saved:
       the kernel resumes those as they are at ReturnFromException, and the
       crash path takes x30 as the kernel left it. */
    ldr     x5, [x4, #C_ZREC]
    cbz     x5, 12f
    ldr     w6, [x5, x8, lsl #2]
    cbz     w6, 12f
    /* Outside the entry, where other threads' restores run beside it
       (o2n/zram.h O2nZramOut): the frame is kept in a free slot, and the
       thread resumes in o2n_zram_out on the slot's stack. One thread at a
       time is in here, so taking a slot needs no exclusive access. A chunk on
       probation is shown again in here: that takes no longer. */
    cmn     w6, #2                  /* O2N_ZREC_PROBE */
    b.eq    14f
    adrp    x5, g_o2n_zout_n
    ldr     w7, [x5, :lo12:g_o2n_zout_n]
    adrp    x5, g_o2n_zout
    add     x5, x5, :lo12:g_o2n_zout
13: cbz     w7, 14f                 /* off, or no slot is free: in here */
    ldar    w3, [x5]
    cbz     w3, 15f
    add     x5, x5, #ZO_SIZE
    sub     w7, w7, #1
    b       13b
15: mov     w3, #1
    str     w3, [x5]
    str     x8, [x5, #ZO_IDX]
    .irp o, 0x00,0x10,0x20,0x30,0x40,0x50,0x60
    ldp     x2, x3, [x1, #\o]
    stp     x2, x3, [x5, #(ZO_FRAME + \o)]
    .endr
    ldr     x2, [x1, #0x70]
    str     x2, [x5, #(ZO_FRAME + 0x70)]
    str     x5, [x1, #0x00]         /* x0 */
    ldr     x2, [x5, #ZO_STACK]
    str     x2, [x1, #F_SP]
    adrp    x2, o2n_zram_out
    add     x2, x2, :lo12:o2n_zram_out
    str     x2, [x1, #F_PC]
    mov     w0, #0
    svc     #0x28                   /* ReturnFromException(0): to o2n_zram_out */
    brk     #0
14: cmn     w6, #1
    b.eq    4f
    adrp    x5, o2n_zsave
    add     x5, x5, :lo12:o2n_zsave
    stp     x0, x1, [x5, #0x00]
    stp     x9, x10, [x5, #0x10]
    stp     x11, x12, [x5, #0x20]
    stp     x13, x14, [x5, #0x30]
    stp     x15, x16, [x5, #0x40]
    stp     x17, x18, [x5, #0x50]
    mov     x6, sp
    mrs     x7, fpsr
    stp     x6, x7, [x5, #0x60]
    mrs     x7, fpcr
    stp     x7, x30, [x5, #0x70]
    add     x6, x5, #0x80
    stp     q0, q1, [x6, #0x000]
    stp     q2, q3, [x6, #0x020]
    stp     q4, q5, [x6, #0x040]
    stp     q6, q7, [x6, #0x060]
    stp     q8, q9, [x6, #0x080]
    stp     q10, q11, [x6, #0x0a0]
    stp     q12, q13, [x6, #0x0c0]
    stp     q14, q15, [x6, #0x0e0]
    stp     q16, q17, [x6, #0x100]
    stp     q18, q19, [x6, #0x120]
    stp     q20, q21, [x6, #0x140]
    stp     q22, q23, [x6, #0x160]
    stp     q24, q25, [x6, #0x180]
    stp     q26, q27, [x6, #0x1a0]
    stp     q28, q29, [x6, #0x1c0]
    stp     q30, q31, [x6, #0x1e0]
    adrp    x6, g_o2n_zstack_top
    ldr     x6, [x6, :lo12:g_o2n_zstack_top]
    mov     sp, x6
    mov     x0, x8
    bl      o2n_zram_fault
    mov     w8, w0
    adrp    x5, o2n_zsave
    add     x5, x5, :lo12:o2n_zsave
    add     x6, x5, #0x80
    ldp     q0, q1, [x6, #0x000]
    ldp     q2, q3, [x6, #0x020]
    ldp     q4, q5, [x6, #0x040]
    ldp     q6, q7, [x6, #0x060]
    ldp     q8, q9, [x6, #0x080]
    ldp     q10, q11, [x6, #0x0a0]
    ldp     q12, q13, [x6, #0x0c0]
    ldp     q14, q15, [x6, #0x0e0]
    ldp     q16, q17, [x6, #0x100]
    ldp     q18, q19, [x6, #0x120]
    ldp     q20, q21, [x6, #0x140]
    ldp     q22, q23, [x6, #0x160]
    ldp     q24, q25, [x6, #0x180]
    ldp     q26, q27, [x6, #0x1a0]
    ldp     q28, q29, [x6, #0x1c0]
    ldp     q30, q31, [x6, #0x1e0]
    ldp     x6, x7, [x5, #0x60]
    mov     sp, x6
    msr     fpsr, x7
    ldp     x7, x30, [x5, #0x70]
    msr     fpcr, x7
    ldp     x9, x10, [x5, #0x10]
    ldp     x11, x12, [x5, #0x20]
    ldp     x13, x14, [x5, #0x30]
    ldp     x15, x16, [x5, #0x40]
    ldp     x17, x18, [x5, #0x50]
    ldp     x0, x1, [x5, #0x00]
    cbz     w8, 7f                  /* back, or changed meanwhile: resume */
    cmp     w8, #1
    b.ne    90f                     /* could not be brought back: the crash path */
    ldr     x2, [x1, #F_FAR]
    load_state x4
    b       4f                      /* someone else has the game paused: retried later */
12:

    /* Marked mapped, but a reclaim may have unmapped pages in it (a hole):
       MapPhysicalMemory maps only the unmapped pages of the chunk and does
       nothing when there are none (kern_k_page_table_base.cpp counts every
       block that is not free as mapped); o2n_heap_map shows only the parts
       of an aliased chunk that are not shown. Its result is not checked: if the
       page stays unmapped the retries below end in the crash path. */
    lsl     x6, x8, x7
    add     x6, x3, x6              /* chunk address */
    mov     x5, #1
    lsl     x5, x5, x7              /* chunk size */
    sub     sp, sp, #0x80           /* x0 (the exception type, for the crash path), x1, x2,
                                       x9..x17, the chunk, its size, waits of this visit */
    stp     x0, x1, [sp, #0x00]
    stp     x2, x9, [sp, #0x10]
    stp     x10, x11, [sp, #0x20]
    stp     x12, x13, [sp, #0x30]
    stp     x14, x15, [sp, #0x40]
    stp     x16, x17, [sp, #0x50]
    stp     x6, x5, [sp, #0x60]
    str     xzr, [sp, #0x70]        /* waits of this visit */
17: ldp     x0, x1, [sp, #0x60]
    heap_map_svc                    /* MapPhysicalMemory(chunk, size), or the alias */
    load_state x4
    cbnz    w0, 38f
    str     wzr, [x4, #C_OOM_RUN]
    b       19f
    /* Out of memory (as at 30 below; a page given back by a reclaim and
       written again lands here): ask for a reclaim pass, wait up to 5 ms
       (oom_wait) and map again, for as long as oom_more says. Then record
       it and go to the crash path at once (the repeats below would wait
       again for every retry). */
38: mov     w6, #0x0801
    movk    w6, #0x1, lsl #16       /* RC_LIMIT */
    cmp     w0, w6
    b.eq    18f
    mov     w6, #RC_NOMEM
    cmp     w0, w6
    b.ne    19f
18: oom_more 0x70, 34f, 39f
    oom_wait
    b       17b
39: mov     w6, #2                  /* restored below, then resumed: the fault comes again */
    b       36f
34: ldr     w6, [x4, #C_FAIL_RC]
    cbnz    w6, 35f
    str     w0, [x4, #C_FAIL_RC]
    ldr     x6, [sp, #0x60]
    str     x6, [x4, #C_FAIL_ADDR]
35: ldr     w6, [x4, #C_FAIL_COUNT]
    add     w6, w6, #1
    str     w6, [x4, #C_FAIL_COUNT]
    mov     w6, #1                  /* restored below, then to the crash path */
    b       36f
19: mov     w6, #0
36: ldp     x0, x1, [sp, #0x00]     /* the SVC return cleared x8..x17 */
    ldp     x2, x9, [sp, #0x10]
    ldp     x10, x11, [sp, #0x20]
    ldp     x12, x13, [sp, #0x30]
    ldp     x14, x15, [sp, #0x40]
    ldp     x16, x17, [sp, #0x50]
    add     sp, sp, #0x80
    cmp     w6, #1
    b.eq    90f
    b.hi    7f
    load_state x4

4:  ldr     x5, [x4, #C_REP_FAR]
    cmp     x5, x2
    b.eq    5f
    str     x2, [x4, #C_REP_FAR]
    str     wzr, [x4, #C_REP_RUN]
5:  ldr     w5, [x4, #C_REP_RUN]
    add     w5, w5, #1
    str     w5, [x4, #C_REP_RUN]
    cmp     w5, #REPEAT_MAX
    b.hi    6f
    mov     w8, w5
    add     x5, x4, #C_REPEATS
    atomic_inc x5
    cmp     w8, #REPEAT_FAST
    b.ls    7f
    sub     sp, sp, #0x80           /* x9..x17 (an SVC return clears x8..x17), MemoryInfo */
    stp     x9, x10, [sp, #0x00]
    stp     x11, x12, [sp, #0x10]
    stp     x13, x14, [sp, #0x20]
    stp     x15, x16, [sp, #0x30]
    str     x17, [sp, #0x40]
    add     x0, sp, #0x50           /* MemoryInfo (0x28 bytes); x2 = the address */
    svc     #0x06                   /* QueryMemory: waits for the page table lock */
    movz    x0, #0x4240
    movk    x0, #0xf, lsl #16       /* 1000000 ns */
    svc     #0x0B                   /* SleepThread */
    ldp     x9, x10, [sp, #0x00]
    ldp     x11, x12, [sp, #0x10]
    ldp     x13, x14, [sp, #0x20]
    ldp     x15, x16, [sp, #0x30]
    ldr     x17, [sp, #0x40]
    add     sp, sp, #0x80
7:  mov     w0, #0
    svc     #0x28                   /* ReturnFromException(0): resume */
    brk     #0
6:  ldr     w5, [x4, #C_GAVE_UP]
    add     w5, w5, #1
    str     w5, [x4, #C_GAVE_UP]
    b       99f                     /* given up (the give-back path below retries here too) */

10: lsl     x6, x8, x7
    add     x2, x3, x6              /* chunk address */
    mov     x3, #1
    lsl     x3, x3, x7              /* chunk size */
    stp     x0, x1, [sp, #-0x70]!
    stp     x16, x17, [sp, #0x10]
    stp     x2, x8, [sp, #0x20]
    stp     x9, x10, [sp, #0x30]
    stp     x11, x12, [sp, #0x40]
    stp     x13, x14, [sp, #0x50]
    stp     x15, xzr, [sp, #0x60]   /* 0x68: waits of this visit */
    mov     x0, x2
    mov     x1, x3
16:
    heap_map_svc                    /* MapPhysicalMemory(chunk, size), or the alias */
    ldp     x9, x10, [sp, #0x30]    /* the SVC return cleared x8..x17 */
    ldp     x11, x12, [sp, #0x40]
    ldp     x13, x14, [sp, #0x50]
    ldr     x15, [sp, #0x60]
    ldp     x2, x8, [sp, #0x20]
    load_state x4
    cbnz    w0, 30f
    str     wzr, [x4, #C_OOM_RUN]

    /* Mark it: bitmap[idx / 64] |= 1 << (idx % 64). */
    ldr     x5, [x4, #C_BITMAP]
    lsr     x6, x8, #6
    add     x5, x5, x6, lsl #3
    and     x6, x8, #63
    mov     x3, #1
    lsl     x3, x3, x6
11: ldaxr   x6, [x5]
    orr     x7, x6, x3
    stlxr   w1, x7, [x5]
    cbnz    w1, 11b
    tst     x6, x3
    b.ne    20f                     /* set meanwhile by o2n_commit_range */
    add     x5, x4, #C_CHUNKS
    atomic_inc x5
    add     x5, x4, #C_FAULTS
    atomic_inc x5

    /* Count the faulting pc and lr pair: a small open-addressed table of
       32-byte entries {pc, count, lr, seen} (diagnostics). x0 is restored
       from the stack below. */
    ldr     x1, [sp, #8]            /* the frame */
    ldr     x2, [x1, #F_PC]
    ldr     x0, [x1, #F_LR]
    /* An lr that is no return address counts as 0: a leaf copy routine
       may keep data in x30, which would spread its faults over thousands of
       pairs and fill the table. */
    tst     x0, #3
    csel    x0, xzr, x0, ne
    ldr     x3, [x4, #C_BASE]
    ldr     x7, [x4, #C_LIMIT]
    sub     x3, x0, x3
    cmp     x3, x7
    csel    x0, xzr, x0, lo
    eor     x3, x2, x0
    ubfx    x3, x3, #2, #6
    mov     w8, #PC_PROBES
12: add     x5, x4, #C_PCS
    add     x5, x5, x3, lsl #5
    ldr     x7, [x5]
    cbz     x7, 13f
    cmp     x7, x2
    b.ne    15f
    ldr     x7, [x5, #16]
    cmp     x7, x0
    b.eq    14f
15: add     x3, x3, #1
    and     x3, x3, #63
    subs    w8, w8, #1
    b.ne    12b
    add     x5, x4, #C_PC_OTHER
    atomic_inc x5
    b       20f
13: str     x0, [x5, #16]           /* lr first: a pair is matched by its pc */
    str     x2, [x5]
14: add     x5, x5, #8
    atomic_inc x5

20: str     xzr, [x4, #C_REP_FAR]
    ldp     x16, x17, [sp, #0x10]
    ldp     x0, x1, [sp], #0x70
    mov     w0, #0
    svc     #0x28                   /* ReturnFromException(0): resume */
    brk     #0

    /* The map failed (w0). Out of memory (LimitReached or OutOfMemory, see
       o2n_commit_rc_waits): ask the supervisor for a reclaim pass
       (oom_want), wait up to 5 ms (oom_wait) and try again, for as long as
       oom_more says (2 s at least, 20 s at most). Other faulting threads
       wait to enter meanwhile, so after OOM_VISIT waits this one resumes
       with nothing mapped, and its fault comes again behind one of theirs
       (the kernel lets the one of the highest priority in). When the waits
       are spent, or for any other result, record it and let the crash path
       report it. */
30: cmp     w0, #RC_AGAIN
    b.ne    37f
    /* RAM compression has the chunk now (o2n_commit_map_owned): it was
       mapped and marked by another thread meanwhile and then taken. Not
       marked here; resumed as a repeat (by the fault's address, as every
       repeat), so the fault comes again and reads the chunk's state. */
    ldp     x16, x17, [sp, #0x10]
    ldp     x0, x1, [sp], #0x70
    ldr     x2, [x1, #F_FAR]
    b       4b
37: mov     w6, #0x0801
    movk    w6, #0x1, lsl #16       /* RC_LIMIT */
    cmp     w0, w6
    b.eq    32f
    mov     w6, #RC_NOMEM
    cmp     w0, w6
    b.ne    33f
32: oom_more 0x68, 33f, 20b         /* 20: resumed */
    oom_wait
    ldp     x2, x8, [sp, #0x20]
    ldr     w7, [x4, #C_SHIFT]
    mov     x1, #1
    lsl     x1, x1, x7              /* chunk size */
    mov     x0, x2
    b       16b
33: ldr     w6, [x4, #C_FAIL_RC]
    cbnz    w6, 31f
    str     w0, [x4, #C_FAIL_RC]
    str     x2, [x4, #C_FAIL_ADDR]
31: ldr     w6, [x4, #C_FAIL_COUNT]
    add     w6, w6, #1
    str     w6, [x4, #C_FAIL_COUNT]
    ldp     x16, x17, [sp, #0x10]
    ldp     x0, x1, [sp], #0x70

    /* Not lazy memory's. A fault in the range the give-back covers
       (o2n/giveback.h): a translation fault in a chunk given back maps it
       again (64 KiB), clears its bit and resumes; out of memory, it asks for
       a reclaim pass and waits up to 5 ms between maps, as a new chunk does.
       A translation fault in a chunk whose bit is clear (another thread, the
       graphics service or the gate mapped it while this one waited to enter)
       and, with `own` set, a permission fault there go to the repeats above
       (x4 the lazy state, x2 the address), which resume until the access
       goes through and give up to the crash path after about half a second.
       Anything else goes to the crash path, with x0, x1, x9..x30 and sp as
       the kernel left them. */
90: cbz     x1, 99f
    ldr     w2, [x1, #F_ESR]
    lsr     w3, w2, #26
    cmp     w3, #0x24               /* data abort from EL0 */
    b.ne    99f
    and     w3, w2, #0x3c           /* DFSC[5:2]: 0b0001 translation, 0b0011 permission */
    adrp    x4, g_o2n_gb
    add     x4, x4, :lo12:g_o2n_gb
    ldr     x5, [x4, #GB_BITS]
    cbz     x5, 99f
    ldr     x2, [x1, #F_FAR]
    ldr     x6, [x4, #GB_BASE]
    ldr     x7, [x4, #GB_SIZE]
    sub     x6, x2, x6
    cmp     x6, x7
    b.hs    99f
    lsr     x8, x6, #16             /* chunk index (O2N_GB_SHIFT) */
    cmp     w3, #0x04
    b.eq    91f
    cmp     w3, #0x0c
    b.ne    99f
    ldr     w6, [x4, #GB_OWN]       /* a permission fault: a reclaim's read-only moment */
    cbz     w6, 99f
    load_state x4
    b       4b
91: lsr     x6, x8, #6
    ldr     x6, [x5, x6, lsl #3]
    lsr     x6, x6, x8
    tbnz    x6, #0, 92f
    load_state x4                   /* bit clear: mapped again meanwhile, or a fault of its own */
    str     wzr, [x4, #C_OOM_RUN]   /* a wait for this chunk is over */
    b       4b
92: and     x2, x2, #0xffffffffffff0000
    sub     sp, sp, #0x70           /* x0, x1, x9..x17, the chunk index, the chunk, waits */
    stp     x0, x1, [sp, #0x00]
    stp     x9, x10, [sp, #0x10]
    stp     x11, x12, [sp, #0x20]
    stp     x13, x14, [sp, #0x30]
    stp     x15, x16, [sp, #0x40]
    stp     x17, x8, [sp, #0x50]
    stp     x2, xzr, [sp, #0x60]    /* 0x68: waits of this visit */
93: ldr     x0, [sp, #0x60]
    mov     x1, #0x10000
    svc     #0x2C                   /* MapPhysicalMemory(chunk, 64 KiB): clears x8..x17 */
    load_state x4
    cbnz    w0, 89f
    str     wzr, [x4, #C_OOM_RUN]
    b       95f
89: mov     w6, #0x0801
    movk    w6, #0x1, lsl #16       /* RC_LIMIT */
    cmp     w0, w6
    b.eq    94f
    mov     w6, #RC_NOMEM
    cmp     w0, w6
    b.ne    95f
94: oom_more 0x68, 95f, 88f
    oom_wait
    b       93b
88: mov     w0, #-1                 /* resumed below with nothing mapped */
95: cbz     w0, .Lsf_ok
    cmn     w0, #1                  /* retry is not a map failure */
    b.eq    .Lsf_ok
    adrp    x4, sf_fault_record
    add     x4, x4, :lo12:sf_fault_record
    ldp     x5, x6, [sp, #0x60]
    stp     x5, x6, [x4]
    str     w0, [x4, #16]
.Lsf_ok:
    mov     w6, w0
    ldp     x9, x10, [sp, #0x10]    /* the SVC return cleared x8..x17 */
    ldp     x11, x12, [sp, #0x20]
    ldp     x13, x14, [sp, #0x30]
    ldp     x15, x16, [sp, #0x40]
    ldp     x17, x8, [sp, #0x50]
    ldp     x0, x1, [sp, #0x00]
    add     sp, sp, #0x70
    cmn     w6, #1
    b.eq    43f
    cbnz    w6, 99f
    adrp    x4, g_o2n_gb
    add     x4, x4, :lo12:g_o2n_gb
    ldr     x5, [x4, #GB_BITS]
    lsr     x6, x8, #6
    add     x5, x5, x6, lsl #3
    and     x6, x8, #63
    mov     x3, #1
    lsl     x3, x3, x6
41: ldaxr   x6, [x5]                /* bits[idx / 64] &= ~(1 << (idx % 64)) */
    bic     x7, x6, x3
    stlxr   w2, x7, [x5]
    cbnz    w2, 41b
    tst     x6, x3
    b.eq    43f                     /* cleared meanwhile: counted there */
    add     x5, x4, #GB_OUT
42: ldxr    x6, [x5]
    mov     x7, #0x10000
    cmp     x6, x7
    csel    x7, x7, x6, hs
    sub     x6, x6, x7
    stxr    w2, x6, [x5]
    cbnz    w2, 42b
    add     x5, x4, #GB_TAKEN
44: ldxr    x6, [x5]
    add     x6, x6, #0x10000
    stxr    w2, x6, [x5]
    cbnz    w2, 44b
    add     x5, x4, #GB_FAULTS
    atomic_inc x5
43: mov     w0, #0
    svc     #0x28                   /* ReturnFromException(0): resume */
    brk     #0

    /* A data abort taken inside an SDK critical section (the TLS disable
       counter set): the kernel has pinned the thread, which may call no SVC
       but ReturnFromException (o2n/pinfault.h). o2n_pinned_fault hands a
       lazy heap fault to a helper thread and spins until it is done: 0
       resumes, else the crash path with x0, x1 and x30 as the kernel left
       them. */
80: adrp    x6, o2n_hsave
    add     x6, x6, :lo12:o2n_hsave
    str     x0, [x6, #0x280]
    str     x1, [x6, #0x288]
    str     x30, [x6, #0x08]
    mov     x0, x1                  /* the frame */
    mov     w1, w2                  /* esr */
    adrp    x7, o2n_pinned_fault
    add     x7, x7, :lo12:o2n_pinned_fault
    bl      o2n_heap_map_tramp
    adrp    x6, o2n_hsave
    add     x6, x6, :lo12:o2n_hsave
    ldr     x30, [x6, #0x08]
    mov     w8, w0
    ldr     x0, [x6, #0x280]
    ldr     x1, [x6, #0x288]
    cbnz    w8, 99f
    mov     w0, #0
    svc     #0x28                   /* ReturnFromException(0): allowed while pinned */
    brk     #0

    /* o2n_zram_out is done: x0 of the frame is its slot. The thread gets the
       frame of its own fault back and touches the chunk again; a chunk that
       could not be brought back goes to the crash path with that frame. */
85: ldr     x5, [x1, #0x00]
    .irp o, 0x00,0x10,0x20,0x30,0x40,0x50,0x60
    ldp     x2, x3, [x5, #(ZO_FRAME + \o)]
    stp     x2, x3, [x1, #\o]
    .endr
    ldr     x2, [x5, #(ZO_FRAME + 0x70)]
    str     x2, [x1, #0x70]
    ldr     x30, [x5, #(ZO_FRAME + F_LR)]
    ldr     w8, [x5, #ZO_RC]
    stlr    wzr, [x5]               /* the slot is free */
    cbnz    w8, 99f
    mov     w0, #0
    svc     #0x28                   /* ReturnFromException(0): resume */
    brk     #0

    /* The crash path. libnx's entry leaves the user exception
       (svcReturnFromException) before its handler runs, and the handler
       runs on one exception stack with one register dump for every thread,
       so a second thread faulting meanwhile would write over the first
       one's report. The first thread to get here owns the report
       (g_o2n_crash_owner = its TLS pointer, which is per thread) and goes on
       to libnx's entry. If it faults again in its handler it goes on too.
       Any other thread is counted (g_o2n_crash_parked) and resumed in a
       sleep loop on its own stack, which also leaves the user exception, so
       faults of other threads (lazy memory) are still served while the
       report is written. */
99: cbz     x1, 96f                 /* no frame: libnx aborts at once */
    adrp    x2, g_o2n_crash_owner
    add     x2, x2, :lo12:g_o2n_crash_owner
    mrs     x3, tpidrro_el0
98: ldaxr   x4, [x2]
    cbz     x4, 97f
    clrex
    cmp     x4, x3
    b.eq    96f                     /* the reporting thread itself */
    ldr     x7, [x1, #F_PC]
    adr     x8, o2n_crash_park_pinned
    sub     x7, x7, x8
    cmp     x7, #4
    b.ls    95f                     /* its unpin was refused: it was not pinned, so it may sleep */
    ldrh    w8, [x3, #0x100]        /* the SDK's disable counter (o2n/pinfault.h) */
    adrp    x5, g_o2n_crash_parked
    add     x5, x5, :lo12:g_o2n_crash_parked
    atomic_inc x5
    adr     x6, o2n_crash_park_pinned
    cbnz    w8, 94f
95: adr     x6, o2n_crash_park
94: str     x6, [x1, #F_PC]         /* the kernel takes the frame's pc back */
    mov     w0, #0
    svc     #0x28                   /* ReturnFromException(0): to the park */
    brk     #0
97: stxr    w5, x3, [x2]
    cbnz    w5, 98b
96: b       __real___libnx_exception_entry
    .size   __wrap___libnx_exception_entry, . - __wrap___libnx_exception_entry

    /* A restore outside the exception entry: x0 the slot, sp its stack. Every
       register the C code may change is kept here, x0..x8, x30, sp and pstate
       in the slot's frame. No register is free to jump back to the game with
       all of them restored, so the thread reads address 0, which is never
       mapped, and the entry above puts the frame back (label 85). */
    .global o2n_zram_out
    .type   o2n_zram_out, %function
    .balign 4
o2n_zram_out:
    sub     sp, sp, #0x270
    stp     x9, x10, [sp, #0x00]
    stp     x11, x12, [sp, #0x10]
    stp     x13, x14, [sp, #0x20]
    stp     x15, x16, [sp, #0x30]
    stp     x17, x18, [sp, #0x40]
    mrs     x9, fpsr
    mrs     x10, fpcr
    stp     x9, x10, [sp, #0x50]
    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    str     q\n, [sp, #(0x60 + \n * 16)]
    .endr
    str     x0, [sp, #0x260]
    bl      o2n_zram_outside
    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    ldr     q\n, [sp, #(0x60 + \n * 16)]
    .endr
    ldp     x9, x10, [sp, #0x50]
    msr     fpsr, x9
    msr     fpcr, x10
    ldp     x9, x10, [sp, #0x00]
    ldp     x11, x12, [sp, #0x10]
    ldp     x13, x14, [sp, #0x20]
    ldp     x15, x16, [sp, #0x30]
    ldp     x17, x18, [sp, #0x40]
    ldr     x0, [sp, #0x260]
    mov     x1, #0
    .global o2n_zram_out_back
o2n_zram_out_back:
    ldr     w1, [x1]
    brk     #0
    .size   o2n_zram_out, . - o2n_zram_out

    /* A thread that faulted inside an SDK critical section may be pinned:
       the kernel then allows it no SleepThread, and runs no other thread of
       the process on its core, the reporting thread's included. It unpins
       itself first (SynchronizePreemptionState, allowed only while pinned).
       If it was not pinned, the kernel refuses the call, and the entry above
       sends it on to the plain park. */
    .global o2n_crash_park_pinned
    .type   o2n_crash_park_pinned, %function
    .balign 4
o2n_crash_park_pinned:
    svc     #0x36                   /* SynchronizePreemptionState */
    b       o2n_crash_park
    .size   o2n_crash_park_pinned, . - o2n_crash_park_pinned

    /* A thread that faulted while another one's crash is reported sleeps
       here for good: the report ends the game. No stack is used. */
    .global o2n_crash_park
    .type   o2n_crash_park, %function
    .balign 4
o2n_crash_park:
    mov     x0, #-1
    lsr     x0, x0, #1              /* INT64_MAX ns */
    svc     #0x0b                   /* SleepThread */
    b       o2n_crash_park
    .size   o2n_crash_park, . - o2n_crash_park

    /* The C function at x7 with x0, x1 (o2n_heap_map for heap_map_svc,
       o2n_pinned_fault for 80 above): x9..x18, the SIMD and FP state and sp
       saved around the call, which runs on the runtime's stack (as
       o2n_zram_fault does); x2..x8 are lost. One thread at a time is in the
       entry, so one save area does. Returns with w0 the result and x30 as
       the bl left it (the caller takes the game's back from o2n_hsave). */
    .type   o2n_heap_map_tramp, %function
    .balign 4
o2n_heap_map_tramp:
    adrp    x5, o2n_hsave
    add     x5, x5, :lo12:o2n_hsave
    str     x30, [x5, #0x00]
    stp     x9, x10, [x5, #0x10]
    stp     x11, x12, [x5, #0x20]
    stp     x13, x14, [x5, #0x30]
    stp     x15, x16, [x5, #0x40]
    stp     x17, x18, [x5, #0x50]
    mov     x6, sp
    mrs     x8, fpsr                /* x7 holds the function */
    stp     x6, x8, [x5, #0x60]
    mrs     x8, fpcr
    str     x8, [x5, #0x70]
    add     x6, x5, #0x80
    stp     q0, q1, [x6, #0x000]
    stp     q2, q3, [x6, #0x020]
    stp     q4, q5, [x6, #0x040]
    stp     q6, q7, [x6, #0x060]
    stp     q8, q9, [x6, #0x080]
    stp     q10, q11, [x6, #0x0a0]
    stp     q12, q13, [x6, #0x0c0]
    stp     q14, q15, [x6, #0x0e0]
    stp     q16, q17, [x6, #0x100]
    stp     q18, q19, [x6, #0x120]
    stp     q20, q21, [x6, #0x140]
    stp     q22, q23, [x6, #0x160]
    stp     q24, q25, [x6, #0x180]
    stp     q26, q27, [x6, #0x1a0]
    stp     q28, q29, [x6, #0x1c0]
    stp     q30, q31, [x6, #0x1e0]
    adrp    x6, g_o2n_zstack_top
    ldr     x6, [x6, :lo12:g_o2n_zstack_top]
    mov     sp, x6
    blr     x7
    mov     w8, w0
    adrp    x5, o2n_hsave
    add     x5, x5, :lo12:o2n_hsave
    add     x6, x5, #0x80
    ldp     q0, q1, [x6, #0x000]
    ldp     q2, q3, [x6, #0x020]
    ldp     q4, q5, [x6, #0x040]
    ldp     q6, q7, [x6, #0x060]
    ldp     q8, q9, [x6, #0x080]
    ldp     q10, q11, [x6, #0x0a0]
    ldp     q12, q13, [x6, #0x0c0]
    ldp     q14, q15, [x6, #0x0e0]
    ldp     q16, q17, [x6, #0x100]
    ldp     q18, q19, [x6, #0x120]
    ldp     q20, q21, [x6, #0x140]
    ldp     q22, q23, [x6, #0x160]
    ldp     q24, q25, [x6, #0x180]
    ldp     q26, q27, [x6, #0x1a0]
    ldp     q28, q29, [x6, #0x1c0]
    ldp     q30, q31, [x6, #0x1e0]
    ldp     x6, x7, [x5, #0x60]
    mov     sp, x6
    msr     fpsr, x7
    ldr     x7, [x5, #0x70]
    msr     fpcr, x7
    ldp     x9, x10, [x5, #0x10]
    ldp     x11, x12, [x5, #0x20]
    ldp     x13, x14, [x5, #0x30]
    ldp     x15, x16, [x5, #0x40]
    ldp     x17, x18, [x5, #0x50]
    ldr     x30, [x5, #0x00]
    mov     w0, w8
    ret
    .size   o2n_heap_map_tramp, . - o2n_heap_map_tramp

    /* int o2n_safe_all_zero(const void *p, size_t n): 1 if the n bytes at p
       (8-byte aligned, n a multiple of 8) are all zero, 0 if not, -1 if a
       read faulted (the entry above resumes at the fix-up). */
    .global o2n_safe_all_zero
    .type   o2n_safe_all_zero, %function
    .balign 4
o2n_safe_all_zero:
    add     x2, x0, x1
1:  cmp     x0, x2
    b.hs    3f
o2n_safe_all_zero_load:
    ldr     x3, [x0], #8
    cbz     x3, 1b
    mov     w0, #0
    ret
3:  mov     w0, #1
    ret
o2n_safe_all_zero_fix:
    mov     w0, #-1
    ret
    .size   o2n_safe_all_zero, . - o2n_safe_all_zero

    /* int o2n_safe_copy(void *dst, const void *src, size_t n): copies n bytes
       (n a multiple of 16): 0, or -1 if a read faulted (the entry above
       resumes at the fix-up). */
    .global o2n_safe_copy
    .type   o2n_safe_copy, %function
    .balign 4
o2n_safe_copy:
    add     x2, x1, x2
1:  cmp     x1, x2
    b.hs    3f
o2n_safe_copy_load:
    ldp     x3, x4, [x1], #16
    stp     x3, x4, [x0], #16
    b       1b
3:  mov     w0, #0
    ret
o2n_safe_copy_fix:
    mov     w0, #-1
    ret
    .size   o2n_safe_copy, . - o2n_safe_copy

/* uint32_t o2n_commit_svc_map(uint64_t addr, uint64_t size) and the unmap:
   raw SVCs, safe on game threads. */
    .section .text.o2n_commit_svc, "ax", %progbits
    .global o2n_commit_svc_map
    .type   o2n_commit_svc_map, %function
    .balign 4
o2n_commit_svc_map:
    svc     #0x2C
    ret
    .size   o2n_commit_svc_map, . - o2n_commit_svc_map

    .global o2n_commit_svc_unmap
    .type   o2n_commit_svc_unmap, %function
    .balign 4
o2n_commit_svc_unmap:
    svc     #0x2D
    ret
    .size   o2n_commit_svc_unmap, . - o2n_commit_svc_unmap

/*
 * void o2n_commit_test_regs(uint64_t addr): the boot self-test of resuming.
 * Loads known values into x1..x30 (not x18), v0..v31 and NZCV, stores to
 * addr (unmapped: the entry above must map it and resume), then dumps them
 * at addr: x0 at +0, x_n at +8n, NZCV at +0x100, q_n at +0x200 + 16n.
 */
    .section .text.o2n_commit_test_regs, "ax", %progbits
    .global o2n_commit_test_regs
    .type   o2n_commit_test_regs, %function
    .balign 4
o2n_commit_test_regs:
    stp     x29, x30, [sp, #-0xa0]!
    stp     x19, x20, [sp, #0x10]
    stp     x21, x22, [sp, #0x20]
    stp     x23, x24, [sp, #0x30]
    stp     x25, x26, [sp, #0x40]
    stp     x27, x28, [sp, #0x50]
    stp     d8, d9, [sp, #0x60]
    stp     d10, d11, [sp, #0x70]
    stp     d12, d13, [sp, #0x80]
    stp     d14, d15, [sp, #0x90]

    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    mov     x1, #(0x5100 + \n)
    dup     v\n\().2d, x1
    .endr
    mov     x1, #0x60000000         /* Z and C set */
    msr     nzcv, x1
    .irp n, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,19,20,21,22,23,24,25,26,27,28,29,30
    mov     x\n, #(0xa500 + \n)
    .endr

    str     xzr, [x0]               /* first touch */

    str     x0, [x0]
    stp     x1, x2, [x0, #0x08]
    stp     x3, x4, [x0, #0x18]
    stp     x5, x6, [x0, #0x28]
    stp     x7, x8, [x0, #0x38]
    stp     x9, x10, [x0, #0x48]
    stp     x11, x12, [x0, #0x58]
    stp     x13, x14, [x0, #0x68]
    stp     x15, x16, [x0, #0x78]
    str     x17, [x0, #0x88]
    str     x19, [x0, #0x98]
    stp     x20, x21, [x0, #0xa0]
    stp     x22, x23, [x0, #0xb0]
    stp     x24, x25, [x0, #0xc0]
    stp     x26, x27, [x0, #0xd0]
    stp     x28, x29, [x0, #0xe0]
    str     x30, [x0, #0xf0]
    mrs     x1, nzcv
    str     x1, [x0, #0x100]
    add     x1, x0, #0x200
    stp     q0, q1, [x1, #0x000]
    stp     q2, q3, [x1, #0x020]
    stp     q4, q5, [x1, #0x040]
    stp     q6, q7, [x1, #0x060]
    stp     q8, q9, [x1, #0x080]
    stp     q10, q11, [x1, #0x0a0]
    stp     q12, q13, [x1, #0x0c0]
    stp     q14, q15, [x1, #0x0e0]
    stp     q16, q17, [x1, #0x100]
    stp     q18, q19, [x1, #0x120]
    stp     q20, q21, [x1, #0x140]
    stp     q22, q23, [x1, #0x160]
    stp     q24, q25, [x1, #0x180]
    stp     q26, q27, [x1, #0x1a0]
    stp     q28, q29, [x1, #0x1c0]
    stp     q30, q31, [x1, #0x1e0]

    ldp     d8, d9, [sp, #0x60]
    ldp     d10, d11, [sp, #0x70]
    ldp     d12, d13, [sp, #0x80]
    ldp     d14, d15, [sp, #0x90]
    ldp     x19, x20, [sp, #0x10]
    ldp     x21, x22, [sp, #0x20]
    ldp     x23, x24, [sp, #0x30]
    ldp     x25, x26, [sp, #0x40]
    ldp     x27, x28, [sp, #0x50]
    ldp     x29, x30, [sp], #0xa0
    ret
    .size   o2n_commit_test_regs, . - o2n_commit_test_regs

    /* RAM compression's save area (o2n_zram_fault above): x0, x1, x9..x18,
       sp, fpsr, fpcr, x30, then q0..q31. */
    .section .bss.o2n_zsave, "aw", %nobits
    .balign 16
o2n_zsave:
    .space  0x280

    /* o2n_heap_map_tramp's save area: its return, the game's x30, x9..x18,
       sp, fpsr, fpcr, then q0..q31; at 0x280 x0 and x1 for 80 above. */
    .section .bss.o2n_hsave, "aw", %nobits
    .balign 16
o2n_hsave:
    .space  0x290
