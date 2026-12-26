#pragma once

/*
 * Memory given back from the game's own GPU-only pools.
 *
 * A Switch 2 game may map all of its memory itself (svcMapPhysicalMemory in
 * the alias region): every page it maps is then taken from the Switch 1's
 * application pool at once, and a page the game never touches costs as much
 * as one it uses. Pools the CPU may not touch (NVN_POOL_CPU_NO_ACCESS) that
 * hold render targets or back virtual pools often stay mostly unused.
 *
 * So the all-zero 64 KiB chunks of such a pool are unmapped when the pool is
 * made (the game's CPU may not touch them while the pool lives), and mapped
 * again, as fresh zero pages, when the GPU needs them (a memory block over
 * them), when the CPU or an SVC touches them, and (without own-memory
 * reclaims) when the pool is finalized. A chunk that is not all zero holds
 * data and stays, except where o2n_gb_drop gives back memory nothing may
 * read again (keyed shader code) and where a reclaim that must find memory
 * gives back the data finalized GPU-only pools left (O2nGbKeep). One bit
 * per chunk of the covered range records what is given back now. Portable
 *; the kernel calls come in ops.
 *
 * With lazy memory, memory reclaims (src/runtime/reclaim.c) give back
 * all-zero chunks of the rest of the game's own memory the same way
 * (o2n_gb_reclaim), with the game paused: the bits then say what to map
 * again for the CPU, the GPU and SVCs alike.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "o2n/commit.h"

#define O2N_GB_SHIFT 16 /* 64 KiB chunks */
#define O2N_GB_CHUNK (1ull << O2N_GB_SHIFT)

typedef struct {
    uint64_t base; /* chunk aligned */
    uint64_t size; /* bytes covered, chunk aligned */
    uint64_t *bits;
    uint64_t out;   /* bytes given back now */
    uint64_t peak;  /* most bytes given back at once */
    uint64_t given; /* bytes given back in all */
    uint64_t taken; /* bytes mapped again in all */
    uint64_t faults; /* chunks the CPU touched and the exception entry mapped again */
    /* 1 while reclaims give back the game's own memory (o2n_gb_reclaim). The
       exception entry then retries, as for the lazy heap, a permission fault
       in the covered range (a reclaim's read-only moment) and a translation
       fault in a chunk whose bit is clear (another thread mapped it again
       while this one waited to enter); without it both crash at once. */
    uint32_t own;
    uint32_t pad;
    uint64_t reclaimed; /* bytes o2n_gb_reclaim gave back in all */
    /* One bit per chunk, or NULL (o2n_gb_init): the chunks o2n_gb_drop gave
       back with whatever they held. Cleared when o2n_gb_give, o2n_gb_reclaim
       or o2n_gb_forget take a chunk over; a chunk mapped again keeps its bit
       until then, so only a bit with the chunk still given back counts
       (o2n_gb_drop_check). */
    uint64_t *dropped;
    uint64_t drop_bytes; /* bytes o2n_gb_drop gave back in all */
} O2nGiveback;

/* The exception entry (src/runtime/commit_asm.s) reads these offsets. */
_Static_assert(offsetof(O2nGiveback, base) == 0x00 && offsetof(O2nGiveback, size) == 0x08 &&
                   offsetof(O2nGiveback, bits) == 0x10 && offsetof(O2nGiveback, out) == 0x18 &&
                   offsetof(O2nGiveback, taken) == 0x30 && offsetof(O2nGiveback, faults) == 0x38 &&
                   offsetof(O2nGiveback, own) == 0x40,
               "O2nGiveback layout");
_Static_assert(O2N_GB_SHIFT == 16, "the exception entry maps 64 KiB chunks");

typedef struct {
    uint32_t (*unmap)(uint64_t addr, uint64_t size); /* svcUnmapPhysicalMemory */
    uint32_t (*map)(uint64_t addr, uint64_t size);   /* svcMapPhysicalMemory */
    /* 1 all zero, 0 not, -1 unreadable (o2n_safe_all_zero). */
    int (*all_zero)(const void *p, size_t n);
} O2nGbOps;

/* Words of bitmap for size bytes. */
size_t o2n_gb_words(uint64_t size);

/* Covers [base, base + size) (both chunk aligned, size not 0) with bits, which
   holds o2n_gb_words(size) zeroed words. False if not. */
bool o2n_gb_init(O2nGiveback *g, uint64_t base, uint64_t size, uint64_t *bits);

/* True if the chunk at addr is given back now. */
/* Only for a fresh range the caller verified is completely unmapped. */
bool o2n_gb_defer_empty(O2nGiveback *g, uint64_t addr, uint64_t size);

bool o2n_gb_is_out(const O2nGiveback *g, uint64_t addr);

/* Bytes of the whole chunks inside [addr, addr + size) given back now (the
   parts outside the covered range count nothing). */
uint64_t o2n_gb_out(const O2nGiveback *g, uint64_t addr, uint64_t size);

/* Gives back the whole chunks inside [addr, addr + size) that read all zero
   and are not given back yet, each run of them with one unmap. A chunk that
   cannot be read, or a run whose unmap fails (memory the kernel will not
   unmap: a device mapping, a lock), stays as it is. Returns the bytes given
   back. */
uint64_t o2n_gb_give(O2nGiveback *g, uint64_t addr, uint64_t size, const O2nGbOps *ops);

/* Gives back the whole chunks inside [addr, addr + size) that are not given
   back now, whatever they hold: for memory nothing may read again (shader
   code the runtime has keyed). A touch then maps a fresh zero chunk. Each
   run is marked before its unmap, so a touch right after the unmap maps it
   again; a run whose unmap fails is unmarked and stays. Each chunk given
   back is noted in `dropped` (if set). Returns the bytes given back. */
uint64_t o2n_gb_drop(O2nGiveback *g, uint64_t addr, uint64_t size, const O2nGbOps *ops);

/* Bytes of the chunks [addr, addr + size) touches that o2n_gb_drop gave back
   and that are still given back: nothing wrote them since, so they read zero
   where data was. Atomics only. */
uint64_t o2n_gb_drop_check(const O2nGiveback *g, uint64_t addr, uint64_t size);

/* Maps the given-back chunks that [addr, addr + size) touches again, each
   run with one map; their bits are cleared as they are mapped. Returns 0, or
   the first failed map's result (the chunks of that run stay given back). */
uint32_t o2n_gb_back(O2nGiveback *g, uint64_t addr, uint64_t size, const O2nGbOps *ops);

/* Gives back [addr, addr + size), whole chunks of the covered range none of
   which is given back now, if it reads all zero: checks that it is plain
   memory (one block, read-write, no attribute), makes it read-only, reads
   it, marks its chunks given back and unmaps it. Marked before the unmap, so
   a touch after it maps a fresh chunk (the exception entry); a write while
   it is read-only takes a permission fault, which the entry retries while
   `own` is set. On a failed unmap (memory the kernel will not unmap) the
   marks are undone and the range is writable again. The caller keeps every
   other user away: the game's threads paused, the memory their SVCs hold and
   every NVN pool left out. */
O2nReclaimResult o2n_gb_reclaim(O2nGiveback *g, uint64_t addr, uint64_t size,
                                const O2nReclaimOps *ops);

/* The game mapped or unmapped [addr, addr + size) itself: the whole chunks
   inside are no longer given back. A chunk it covers in part stays: after
   a map, its first touch maps the rest of it; before an unmap,
   o2n_gb_back_edges maps it. No kernel call; atomics only (game threads).
   Returns the bytes forgotten. */
uint64_t o2n_gb_forget(O2nGiveback *g, uint64_t addr, uint64_t size);

/* Before the game unmaps [addr, addr + size) itself: the given-back chunks
   it covers in part (its first and last) are mapped again, as a touch would
   map them. Left given back, a later touch would map such a chunk whole,
   the part the game unmapped too. Returns the last map's result. */
uint32_t o2n_gb_back_edges(O2nGiveback *g, uint64_t addr, uint64_t size, const O2nGbOps *ops);

/* Finalized pools keep their data. On the console a finalized pool's memory
   keeps its bytes, and a game may make a pool over them again and use them
   without writing them. So the memory of a
   finalized pool the CPU could not touch stays as it is, and its whole
   chunks that are not given back are noted here in runs, each with a hash of
   its bytes. Only a reclaim that must find memory gives a run back
   (o2n_gb_reclaim_kept): oldest first, if no live pool covers it, no SVC
   holds it and its bytes are unchanged, and data a pool was made over again
   before (reused) only for a map that failed. Not thread safe, except where
   a function says atomics: the runtime holds a lock around these. */
#define O2N_GB_KEEP_MAX 2048u
#define O2N_GB_KEEP_RUN (16u * O2N_GB_CHUNK) /* bytes of a run at most */

typedef struct {
    uint64_t addr, size, hash;
} O2nGbKept;

typedef struct {
    O2nGbKept e[O2N_GB_KEEP_MAX]; /* oldest first */
    uint32_t n;
    uint64_t bytes;  /* noted now */
    uint64_t pushed; /* bytes no longer noted because the list was full (they stay) */
    /* One bit per chunk of the give-back's covered range each (o2n_gb_words
       zeroed words), or NULL. bits: the chunks noted now (o2n_gb_kept_check).
       reused: chunks a pool was made over while they were noted or lost (the
       game uses that memory again as it left it). lost: chunks a reclaim
       gave back with noted data (o2n_gb_reclaim_kept). The game's own map or
       unmap over a chunk clears its reused and lost bits (o2n_gb_keep_forget). */
    uint64_t *bits;
    uint64_t *reused;
    uint64_t *lost;
} O2nGbKeep;

/* A hash of n bytes (a multiple of 8, 8-byte aligned) for o2n_gb_keep: a
   change of any word changes it. */
typedef uint64_t (*O2nGbHashFn)(const void *p, size_t n);
uint64_t o2n_gb_hash(const void *p, size_t n);

/* Notes the whole chunks inside [addr, addr + size) that are not given back
   now, in runs of at most O2N_GB_KEEP_RUN, each with hash of its bytes (the
   caller makes sure they may be read). Runs noted before that overlap the
   range go first: these notes replace them. When the list is full the
   oldest runs go (their memory stays). Returns the bytes noted. */
uint64_t o2n_gb_keep(O2nGbKeep *k, const O2nGiveback *g, uint64_t addr, uint64_t size,
                     O2nGbHashFn hash);

/* Forgets run i. */
void o2n_gb_keep_remove(O2nGbKeep *k, const O2nGiveback *g, uint32_t i);

/* Bytes of the chunks [addr, addr + size) touches that are noted now (a pool
   made over the data a finalized pool left). Atomics only: any thread,
   without the lock. */
uint64_t o2n_gb_kept_check(const O2nGbKeep *k, const O2nGiveback *g, uint64_t addr,
                           uint64_t size);

/* A pool is made over [addr, addr + size) (atomics only: any thread,
   without the lock): marks the chunks it touches that are noted or lost as
   reused. Returns the bytes of the noted chunks it touches; *lost (if not
   NULL) gets the bytes of the lost chunks it touches that are still given
   back (they read zero in the pool). */
uint64_t o2n_gb_keep_made_over(O2nGbKeep *k, const O2nGiveback *g, uint64_t addr, uint64_t size,
                               uint64_t *lost);

/* Whether a chunk [addr, addr + size) touches is marked reused; whether the
   chunk at addr is lost (atomics only). */
bool o2n_gb_kept_reused(const O2nGbKeep *k, const O2nGiveback *g, uint64_t addr, uint64_t size);
bool o2n_gb_is_lost(const O2nGbKeep *k, const O2nGiveback *g, uint64_t addr);

/* The game mapped or unmapped [addr, addr + size) itself: the whole chunks
   inside are neither reused nor lost any more (atomics only). */
void o2n_gb_keep_forget(O2nGbKeep *k, const O2nGiveback *g, uint64_t addr, uint64_t size);

/* Gives back the noted run e if its bytes are unchanged: checks that it is
   plain memory, makes it read-only, hashes it, marks its chunks given back
   (and lost in k, apart from the dropped ones of o2n_gb_drop_check) and
   unmaps it, as o2n_gb_reclaim does. O2N_RECLAIM_NOT_ZERO: its bytes
   changed (writable again); BUSY: not plain memory now, or a chunk of it is
   given back; FAILED: the unmap failed. The caller keeps every other user
   away: the game's threads paused, the memory their SVCs hold and every
   live NVN pool left out. */
O2nReclaimResult o2n_gb_reclaim_kept(O2nGbKeep *k, O2nGiveback *g, const O2nGbKept *e,
                                     const O2nReclaimOps *ops, O2nGbHashFn hash);

/* The data finalized pools left (src/runtime/nvn_dk.c), for memory reclaims
   (src/runtime/reclaim.c). The service thread notes a pool under the lock;
   a reclaim takes it with the game paused only if it is free (trylock: false
   if not), so neither waits for the other long. */
extern O2nGbKeep g_o2n_gb_keep;
bool o2n_nvn_kept_trylock(void);
void o2n_nvn_kept_unlock(void);
/* A reclaim gave back n bytes of it (counted for the status line). */
void o2n_nvn_kept_given(uint64_t n);

/* The runtime's give-back over the alias region (src/runtime/nvn_dk.c): the
   SVC gate tells it of the game's own successful MapPhysicalMemory and
   UnmapPhysicalMemory. Game threads. */
void o2n_nvn_gb_forget(uint64_t addr, uint64_t size);
/* Sets the give-back up over the alias region if it is not yet (the first
   GPU-only pool does it otherwise). False if it cannot. Launcher or NVN
   service thread. */
bool o2n_nvn_gb_ready(void);
extern O2nGiveback g_o2n_gb;
