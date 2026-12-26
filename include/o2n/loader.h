#pragma once

/*
 * Loading game code into the launcher's own process (process model A).
 *
 * The image is built in heap memory, then aliased into the code region with
 * svcMapProcessCodeMemory and given per-segment permissions with
 * svcSetProcessMemoryPermission, the same primitive nx-hbloader uses for
 * NROs. Both SVCs need a real handle to our own process (the pseudo-handle
 * is rejected), which is obtained by sending CUR_PROCESS_HANDLE to ourselves
 * as a copied handle over a private session.
 *
 * Heap layout while a game is loaded (one contiguous heap):
 *
 *   [launcher heap, O2N_LAUNCHER_HEAP][arena source][game stack source]
 *   [pad to 2 MiB][game heap, created by the game's SetHeapSize]
 *
 * The heap can only grow and shrink at its end, so the arena source stays
 * where it is for as long as the game runs.
 */

#include <stdbool.h>
#include <stdint.h>

#include "o2n/nso.h"

/* The runtime's newlib heap. It also holds the GPU driver's transfer
   memory (O2N_NV_TRANSFERMEM, src/runtime/gfx_service.c). */
#define O2N_LAUNCHER_HEAP (80ULL << 20)
#define O2N_HEAP_ALIGN 0x200000ULL

/* Real handle to our own process; cached after the first call. */
uint32_t o2n_loader_self(uint32_t *out_rc);
/* Connects to sm: again after it was released; retries while the session
   slot is still being freed. Returns the last result. */
uint32_t o2n_sm_reopen(void);

/* The end of the GPU's address space (its two regions, nvn_vpool.c). The
   game's heap and modules go above it: a game gives commands a buffer's GPU
   address or its memory's (nvn.c, game_buf_addr), and its shaders load both
   from memory (nvn_dk.c, raw_build). Where one number is both, every bind
   has to be looked up, and a shader may read the wrong memory. */
#define O2N_GPU_ADDR_END (1ULL << 37)

/* A random free place for size bytes of game memory in the code region (0:
   none), with virtmemLock held: above the GPU's addresses and clear of
   [lo, hi). Without room for both, clear of [lo, hi); without room for that,
   any. */
uint64_t o2n_loader_find(uint64_t size, uint64_t guard, uint64_t lo, uint64_t hi);
/* The same for a mapping of the memory at src: a place as far into its 2 MiB
   as src is into its own (any place if there is no room for that). The kernel
   maps in pages of 2 MiB only where both addresses line up, and in pages of
   4 KiB where they do not even line up to 64 KiB. */
uint64_t o2n_loader_find_for(uint64_t src, uint64_t size, uint64_t guard);

/* Resizes the heap to O2N_LAUNCHER_HEAP + extra (extra 2 MiB aligned) and
 * returns the address right after the launcher heap. */
uint32_t o2n_heap_set_extra(uint64_t extra, uint64_t *extra_base);
uint64_t o2n_heap_base(void);

/* Our own NSO's mapped range (text through BSS). */
void o2n_loader_launcher_image(uint64_t *start, uint64_t *end);

/* Applies text RX, rodata R, data+BSS RW to one module mapped at base. */
uint32_t o2n_loader_protect_module(uint64_t base, const O2nNsoHeader *h, uint64_t size);

/* Unmaps one module (per segment, as nx-hbloader does). */
uint32_t o2n_loader_unmap_module(uint64_t dst, uint64_t src, const O2nNsoHeader *h,
                                 uint64_t size);
