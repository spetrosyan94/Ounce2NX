#pragma once

/*
 * Arena layout for the game's modules.
 *
 * Modules are placed in load order (rtld, main, subsdk*, sdk), each at a
 * page-aligned offset and followed by the stubs the rewriter makes for its
 * code, then the patch area for everything else (hooks, the profile's code
 * cave). This matches how the system loader lays out a process's static
 * modules, except that the base is wherever the launcher maps the arena and
 * that the stubs sit between the modules: a stub is reached by a B from its
 * site, which reaches 128 MiB, and the modules of a game can span more.
 */

#include <stdint.h>

#include "o2n/dump.h"
#include "o2n/nso.h"

#define O2N_NEAR_BYTES (4u << 20)

typedef struct {
    uint32_t split_bytes; /* text prefix using the preceding area */
    char name[12];
    O2nNsoHeader hdr;
    uint64_t offset;      /* from the arena start */
    uint64_t size;        /* image + BSS, page aligned */
    uint64_t stub_offset; /* the rewriter's stubs for this module: right after it */
    uint64_t stub_size;   /* page aligned; 0 when it needs none */
} O2nModuleLayout;

typedef struct {
    O2nModuleLayout mod[O2N_MAX_MODULES];
    uint32_t count;
    uint64_t patch_offset;
    uint64_t patch_size;
    uint64_t total_size;
} O2nArenaLayout;

/* Adds a module after the previous ones (and their stubs). */
void o2n_layout_add(O2nArenaLayout *l, const char *name, const O2nNsoHeader *hdr);

/* Sizes module `index`'s stub area for `stub_words` and moves the modules
 * after it up by as much. */
void o2n_layout_set_stubs(O2nArenaLayout *l, uint32_t index, uint64_t stub_words);

/* Places the patch area after the last module's stubs, sized for
 * `patch_words` plus slack, and computes the total. */
void o2n_layout_finish(O2nArenaLayout *l, uint64_t patch_words);
