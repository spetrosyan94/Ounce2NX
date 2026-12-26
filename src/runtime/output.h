#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Float32 planar StreamFormat, converted without touching the guest FP state. */
enum { O2N_OUTPUT_FRAMES = 2048, O2N_OUTPUT_BUFFERS = 8 };

typedef struct {
    uint32_t format, channels, rate;
} O2nOutputFormat;

static inline bool o2n_output_supported(const O2nOutputFormat *f, int capacity)
{
    return f && f->format == 5 && (f->channels == 1 || f->channels == 2 || f->channels == 6) &&
           f->rate == 48000 && capacity > 0 && capacity <= O2N_OUTPUT_FRAMES * O2N_OUTPUT_BUFFERS;
}

static inline int16_t o2n_output_pcm(uint32_t bits)
{
    uint32_t exponent = (bits >> 23) & 255;
    bool negative = bits >> 31;
    if (exponent < 112 || exponent == 255) {
        return 0;
    }
    if (exponent >= 127) {
        return negative ? INT16_MIN : INT16_MAX;
    }
    int32_t sample = (int32_t)(((bits & 0x7fffff) | 0x800000) >> (135 - exponent));
    return (int16_t)(negative ? -sample : sample);
}

static inline int16_t o2n_output_mix(int32_t front, int32_t center, int32_t surround)
{
    int32_t sum = front + (center + surround) * 181 / 256;
    return sum > INT16_MAX ? INT16_MAX : sum < INT16_MIN ? INT16_MIN : (int16_t)sum;
}

static inline void o2n_output_convert(int16_t *dst, const uint32_t *src, unsigned n, unsigned ch)
{
    for (unsigned i = 0; i < n; i++) {
        int16_t l = o2n_output_pcm(src[i]);
        int16_t r = ch == 1 ? l : o2n_output_pcm(src[n + i]);
        if (ch == 6) {
            int16_t c = o2n_output_pcm(src[2 * n + i]);
            l = o2n_output_mix(l, c, o2n_output_pcm(src[4 * n + i]));
            r = o2n_output_mix(r, c, o2n_output_pcm(src[5 * n + i]));
        }
        dst[2 * i] = l;
        dst[2 * i + 1] = r;
    }
}

/* Each slot stays pinned until audout returns its tag, even across stop. */
typedef struct {
    unsigned capacity, queued, frames[O2N_OUTPUT_BUFFERS];
} O2nOutputQueue;

static inline int o2n_output_slot(const O2nOutputQueue *q)
{
    for (int i = 0; i < O2N_OUTPUT_BUFFERS; i++) {
        if (!q->frames[i]) {
            return i;
        }
    }
    return -1;
}

static inline unsigned o2n_output_free(const O2nOutputQueue *q)
{
    return o2n_output_slot(q) < 0 ? 0 : q->capacity - q->queued;
}

static inline void o2n_output_release(O2nOutputQueue *q, unsigned slot)
{
    if (slot < O2N_OUTPUT_BUFFERS) {
        q->queued -= q->frames[slot];
        q->frames[slot] = 0;
    }
}

typedef enum {
    O2N_OUT_OPEN, O2N_OUT_START, O2N_OUT_STOP, O2N_OUT_PURGE,
    O2N_OUT_QUERY, O2N_OUT_WRITE, O2N_OUT_CLOSE
} O2nOutputOp;

typedef struct {
    O2nOutputOp op;
    uint32_t event, capacity, free_frames, count;
    int16_t samples[2 * O2N_OUTPUT_FRAMES];
} O2nOutputRequest;

uint32_t o2n_output_service(void *ctx);
