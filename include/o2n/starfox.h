#pragma once
#include "o2n/config.h"
/* Derived once before the title starts. All consumers use identical bounds. */
typedef struct {
    uint32_t width, height, min_w, min_h, scale_bits, floor_bits, shadow;
    bool fsr;
    uint8_t fg;
} SfGraphics;
extern SfGraphics sf_graphics;
static inline SfGraphics sf_resolve(const O2nConfig *cfg)
{
    uint32_t w = cfg->sf_width == 0 ? 832 : cfg->sf_width == 2 ? 928 : 896;
    uint32_t h = w * 9 / 16;
    union { float scale; uint32_t bits; } ratio = { (float)w / 1920.0f };
    return (SfGraphics){w, h, w*7/8-2, (h*7+4)/8-2, ratio.bits,
        cfg->sf_drs == 0 ? 0x3f800000u : cfg->sf_drs == 1 ? 0x3f600000u : 0x3f700000u,
        cfg->sf_shadow == 1 ? 1536u : 1024u, cfg->sf_fsr != 0, cfg->sf_fg <= 2 ? cfg->sf_fg : 1};
}
