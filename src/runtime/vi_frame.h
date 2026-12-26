#pragma once

#include <stdbool.h>
#include <stdint.h>

/* VI FrameInfo. A completed frame has status 2. The SDK uses system ticks
   for the timestamps. There is no separate compositor scanout timestamp
   available here, so use the guest present completion as its estimate. */
typedef struct {
    uint64_t status, number, submitted, latched, displayed;
} O2nViFrame;

typedef struct {
    uint64_t ticks;
    uint32_t number;
} O2nViHistory;

/* One service writer. Invalidate before replacing the pair. A racing
   reader can miss one vsync, but must never see a torn record. */
static inline void o2n_vi_publish(O2nViHistory *h, uint32_t number, uint64_t ticks)
{
    __atomic_store_n(&h->number, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&h->ticks, ticks * 625 / 384, __ATOMIC_RELEASE);
    __atomic_store_n(&h->number, number, __ATOMIC_RELEASE);
}

static inline int o2n_vi_history(const O2nViHistory *h, O2nViFrame *out, int capacity,
                                 const void *layer, const void *active, bool taken)
{
    if (!layer || layer != active || !taken || capacity < 0) {
        return 0;
    }
    uint32_t n = __atomic_load_n(&h->number, __ATOMIC_ACQUIRE);
    if (!n || !out || !capacity) {
        return n && !out && !capacity;
    }
    uint64_t t = __atomic_load_n(&h->ticks, __ATOMIC_ACQUIRE);
    if (n != __atomic_load_n(&h->number, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    out->status = 2;
    out->number = n;
    out->submitted = out->latched = out->displayed = t;
    return 1;
}

static inline uint32_t o2n_vi_latest_frame(uint64_t *out, const void *layer, const void *active,
                                           bool taken, uint32_t presented, uint32_t bad_input)
{
    if (!out || !layer || layer != active || !taken) {
        return bad_input;
    }
    *out = presented;
    return 0;
}
