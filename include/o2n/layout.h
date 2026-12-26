#pragma once

/*
 * Arena layout for the game's modules.
 *
 * Modules are placed back to back in load order (rtld, main, subsdk*, sdk),
 * each at a page-aligned offset, followed by the rewriter's patch area. This
 * matches how the system loader lays out a process's static modules, except
 * that the base is wherever the launcher maps the arena.
 */

#include <stdint.h>

#include "o2n/dump.h"
#include "o2n/nso.h"

typedef struct {
    char name[12];
    O2nNsoHeader hdr;
    uint64_t offset; /* from the arena start */
    uint64_t size;   /* image + BSS, page aligned */
} O2nModuleLayout;

typedef struct {
    O2nModuleLayout mod[O2N_MAX_MODULES];
    uint32_t count;
    uint64_t patch_offset;
    uint64_t patch_size;
    uint64_t total_size;
} O2nArenaLayout;

/* Adds a module after the previous ones. */
void o2n_layout_add(O2nArenaLayout *l, const char *name, const O2nNsoHeader *hdr);

/* Places the patch area after the last module, sized for `patch_words`
 * plus slack, and computes the total. */
void o2n_layout_finish(O2nArenaLayout *l, uint64_t patch_words);
