#pragma once
#include <stdint.h>
#include <stdbool.h>
typedef struct {
    uint64_t dst, used;
    unsigned same, total, changes;
} SfDefer;
/* Called with the streaming pool lock held. A different candidate can benefit
   from a fresh retry window. Cycling candidates still have a hard stop. */
static inline bool sf_defer(SfDefer *d, uint64_t pos, uint64_t used) {
    if (d->total >= 4096) return false;
    if (!d->total || d->dst != pos || d->used != used) {
        d->dst = pos;
        d->used = used;
        d->same = 0;
        d->changes++;
    }
    if (d->same >= 256) return false;
    d->same++;
    d->total++;
    return true;
}
