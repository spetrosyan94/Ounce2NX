/*
 * Present upscalers (o2n/upscale.h), NVN service thread.
 *
 * For a game without an upscaler of its own, the present scales a window
 * texture smaller than its target with "Bilinear + sharpening" or FSR 1
 * instead of the 2D engine's bilinear blit (upscaling setting). The passes
 * run on a graphics queue of their own, so nothing the game's queue has
 * bound changes (NVN state persists across command buffers, and the
 * replay relies on it): the game's queue signals a fence after its frame,
 * this queue waits for it, draws into the swapchain image and signals a
 * fence that the game's queue waits for before the overlay and the present
 * (nvn_dk.c present_upscale).
 *
 * The source is sampled through a plain view of the texture's format
 * (nvn_window_raw_format), as the copy reads it: the passes get the bytes
 * the game wrote, which the console's display shows unconverted, and work
 * on those encoded values, as FSR 1 expects.
 *
 * The DLSS stand-in (nvn.c nvnCommandBufferEvaluateDlss, scene_upscale)
 * runs them too, from the game's input colour to its output colour
 * (o2n_up_dlss): RGBA8, or linear light in RGBA16F or RG11B10F through a
 * reversible tone map (the passes' tone-mapped variants, o2n/upscale.h),
 * FSR 1 through an RGBA16F intermediate of its own.
 *
 * At the first use a self-check runs the mode's passes on a small known
 * pattern (o2n/upscale.h) and reads the result back. It finds which way the
 * window's rows run against memory under the game's origin mode (for the
 * viewport and scissor, and for gl_FragCoord), and proves the shaders
 * work. If no orientation passes, or anything fails, the present keeps
 * the blit (logged once). The GPU time of the passes is logged now and
 * then.
 */

#include "o2n/starfox.h"
#include <switch.h>

#include <deko3d.h>
#include <string.h>

#include "nvn_priv.h"
#include "o2n/gfx.h"
#include "o2n/log.h"
#include "o2n/upscale.h"

#include "upeasa_fsh_dksh.h"
#include "upeasatm_fsh_dksh.h"
#include "upeasu_fsh_dksh.h"
#include "upeasutm_fsh_dksh.h"
#include "upfxaa_fsh_dksh.h"
#include "upfxaatm_fsh_dksh.h"
#include "uprcas_fsh_dksh.h"
#include "uprcastm_fsh_dksh.h"
#include "upscale_vsh_dksh.h"
#include "upsharp_fsh_dksh.h"
#include "upsharptm_fsh_dksh.h"

/* Data block: per slice (one present's work, reused once its fence has
   passed) command memory, the passes' uniform blocks (one per pass of a
   list: EASU, RCAS, EASU's analysis, FXAA), the image descriptors (source,
   intermediate, EASU's analysis, the DLSS input before FXAA), the sampler
   and two timestamps; then the self-checks' staging. */
#define UP_SLICES 4u
#define UP_SLICE 0x3000u
#define UP_O_CMD 0x0u
#define UP_CMD_SIZE 0x2800u
#define UP_O_UBO 0x2800u /* four, 0x100 apart */
#define UP_UBO_FXAA 3u
#define UP_DESC_N 4u
#define UP_DESC_FXAA 3u   /* the DLSS input FXAA reads */
#define UP_O_DESC 0x2C00u /* four */
#define UP_O_SAMP 0x2C80u
#define UP_O_TS 0x2CA0u
_Static_assert(UP_O_UBO + 4u * 0x100u <= UP_O_DESC, "slice layout");
_Static_assert(UP_O_DESC + UP_DESC_N * 0x20u <= UP_O_SAMP, "slice layout");
_Static_assert(UP_O_TS + 0x20u <= UP_SLICE, "slice layout");
#define UP_O_TEST (UP_SLICES * UP_SLICE)
#define UP_T_SRC 0x0u                                              /* source texels */
#define UP_T_FILL (UP_T_SRC + O2N_UP_TEST_SRC * O2N_UP_TEST_SRC * 4u) /* marker fill */
#define UP_T_READ (UP_T_FILL + O2N_UP_TEST_DST * O2N_UP_TEST_DST * 4u)
#define UP_T_END (UP_T_READ + O2N_UP_TEST_DST * O2N_UP_TEST_DST * 4u)
#define UP_T_ESRC 0x1000u                /* the edge check's source texels */
#define UP_T_EREAD (UP_T_ESRC + 0x800u) /* and EASU's result read back */
/* The float check (o2n_up_hdr_*): RGBA16F texels, 8 bytes each. */
#define UP_T_HSRC 0x3000u
#define UP_T_HFILL (UP_T_HSRC + 0x500u)
#define UP_T_HREAD (UP_T_HFILL + 0x800u)
/* The FXAA check (o2n_up_fxaa_*): RGBA8 or RGBA16F texels. */
#define UP_T_FSRC 0x5000u
#define UP_T_FFILL (UP_T_FSRC + 0x800u)
#define UP_T_FREAD (UP_T_FFILL + 0x800u)
#define UP_DATA_SIZE (UP_O_TEST + 0x7000u)
/* A memory block's size must be a whole number of pages: deko3d checks it
   only in its debug build, and a release build's block of another size
   fails when it is made. */
_Static_assert(UP_DATA_SIZE % DK_MEMBLOCK_ALIGNMENT == 0, "data block size");
_Static_assert(O2N_UP_FXAA_N * O2N_UP_FXAA_N * 8u <= 0x800u, "FXAA staging");
_Static_assert(UP_T_FREAD + 0x800u <= UP_DATA_SIZE - UP_O_TEST, "FXAA staging");
_Static_assert(O2N_UP_TEST_SRC * O2N_UP_TEST_SRC * 8u <= UP_T_HFILL - UP_T_HSRC, "float staging");
_Static_assert(O2N_UP_TEST_DST * O2N_UP_TEST_DST * 8u <= UP_T_HREAD - UP_T_HFILL, "float staging");
_Static_assert(UP_T_HREAD + O2N_UP_TEST_DST * O2N_UP_TEST_DST * 8u <= 0x5000u, "float staging");
_Static_assert(UP_T_END <= UP_T_ESRC, "self-check staging");
_Static_assert(O2N_UP_EDGE_SRC * O2N_UP_EDGE_SRC * 4u <= UP_T_EREAD - UP_T_ESRC, "edge staging");
_Static_assert(UP_T_EREAD + O2N_UP_EDGE_DST * O2N_UP_EDGE_DST * 4u <= 0x3000u, "edge staging");
/* What command memory holds before a measured list is recorded. */
#define UP_CMD_FILL 0x0BADC0DEu
#define UP_TEST_WAIT_NS 500000000ll

/* The passes, then their tone-mapped variants in the same order. */
enum {
    SH_VS,
    SH_SHARP,
    SH_EASU,
    SH_RCAS,
    SH_EASA,
    SH_FXAA,
    SH_SHARP_TM,
    SH_EASU_TM,
    SH_RCAS_TM,
    SH_EASA_TM,
    SH_FXAA_TM,
    SH_COUNT
};
_Static_assert(SH_FXAA_TM - SH_FXAA == SH_SHARP_TM - SH_SHARP, "variants in the same order");
#define SH_TM (SH_SHARP_TM - SH_SHARP)


typedef struct {
    uint32_t mode;      /* O2N_UP_*, as set up; with FXAA, O2N_UP_NONE is a
                           bilinear pass */
    bool fxaa;          /* FXAA before the scene upscale (scene_fxaa), as set up */
    bool tried, ready;  /* set up once; ready after the self-check passed */
    bool stuck;         /* the self-check's GPU work did not finish: nothing is freed */
    bool flip_window, flip_frag;
    DkMemBlock code, data, mid_mem;
    DkShader sh[SH_COUNT];
    DkQueue q;
    DkCmdBuf cb;
    DkImage mid; /* FSR 1: EASU's result, the swapchain images' size */
    uint32_t mid_w, mid_h, ana_w, ana_h;
    DkImage ana; /* FSR 1: EASU's edge analysis (RGBA16F), mid's size and a ring */
    /* The DLSS stand-in's FSR 1: an RGBA16F intermediate (the output's
       size) and its analysis, in one block. */
    DkMemBlock fmid_mem;
    DkImage fmid, fana;
    uint32_t fmid_w, fmid_h;
    bool fmid_failed;       /* it could not be made: the copy stays */
    /* FXAA's result before the upscale (the DLSS stand-in, or FSR 1 in
       the scene upscaler): the largest input so far, RGBA8 for byte
       colour or RGBA16F for float (fx_fl). */
    DkMemBlock fx_mem;
    DkImage fx;
    uint32_t fx_w, fx_h;
    bool fx_fl, fx_failed;
    bool tm;                /* the passes being recorded: the tone-mapped variants */
    bool hdr_tried, hdr_ok; /* the float check ran; it passed */
    DkFence fence[UP_SLICES];
    bool armed[UP_SLICES];
    uint32_t slice;
    uint32_t cmd_max; /* the most command memory a measured list used, in bytes */
    DkRasterizerState rs;
    DkColorState cs;
    DkColorWriteState cws;
    DkDepthStencilState ds;
    /* The passes' GPU time: summed since the last line. */
    uint64_t presents, ticks;
    uint32_t timed, lines;
    /* Since the last frame pacing summary (o2n_up_window_log): the
       upscales, their crops' sizes and the GPU time of those timed. */
    uint64_t w_n, w_sw, w_sh, w_ticks;
    uint32_t w_timed, w_min_w, w_min_h, w_max_w, w_max_h, w_dst_w, w_dst_h;
} Up;

static Up g_up;

static uint32_t up_align(uint32_t v, uint32_t a)
{
    return (v + a - 1) & ~(a - 1);
}

static uint8_t *up_cpu(uint32_t off)
{
    return (uint8_t *)dkMemBlockGetCpuAddr(g_up.data) + off;
}

static DkGpuAddr up_gpu(uint32_t off)
{
    return dkMemBlockGetGpuAddr(g_up.data) + off;
}

/* Window texture formats the passes read (NVN): RGBA8, RGBX8 and BGRA8
   with their sRGB forms. Others keep the blit. */
static bool up_format_ok(uint32_t nvn_format)
{
    switch (nvn_format) {
    case 0x25: case 0x38: case 0x6D: case 0x37: case 0x9A: case 0x9C:
        return true;
    default:
        return false;
    }
}

/* Waits until slice s is free and takes it for a command list. */
static uint32_t up_take(void)
{
    uint32_t s = g_up.slice;
    if (g_up.armed[s]) {
        dkFenceWait(&g_up.fence[s], -1);
        g_up.armed[s] = false;
    }
    g_up.slice = (s + 1) % UP_SLICES;
    dkCmdBufClear(g_up.cb);
    dkCmdBufAddMemory(g_up.cb, g_up.data, s * UP_SLICE + UP_O_CMD, UP_CMD_SIZE);
    return s;
}

/* The command memory a list uses, measured in the self-checks and the
   first present (deko3d's release build stops the thread when a list
   outgrows it): slice s's filled with a marker before recording; after
   it, the last word that is not the marker ends what deko3d wrote. */
static void up_cmd_mark(uint32_t s)
{
    volatile uint32_t *w = (volatile uint32_t *)up_cpu(s * UP_SLICE + UP_O_CMD);
    for (uint32_t i = 0; i < UP_CMD_SIZE / 4u; i++) {
        w[i] = UP_CMD_FILL;
    }
}

static void up_cmd_measure(uint32_t s)
{
    const volatile uint32_t *w = (const volatile uint32_t *)up_cpu(s * UP_SLICE + UP_O_CMD);
    uint32_t n = UP_CMD_SIZE / 4u;
    while (n && w[n - 1] == UP_CMD_FILL) {
        n--;
    }
    g_up.cmd_max = n * 4u > g_up.cmd_max ? n * 4u : g_up.cmd_max;
}

/* The descriptors of slice s: the source view, the intermediate, the
   analysis and the DLSS input FXAA reads (each NULL: the source again),
   linear filtering clamped to the edge. */
static void up_descriptors(uint32_t s, const DkImageView *src, const DkImageView *mid,
                           const DkImageView *ana, const DkImageView *fxin)
{
    DkImageDescriptor *d = (DkImageDescriptor *)up_cpu(s * UP_SLICE + UP_O_DESC);
    dkImageDescriptorInitialize(&d[0], src, false, false);
    dkImageDescriptorInitialize(&d[1], mid ? mid : src, false, false);
    dkImageDescriptorInitialize(&d[2], ana ? ana : src, false, false);
    dkImageDescriptorInitialize(&d[UP_DESC_FXAA], fxin ? fxin : src, false, false);
    DkSampler smp;
    dkSamplerDefaults(&smp);
    smp.minFilter = smp.magFilter = DkFilter_Linear;
    smp.wrapMode[0] = smp.wrapMode[1] = smp.wrapMode[2] = DkWrapMode_ClampToEdge;
    dkSamplerDescriptorInitialize((DkSamplerDescriptor *)up_cpu(s * UP_SLICE + UP_O_SAMP), &smp);
}

/* One pass: fragment shader fs reading image descriptor `image` at texture
   binding 0 (and image2 at binding 1, unless it is ~0u) into the rectangle
   dst of the target view (target_h texels high), constants in uniform
   block `ubo` of slice s. */
static void up_pass(uint32_t s, uint32_t ubo, uint32_t fs, uint32_t image, uint32_t image2,
                    const DkImageView *target, uint32_t target_h, O2nUpRect dst,
                    const O2nUpUniforms *u)
{
    DkCmdBuf cb = g_up.cb;
    uint32_t uo = s * UP_SLICE + UP_O_UBO + ubo * 0x100u;
    memcpy(up_cpu(uo), u, sizeof(*u));
    dkCmdBufBindRenderTarget(cb, target, NULL);
    O2nUpRect w = o2n_up_window_rect(dst, target_h, g_up.flip_window);
    DkViewport vp = {(float)w.x, (float)w.y, (float)w.w, (float)w.h, 0.0f, 1.0f};
    dkCmdBufSetViewports(cb, 0, &vp, 1);
    DkScissor sc = {w.x, w.y, w.w, w.h};
    dkCmdBufSetScissors(cb, 0, &sc, 1);
    const DkShader *pair[2] = {&g_up.sh[SH_VS], &g_up.sh[fs]};
    dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, pair, 2);
    dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 0, up_gpu(uo), 0x100);
    DkResHandle h[2] = {dkMakeTextureHandle(image, 0), dkMakeTextureHandle(image2, 0)};
    dkCmdBufBindTextures(cb, DkStage_Fragment, 0, h, image2 == ~0u ? 1 : 2);
    dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, 0, 0);
}

/* What a list of passes starts with: slice s's descriptors and the
   states. */
static void up_begin(uint32_t s)
{
    DkCmdBuf cb = g_up.cb;
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
    dkCmdBufBindImageDescriptorSet(cb, up_gpu(s * UP_SLICE + UP_O_DESC), UP_DESC_N);
    dkCmdBufBindSamplerDescriptorSet(cb, up_gpu(s * UP_SLICE + UP_O_SAMP), 1);
    dkCmdBufBindRasterizerState(cb, &g_up.rs);
    dkCmdBufBindColorState(cb, &g_up.cs);
    dkCmdBufBindColorWriteState(cb, &g_up.cws);
    dkCmdBufBindDepthStencilState(cb, &g_up.ds);
    dkCmdBufBindVtxAttribState(cb, NULL, 0);
    dkCmdBufBindVtxBufferState(cb, NULL, 0);
}

/* The passes as set up, for log lines. */
static const char *up_label(void)
{
    return o2n_up_passes(g_up.mode, g_up.fxaa);
}

/* Whether the upscaler set up as mode with fxaa is the one asked for; told
   once when not (the DLSS stand-in and the scene upscaler share it). */
static bool up_same(uint32_t mode, bool fxaa)
{
    if (mode == g_up.mode && fxaa == g_up.fxaa) {
        return true;
    }
    static bool told;
    if (!told) {
        told = true;
        O2N_ERR("NVN: upscale: asked for %s, but the upscaler was set up for %s; the game's own "
                "stretch or copy stays",
                o2n_up_passes(mode, fxaa), up_label());
    }
    return false;
}

/* Pass fs, or its tone-mapped variant while g_up.tm is set. */
static uint32_t up_fs(uint32_t fs)
{
    return g_up.tm ? fs + SH_TM : fs;
}

/* FSR 1's EASU from the crop of src (tex_w x tex_h, descriptor 0) into the
   rectangle m of mid (mid_h high): its edge analysis once per crop texel
   and a ring of one around it into ana (descriptor 2, ana_w x ana_h, at
   least 2 more than the crop each way; 1:1, its first texel one before
   the crop's each way), then EASU reading it blended (texture 1, its size
   in misc). */
static void up_easu(uint32_t s, uint32_t tex_w, uint32_t tex_h, O2nUpRect crop,
                    const DkImageView *mid, uint32_t mid_h, O2nUpRect m, const DkImageView *ana,
                    uint32_t ana_w, uint32_t ana_h)
{
    O2nUpUniforms u;
    O2nUpRect a = {0, 0, crop.w, crop.h};
    o2n_up_uniforms(&u, crop, tex_w, tex_h, a, ana_h, g_up.flip_frag, 0.0f);
    u.map[2] -= 1.0f;
    u.map[3] -= 1.0f;
    O2nUpRect ar = {0, 0, crop.w + 2u, crop.h + 2u};
    up_pass(s, 2, up_fs(SH_EASA), 0, ~0u, ana, ana_h, ar, &u);
    dkCmdBufBarrier(g_up.cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
    o2n_up_uniforms(&u, crop, ana_w, ana_h, m, mid_h, g_up.flip_frag, O2N_UP_FSR1_STRENGTH);
    up_pass(s, 0, up_fs(SH_EASU), 0, 2, mid, mid_h, m, &u);
}

/* The mode's passes from the crop of src (tex_w x tex_h, descriptor 0) to
   dst of target (target_h high); FSR 1 through the analysis (as up_easu)
   and mid (descriptor 1, at least dst's size), then RCAS. */
// RCAS only. The native renderer controls the scene dimensions.
static float sf_rcas_step(float now, unsigned width) {
    const float base=O2N_UP_FSR1_STRENGTH;
    const float peak=0.93303299f;
    if(width>sf_graphics.width)width=sf_graphics.width;
    if(width<sf_graphics.width*7/8)width=sf_graphics.width*7/8;
    float target=base+(peak-base)*(float)(sf_graphics.width-width)/(sf_graphics.width/8.0f);
    float delta=target-now;
    if(delta>0.004f)delta=0.004f;
    if(delta< -0.004f)delta= -0.004f;
    return now+delta;
}

static void up_record(uint32_t s, uint32_t tex_w, uint32_t tex_h, O2nUpRect crop,
                      const DkImageView *target, uint32_t target_h, O2nUpRect dst,
                      const DkImageView *mid, uint32_t mid_w, uint32_t mid_h,
                      const DkImageView *ana, uint32_t ana_w, uint32_t ana_h)
{
    up_begin(s);
    O2nUpUniforms u;
    bool intro_sharp=(g_up.mode==O2N_UP_FSR1 && !mid && !ana && !g_up.fxaa &&
                      dst.w==1920 && dst.h==1080 && crop.w>=sf_graphics.min_w && crop.w<=sf_graphics.width &&
                      crop.h>=sf_graphics.min_h && crop.h<=sf_graphics.height);
    if(intro_sharp){
        static unsigned samples;
        if(++samples==1 || !(samples%120))
            O2N_INFO("P316: intro SH_SHARP sample %u input %ux%u",samples,crop.w,crop.h);
    }
    if (intro_sharp || g_up.mode != O2N_UP_FSR1) {
        /* O2N_UP_NONE (with FXAA): the same pass without
           sharpening, which leaves its centre tap, bilinear. */
        float k = (intro_sharp || g_up.mode == O2N_UP_SHARP) ? O2N_UP_SHARP_STRENGTH : 0.0f;
        o2n_up_uniforms(&u, crop, tex_w, tex_h, dst, target_h, g_up.flip_frag, k);
        up_pass(s, 0, up_fs(SH_SHARP), 0, ~0u, target, target_h, dst, &u);
        return;
    }
    O2nUpRect m = {0, 0, dst.w, dst.h};
    up_easu(s, tex_w, tex_h, crop, mid, mid_h, m, ana, ana_w, ana_h);
    dkCmdBufBarrier(g_up.cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
    float strength=O2N_UP_FSR1_STRENGTH;
    if(dst.w==1920 && dst.h==1080 && crop.w>=sf_graphics.min_w && crop.w<=sf_graphics.width && crop.h>=sf_graphics.min_h && crop.h<=sf_graphics.height){
        static float current=O2N_UP_FSR1_STRENGTH;
        static unsigned samples;
        extern uint32_t sf_recent_scene_width(void);
        unsigned world=sf_recent_scene_width();
        current=sf_rcas_step(current,world ? world : crop.w);
        strength=current;
        if(++samples==1 || samples%120==0)
            O2N_INFO("P316: RCAS sample %u input %ux%u world %u strength %u/10000",samples,crop.w,crop.h,world,(unsigned)(strength*10000.0f));
    }
    o2n_up_uniforms(&u, m, mid_w, mid_h, dst, target_h, g_up.flip_frag, strength);
    up_pass(s, 1, up_fs(SH_RCAS), 1, ~0u, target, target_h, dst, &u);
}

/* FXAA 1:1 from the crop of the image at descriptor 3 (tex_w x tex_h)
   onto r of target (target_h high), never the image it reads; starts a
   list of passes (up_begin), so the next list's barrier waits for it. */
static void up_fxaa(uint32_t s, uint32_t tex_w, uint32_t tex_h, O2nUpRect crop,
                    const DkImageView *target, uint32_t target_h, O2nUpRect r)
{
    up_begin(s);
    O2nUpUniforms u;
    o2n_up_uniforms(&u, crop, tex_w, tex_h, r, target_h, g_up.flip_frag, 0.0f);
    up_pass(s, UP_UBO_FXAA, up_fs(SH_FXAA), UP_DESC_FXAA, ~0u, target, target_h, r, &u);
}

static bool up_layout(uint32_t w, uint32_t h, uint32_t flags, DkImageFormat format,
                      DkImageLayout *l)
{
    DkImageLayoutMaker lm;
    dkImageLayoutMakerDefaults(&lm, g_nvn.dev);
    lm.flags = flags;
    lm.format = format;
    lm.dimensions[0] = w;
    lm.dimensions[1] = h;
    uint32_t e0 = o2n_nvn_dk_errors();
    dkImageLayoutInitialize(l, &lm);
    return o2n_nvn_dk_errors() == e0;
}

/* The self-check for the set-up mode with one orientation: 0 passed, else
   the wrong texels (UINT32_MAX: the GPU did not finish). */
static uint32_t up_test_once(const DkImageView *src, const DkImageView *dst, const DkImageView *mid,
                             const DkImageView *ana, uint32_t *first)
{
    uint32_t *fill = (uint32_t *)(up_cpu(UP_O_TEST + UP_T_FILL));
    uint32_t *read = (uint32_t *)(up_cpu(UP_O_TEST + UP_T_READ));
    for (uint32_t i = 0; i < O2N_UP_TEST_DST * O2N_UP_TEST_DST; i++) {
        fill[i] = O2N_UP_TEST_MARKER;
        read[i] = 0;
    }
    uint32_t s = up_take();
    up_cmd_mark(s);
    DkCmdBuf cb = g_up.cb;
    _Static_assert(O2N_UP_TEST_CROP + 2u <= O2N_UP_TEST_DST, "analysis ring");
    DkImageRect rs = {0, 0, 0, O2N_UP_TEST_SRC, O2N_UP_TEST_SRC, 1};
    DkImageRect rd = {0, 0, 0, O2N_UP_TEST_DST, O2N_UP_TEST_DST, 1};
    DkCopyBuf cs = {up_gpu(UP_O_TEST + UP_T_SRC), 0, 0};
    DkCopyBuf cf = {up_gpu(UP_O_TEST + UP_T_FILL), 0, 0};
    DkCopyBuf cr = {up_gpu(UP_O_TEST + UP_T_READ), 0, 0};
    dkCmdBufCopyBufferToImage(cb, &cs, src, &rs, 0);
    dkCmdBufCopyBufferToImage(cb, &cf, dst, &rd, 0);
    up_descriptors(s, src, mid, ana, NULL);
    O2nUpRect crop = {O2N_UP_TEST_CROP_X, O2N_UP_TEST_CROP_Y, O2N_UP_TEST_CROP, O2N_UP_TEST_CROP};
    O2nUpRect r = {0, 0, O2N_UP_TEST_RECT, O2N_UP_TEST_RECT};
    up_record(s, O2N_UP_TEST_SRC, O2N_UP_TEST_SRC, crop, dst, O2N_UP_TEST_DST, r, mid,
              O2N_UP_TEST_DST, O2N_UP_TEST_DST, ana, O2N_UP_TEST_DST, O2N_UP_TEST_DST);
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    dkCmdBufCopyImageToBuffer(cb, dst, &rd, &cr, 0);
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_L2Cache);
    dkCmdBufSignalFence(cb, &g_up.fence[s], true);
    g_up.armed[s] = true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    dkQueueSubmitCommands(g_up.q, dkCmdBufFinishList(cb));
    dkQueueFlush(g_up.q);
    up_cmd_measure(s);
    if (dkFenceWait(&g_up.fence[s], UP_TEST_WAIT_NS) != DkResult_Success) {
        return UINT32_MAX;
    }
    g_up.armed[s] = false;
    return o2n_up_test_check(read, first);
}

/* FSR 1's edge check (o2n/upscale.h) with the orientation being tried:
   the colour values off (passed: at most O2N_UP_EDGE_ALLOW; UINT32_MAX:
   the GPU did not finish). src O2N_UP_EDGE_SRC square, mid
   O2N_UP_EDGE_DST square, ana 2 more each way, as up_mid makes it. */
static uint32_t up_edge_once(const DkImageView *src, const DkImageView *mid, const DkImageView *ana,
                             uint32_t *worst)
{
    const uint32_t S = O2N_UP_EDGE_SRC, D = O2N_UP_EDGE_DST;
    uint32_t *read = (uint32_t *)(up_cpu(UP_O_TEST + UP_T_EREAD));
    for (uint32_t i = 0; i < D * D; i++) {
        read[i] = 0;
    }
    uint32_t s = up_take();
    up_cmd_mark(s);
    DkCmdBuf cb = g_up.cb;
    DkImageRect rs = {0, 0, 0, S, S, 1};
    DkImageRect rm = {0, 0, 0, D, D, 1};
    DkCopyBuf cs = {up_gpu(UP_O_TEST + UP_T_ESRC), 0, 0};
    DkCopyBuf cr = {up_gpu(UP_O_TEST + UP_T_EREAD), 0, 0};
    dkCmdBufCopyBufferToImage(cb, &cs, src, &rs, 0);
    up_descriptors(s, src, mid, ana, NULL);
    up_begin(s);
    O2nUpRect crop = {O2N_UP_EDGE_CROP_XY, O2N_UP_EDGE_CROP_XY, O2N_UP_EDGE_CROP,
                      O2N_UP_EDGE_CROP};
    O2nUpRect m = {0, 0, D, D};
    up_easu(s, S, S, crop, mid, D, m, ana, D + 2u, D + 2u);
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    dkCmdBufCopyImageToBuffer(cb, mid, &rm, &cr, 0);
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_L2Cache);
    dkCmdBufSignalFence(cb, &g_up.fence[s], true);
    g_up.armed[s] = true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    dkQueueSubmitCommands(g_up.q, dkCmdBufFinishList(cb));
    dkQueueFlush(g_up.q);
    up_cmd_measure(s);
    if (dkFenceWait(&g_up.fence[s], UP_TEST_WAIT_NS) != DkResult_Success) {
        return UINT32_MAX;
    }
    g_up.armed[s] = false;
    return o2n_up_edge_check(read, worst);
}

/* The FXAA check (o2n/upscale.h) with the orientation being tried: the FXAA
   pass 1:1 over the check's pattern, RGBA8, or (fl) RGBA16F through the tone
   map. 0 passed, else the wrong texels (UINT32_MAX: the GPU did not finish,
   g_up.stuck set, or the images could not be made); the texels it blended
   in *blended (passed needs O2N_UP_FXAA_BLEND). */
static uint32_t up_fxaa_once(bool fl, uint32_t *blended, uint32_t *first)
{
    const uint32_t N = O2N_UP_FXAA_N, bytes = fl ? 8u : 4u;
    DkImageFormat f = fl ? DkImageFormat_RGBA16_Float : DkImageFormat_RGBA8_Unorm;
    DkImageLayout ls, ld;
    *blended = 0;
    *first = 0;
    if (!up_layout(N, N, 0, f, &ls) || !up_layout(N, N, DkImageFlags_UsageRender, f, &ld)) {
        return UINT32_MAX;
    }
    uint32_t o_dst = up_align((uint32_t)dkImageLayoutGetSize(&ls), dkImageLayoutGetAlignment(&ld));
    uint32_t size = up_align(o_dst + (uint32_t)dkImageLayoutGetSize(&ld), DK_MEMBLOCK_ALIGNMENT);
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, g_nvn.dev, size);
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    DkMemBlock mem = o2n_nvn_memblock(&mm);
    if (!mem) {
        return UINT32_MAX;
    }
    DkImage is, id;
    dkImageInitialize(&is, &ls, mem, 0);
    dkImageInitialize(&id, &ld, mem, o_dst);
    DkImageView vs, vd;
    dkImageViewDefaults(&vs, &is);
    dkImageViewDefaults(&vd, &id);
    uint8_t *fill = up_cpu(UP_O_TEST + UP_T_FFILL), *read = up_cpu(UP_O_TEST + UP_T_FREAD);
    if (fl) {
        o2n_up_fxaa_hdr_source((uint16_t *)up_cpu(UP_O_TEST + UP_T_FSRC));
        for (uint32_t i = 0; i < N * N * 4u; i++) {
            ((uint16_t *)fill)[i] = O2N_UP_HDR_MARKER;
        }
    } else {
        o2n_up_fxaa_source((uint32_t *)up_cpu(UP_O_TEST + UP_T_FSRC));
        for (uint32_t i = 0; i < N * N; i++) {
            ((uint32_t *)fill)[i] = O2N_UP_TEST_MARKER;
        }
    }
    memset(read, 0, N * N * bytes);
    uint32_t s = up_take();
    up_cmd_mark(s);
    DkCmdBuf cb = g_up.cb;
    DkImageRect r = {0, 0, 0, N, N, 1};
    DkCopyBuf cs = {up_gpu(UP_O_TEST + UP_T_FSRC), 0, 0};
    DkCopyBuf cf = {up_gpu(UP_O_TEST + UP_T_FFILL), 0, 0};
    DkCopyBuf cr = {up_gpu(UP_O_TEST + UP_T_FREAD), 0, 0};
    dkCmdBufCopyBufferToImage(cb, &cs, &vs, &r, 0);
    dkCmdBufCopyBufferToImage(cb, &cf, &vd, &r, 0);
    up_descriptors(s, &vs, NULL, NULL, NULL);
    O2nUpRect all = {0, 0, N, N};
    g_up.tm = fl;
    up_fxaa(s, N, N, all, &vd, N, all);
    g_up.tm = false;
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    dkCmdBufCopyImageToBuffer(cb, &vd, &r, &cr, 0);
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_L2Cache);
    dkCmdBufSignalFence(cb, &g_up.fence[s], true);
    g_up.armed[s] = true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    dkQueueSubmitCommands(g_up.q, dkCmdBufFinishList(cb));
    dkQueueFlush(g_up.q);
    up_cmd_measure(s);
    if (dkFenceWait(&g_up.fence[s], UP_TEST_WAIT_NS) != DkResult_Success) {
        g_up.stuck = true; /* the queue may still run: its memory stays */
        return UINT32_MAX;
    }
    g_up.armed[s] = false;
    uint32_t bad = fl ? o2n_up_fxaa_hdr_check((const uint16_t *)read, blended, first)
                      : o2n_up_fxaa_check((const uint32_t *)read, blended, first);
    dkMemBlockDestroy(mem);
    return bad;
}

/* The self-check: the orientation that passes, or false. The images are
   freed unless the GPU did not finish. */
static bool up_selftest(void)
{
    const uint32_t ED = O2N_UP_EDGE_DST;
    DkImageLayout ls, ld, la, les, lem, lea;
    if (!up_layout(O2N_UP_TEST_SRC, O2N_UP_TEST_SRC, 0, DkImageFormat_RGBA8_Unorm, &ls) ||
        !up_layout(O2N_UP_TEST_DST, O2N_UP_TEST_DST, DkImageFlags_UsageRender,
                   DkImageFormat_RGBA8_Unorm, &ld) ||
        !up_layout(O2N_UP_TEST_DST, O2N_UP_TEST_DST, DkImageFlags_UsageRender,
                   DkImageFormat_RGBA16_Float, &la) ||
        !up_layout(O2N_UP_EDGE_SRC, O2N_UP_EDGE_SRC, 0, DkImageFormat_RGBA8_Unorm, &les) ||
        !up_layout(ED, ED, DkImageFlags_UsageRender, DkImageFormat_RGBA8_Unorm, &lem) ||
        !up_layout(ED + 2u, ED + 2u, DkImageFlags_UsageRender, DkImageFormat_RGBA16_Float,
                   &lea)) {
        O2N_ERR("NVN: upscale: the self-check's images cannot be laid out; the present keeps the "
                "2D engine's stretch");
        return false;
    }
    uint32_t ad = dkImageLayoutGetAlignment(&ld), aa = dkImageLayoutGetAlignment(&la);
    uint32_t o_dst = up_align((uint32_t)dkImageLayoutGetSize(&ls), ad);
    uint32_t o_mid = up_align(o_dst + (uint32_t)dkImageLayoutGetSize(&ld), ad);
    uint32_t o_ana = up_align(o_mid + (uint32_t)dkImageLayoutGetSize(&ld), aa);
    uint32_t o_es = up_align(o_ana + (uint32_t)dkImageLayoutGetSize(&la),
                             dkImageLayoutGetAlignment(&les));
    uint32_t o_em = up_align(o_es + (uint32_t)dkImageLayoutGetSize(&les),
                             dkImageLayoutGetAlignment(&lem));
    uint32_t o_ea = up_align(o_em + (uint32_t)dkImageLayoutGetSize(&lem),
                             dkImageLayoutGetAlignment(&lea));
    uint32_t size = up_align(o_ea + (uint32_t)dkImageLayoutGetSize(&lea), DK_MEMBLOCK_ALIGNMENT);
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, g_nvn.dev, size);
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    DkMemBlock mem = o2n_nvn_memblock(&mm);
    if (!mem) {
        O2N_ERR("NVN: upscale: no memory for the self-check (0x%x bytes); the present keeps the "
                "2D engine's stretch",
                size);
        return false;
    }
    DkImage is, id, im, ia, ies, iem, iea;
    dkImageInitialize(&is, &ls, mem, 0);
    dkImageInitialize(&id, &ld, mem, o_dst);
    dkImageInitialize(&im, &ld, mem, o_mid);
    dkImageInitialize(&ia, &la, mem, o_ana);
    dkImageInitialize(&ies, &les, mem, o_es);
    dkImageInitialize(&iem, &lem, mem, o_em);
    dkImageInitialize(&iea, &lea, mem, o_ea);
    DkImageView vs, vd, vm, va, ves, vem, vea;
    dkImageViewDefaults(&vs, &is);
    dkImageViewDefaults(&vd, &id);
    dkImageViewDefaults(&vm, &im);
    dkImageViewDefaults(&va, &ia);
    dkImageViewDefaults(&ves, &ies);
    dkImageViewDefaults(&vem, &iem);
    dkImageViewDefaults(&vea, &iea);
    o2n_up_test_source((uint32_t *)up_cpu(UP_O_TEST + UP_T_SRC));
    o2n_up_edge_source((uint32_t *)up_cpu(UP_O_TEST + UP_T_ESRC));
    /* Untouched first, then the window's rows from the last row (both),
       then one of the two alone. FSR 1 needs the edge check too: in the
       quadrants, a wrong fragment orientation in EASU and again in RCAS
       can cancel out; in its result alone, it cannot. */
    static const bool k_try[4][2] = {{false, false}, {true, true}, {true, false}, {false, true}};
    uint32_t bad[4] = {0}, first[4] = {0}, eoff[4] = {0}, eworst = 0, last = 0;
    /* The FXAA check's wrong and blended texels, the last time it ran. */
    uint32_t fbad = 0, fblend = 0, ffirst = 0;
    bool passed = false, stuck = false, fsr = g_up.mode == O2N_UP_FSR1, fran = false;
    bool base = false; /* an orientation passed the checks before FXAA's */
    for (uint32_t i = 0; i < 4 && !passed && !stuck; i++) {
        last = i;
        g_up.flip_window = k_try[i][0];
        g_up.flip_frag = k_try[i][1];
        bad[i] = up_test_once(&vs, &vd, &vm, &va, &first[i]);
        stuck = bad[i] == UINT32_MAX;
        if (fsr && bad[i] == 0) {
            uint32_t w = 0;
            eoff[i] = up_edge_once(&ves, &vem, &vea, &w);
            stuck = eoff[i] == UINT32_MAX;
            eworst = w > eworst ? w : eworst;
        }
        passed = !stuck && bad[i] == 0 && eoff[i] <= O2N_UP_EDGE_ALLOW;
        base = base || passed;
        if (passed && g_up.fxaa) {
            fran = true;
            fbad = up_fxaa_once(false, &fblend, &ffirst);
            stuck = g_up.stuck;
            passed = !stuck && fbad == 0 && fblend >= O2N_UP_FXAA_BLEND;
        }
    }
    if (stuck) {
        O2N_ERR("NVN: upscale: the self-check's GPU work did not finish in %u ms; the present "
                "keeps the 2D engine's stretch",
                (unsigned)(UP_TEST_WAIT_NS / 1000000));
        g_up.stuck = true; /* the queue may still run: its memory stays */
        return false;
    }
    const char *wrows = g_up.flip_window ? "from the last" : "from the first";
    const char *frows = g_up.flip_frag ? "from the last" : "from the first";
    if (passed && fsr) {
        O2N_INFO("NVN: upscale: %s self-check passed (window rows %s, fragment rows %s; edge "
                 "check: %u colour values more than %u levels off, at most %u allowed; command "
                 "memory used: at most %u of %u bytes)",
                 up_label(), wrows, frows, eoff[last], O2N_UP_EDGE_TOL, O2N_UP_EDGE_ALLOW,
                 g_up.cmd_max, UP_CMD_SIZE);
    } else if (passed) {
        O2N_INFO("NVN: upscale: %s self-check passed (window rows %s, fragment rows %s; command "
                 "memory used: at most %u of %u bytes)",
                 up_label(), wrows, frows, g_up.cmd_max, UP_CMD_SIZE);
    } else if (!base) {
        const uint32_t *read = (const uint32_t *)up_cpu(UP_O_TEST + UP_T_READ);
        O2N_ERR("NVN: upscale: %s self-check failed in every orientation (wrong texels %u, %u, "
                "%u, %u; edge check: colour values off %u, %u, %u, %u, the most by %u levels; "
                "last try's first wrong texel at %u,%u = %08x); the present keeps the 2D "
                "engine's stretch",
                up_label(), bad[0], bad[1], bad[2], bad[3], eoff[0], eoff[1], eoff[2], eoff[3],
                eworst, first[3] % O2N_UP_TEST_DST, first[3] / O2N_UP_TEST_DST, read[first[3]]);
    }
    if (fran && passed) {
        O2N_INFO("NVN: upscale: FXAA check passed (%u texels blended, at least %u needed)", fblend,
                 O2N_UP_FXAA_BLEND);
    } else if (fran && fbad == UINT32_MAX) {
        O2N_ERR("NVN: upscale: FXAA check could not run (no memory, or the GPU work did not "
                "finish); the filtered copy stays");
    } else if (fran) {
        O2N_ERR("NVN: upscale: FXAA check failed (%u wrong texels, the first at %u,%u; %u "
                "blended, at least %u needed); the filtered copy stays",
                fbad, ffirst % O2N_UP_FXAA_N, ffirst / O2N_UP_FXAA_N, fblend, O2N_UP_FXAA_BLEND);
    }
    dkMemBlockDestroy(mem);
    return passed;
}

/* Queue, shaders, data block and states; then the self-check (with the
   FXAA check when fxaa is set: FXAA before the scene upscale). */
static bool up_setup(uint32_t mode, bool fxaa)
{
    g_up.mode = mode;
    g_up.fxaa = fxaa;
    DkDevice dev = g_nvn.dev;
    const struct {
        const uint8_t *data;
        uint32_t size;
    } k_mods[SH_COUNT] = {
        {upscale_vsh_dksh, upscale_vsh_dksh_size},
        {upsharp_fsh_dksh, upsharp_fsh_dksh_size},
        {upeasu_fsh_dksh, upeasu_fsh_dksh_size},
        {uprcas_fsh_dksh, uprcas_fsh_dksh_size},
        {upeasa_fsh_dksh, upeasa_fsh_dksh_size},
        {upfxaa_fsh_dksh, upfxaa_fsh_dksh_size},
        {upsharptm_fsh_dksh, upsharptm_fsh_dksh_size},
        {upeasutm_fsh_dksh, upeasutm_fsh_dksh_size},
        {uprcastm_fsh_dksh, uprcastm_fsh_dksh_size},
        {upeasatm_fsh_dksh, upeasatm_fsh_dksh_size},
        {upfxaatm_fsh_dksh, upfxaatm_fsh_dksh_size},
    };
    uint32_t ctl[SH_COUNT], csz[SH_COUNT], off[SH_COUNT], total = 0;
    for (uint32_t i = 0; i < SH_COUNT; i++) {
        uint32_t h[4];
        memcpy(h, k_mods[i].data, sizeof(h));
        if (h[0] != 0x48534B44u || (uint64_t)h[2] + h[3] > k_mods[i].size || !h[3]) {
            O2N_ERR("NVN: upscale: built-in shader %u is not a DKSH module", i);
            return false;
        }
        ctl[i] = h[2];
        csz[i] = h[3];
        off[i] = total;
        total = up_align(total + h[3], DK_SHADER_CODE_ALIGNMENT);
    }
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, dev,
                            up_align(total + DK_SHADER_CODE_UNUSABLE_SIZE, DK_MEMBLOCK_ALIGNMENT));
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
    g_up.code = o2n_nvn_memblock(&mm);
    dkMemBlockMakerDefaults(&mm, dev, UP_DATA_SIZE);
    g_up.data = g_up.code ? o2n_nvn_memblock(&mm) : NULL;
    if (!g_up.data) {
        O2N_ERR("NVN: upscale: memory blocks (code 0x%x, data 0x%x): failed", total, UP_DATA_SIZE);
        if (g_up.code) {
            dkMemBlockDestroy(g_up.code);
            g_up.code = NULL;
        }
        return false;
    }
    uint8_t *code = dkMemBlockGetCpuAddr(g_up.code);
    uint32_t e0 = o2n_nvn_dk_errors();
    for (uint32_t i = 0; i < SH_COUNT; i++) {
        memcpy(code + off[i], k_mods[i].data + ctl[i], csz[i]);
        DkShaderMaker sm;
        dkShaderMakerDefaults(&sm, g_up.code, off[i]);
        sm.control = k_mods[i].data;
        dkShaderInitialize(&g_up.sh[i], &sm);
        if (o2n_nvn_dk_errors() != e0 || !dkShaderIsValid(&g_up.sh[i])) {
            O2N_ERR("NVN: upscale: deko3d refused built-in shader %u", i);
            return false;
        }
    }
    memset(dkMemBlockGetCpuAddr(g_up.data), 0, UP_DATA_SIZE);
    DkQueueMaker qm;
    dkQueueMakerDefaults(&qm, dev);
    qm.flags = DkQueueFlags_Graphics | DkQueueFlags_MediumPrio | DkQueueFlags_DisableZcull;
    g_up.q = dkQueueCreate(&qm);
    DkCmdBufMaker cbm;
    dkCmdBufMakerDefaults(&cbm, dev);
    g_up.cb = g_up.q ? dkCmdBufCreate(&cbm) : NULL;
    if (!g_up.cb || o2n_nvn_dk_errors() != e0) {
        O2N_ERR("NVN: upscale: queue or command buffer: failed");
        return false;
    }
    dkRasterizerStateDefaults(&g_up.rs);
    g_up.rs.cullMode = DkFace_None;
    dkColorStateDefaults(&g_up.cs);
    dkColorWriteStateDefaults(&g_up.cws);
    dkDepthStencilStateDefaults(&g_up.ds);
    g_up.ds.depthTestEnable = false;
    g_up.ds.depthWriteEnable = false;
    return up_selftest();
}

/* FSR 1's intermediate, the swapchain images' size (a crop is never
   larger), and its edge analysis, a texel more each side: made once, in
   one block. */
static bool up_mid(uint32_t w, uint32_t h, uint32_t aw, uint32_t ah)
{
    if (g_up.mid_mem) {
        return w <= g_up.mid_w && h <= g_up.mid_h && aw <= g_up.ana_w && ah <= g_up.ana_h;
    }
    DkImageLayout l, la;
    /* The 2D engine too: the scene upscaler copies the scene into it. */
    if (!up_layout(w, h, DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine,
                   DkImageFormat_RGBA8_Unorm, &l) ||
        !up_layout(aw, ah, DkImageFlags_UsageRender, DkImageFormat_RGBA16_Float,
                   &la)) {
        return false;
    }
    uint32_t o_ana = up_align(up_align((uint32_t)dkImageLayoutGetSize(&l),
                                       dkImageLayoutGetAlignment(&l)),
                              dkImageLayoutGetAlignment(&la));
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, g_nvn.dev,
                            up_align(o_ana + (uint32_t)dkImageLayoutGetSize(&la),
                                     DK_MEMBLOCK_ALIGNMENT));
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    g_up.mid_mem = o2n_nvn_memblock(&mm);
    if (!g_up.mid_mem) {
        O2N_ERR("NVN: upscale: no memory for FSR 1's %ux%u intermediate; the present keeps the "
                "2D engine's stretch",
                w, h);
        return false;
    }
    dkImageInitialize(&g_up.mid, &l, g_up.mid_mem, 0);
    dkImageInitialize(&g_up.ana, &la, g_up.mid_mem, o_ana);
    g_up.ana_w=aw; g_up.ana_h=ah;
    O2N_INFO("P316: edge %ux%u mid %ux%u",aw,ah,w,h);
    g_up.mid_w = w;
    g_up.mid_h = h;
    O2N_INFO("NVN: upscale: FSR 1's intermediate is %ux%u, with its edge analysis %u KiB", w, h,
             (unsigned)(dkMemBlockGetSize(g_up.mid_mem) >> 10));
    return true;
}

/* The passes' GPU time, from slice s's timestamps (its work is done). */
static void up_timing(uint32_t s, O2nUpRect src, O2nUpRect dst)
{
    const volatile uint64_t *ts = (const volatile uint64_t *)up_cpu(s * UP_SLICE + UP_O_TS);
    uint64_t a = ts[1], e = ts[3];
    if (a && e > a) {
        g_up.ticks += e - a;
        g_up.timed++;
        g_up.w_ticks += e - a;
        g_up.w_timed++;
    }
    /* After 64 presents, then at 1024, 8192 and every 65536 after. */
    uint64_t p = g_up.presents;
    bool line = p == 64 || p == 1024 || p == 8192 || (p && (p & 0xFFFFu) == 0);
    if (line && g_up.timed && g_up.lines < 32) {
        g_up.lines++;
        uint64_t us = g_up.ticks * 625u / 384u / 1000u / g_up.timed;
        O2N_INFO("NVN: upscale: %s from %ux%u to %ux%u: %lu.%02lu ms of GPU time a present "
                 "(%u presents measured)",
                 up_label(), src.w, src.h, dst.w, dst.h, (unsigned long)(us / 1000),
                 (unsigned long)(us % 1000 / 10), g_up.timed);
        g_up.ticks = 0;
        g_up.timed = 0;
    }
}

/* An upscale from crop to dst, for this summary's line. */
static void up_note(O2nUpRect crop, O2nUpRect dst)
{
    uint64_t px = (uint64_t)crop.w * crop.h;
    if (!g_up.w_n || px < (uint64_t)g_up.w_min_w * g_up.w_min_h) {
        g_up.w_min_w = crop.w;
        g_up.w_min_h = crop.h;
    }
    if (!g_up.w_n || px > (uint64_t)g_up.w_max_w * g_up.w_max_h) {
        g_up.w_max_w = crop.w;
        g_up.w_max_h = crop.h;
    }
    g_up.w_n++;
    g_up.w_sw += crop.w;
    g_up.w_sh += crop.h;
    g_up.w_dst_w = dst.w;
    g_up.w_dst_h = dst.h;
}

void o2n_up_window_log(uint64_t frames)
{
    if (!g_up.w_n || !frames) {
        return;
    }
    uint64_t n = g_up.w_n;
    uint64_t us = g_up.w_timed ? g_up.w_ticks * 625u / 384u / 1000u / g_up.w_timed : 0;
    O2N_INFO("frame pacing: upscale: %s %lu times (%lu.%lu a frame) from %ux%u to %ux%u (on "
             "average %lux%lu) to %ux%u; %lu.%02lu ms of GPU time each (%u measured)",
             up_label(), (unsigned long)n, (unsigned long)(n / frames),
             (unsigned long)(n * 10 / frames % 10), g_up.w_min_w, g_up.w_min_h, g_up.w_max_w,
             g_up.w_max_h, (unsigned long)(g_up.w_sw / n), (unsigned long)(g_up.w_sh / n),
             g_up.w_dst_w, g_up.w_dst_h, (unsigned long)(us / 1000),
             (unsigned long)(us % 1000 / 10), g_up.w_timed);
    g_up.w_n = g_up.w_sw = g_up.w_sh = g_up.w_ticks = 0;
    g_up.w_timed = 0;
}

bool o2n_up_wants(uint32_t mode, O2nUpRect src, O2nUpRect dst, uint32_t nvn_format)
{
    if (mode == O2N_UP_NONE || mode >= O2N_UP_COUNT || (g_up.tried && !g_up.ready)) {
        return false;
    }
#ifndef O2N_UAM_PATCHED
    /* Built with the stock uam (app/Makefile): its shaders cannot be
       trusted with texture-heavy passes. */
    if (!g_up.tried) {
        g_up.tried = true;
        O2N_ERR("NVN: upscale: this runtime was built without Ounce2NX's uam (make "
                "shader-tools); the present keeps the 2D engine's stretch");
    }
    return false;
#endif
    if (src.w >= dst.w && src.h >= dst.h) {
        return false; /* nothing to upscale */
    }
    if (!up_format_ok(nvn_format)) {
        static bool told;
        if (!told) {
            told = true;
            O2N_INFO("NVN: upscale: window texture format 0x%x is not one the passes read; the "
                     "present keeps the 2D engine's stretch for it",
                     nvn_format);
        }
        return false;
    }
    return true;
}

void o2n_up_failed(void)
{
    g_up.tried = true;
    g_up.ready = false;
}

bool o2n_up_present(uint32_t mode, const DkFence *before, const DkImage *src,
                    uint32_t src_nvn_format, uint32_t tex_w, uint32_t tex_h, O2nUpRect crop,
                    const DkImage *target, uint32_t target_w, uint32_t target_h, O2nUpRect dst,
                    DkFence *done)
{
    if (!g_up.tried) {
        g_up.tried = true;
        g_up.ready = up_setup(mode, false);
    }
    if (!g_up.ready || mode != g_up.mode) {
        return false;
    }
    if (mode == O2N_UP_FSR1 && !up_mid(target_w,target_h,target_w+2,target_h+2)) {
        return false;
    }
    if (dst.x + dst.w > target_w || dst.y + dst.h > target_h || !crop.w || !crop.h) {
        return false;
    }
    uint32_t s = up_take();
    if (g_up.presents) {
        /* This slice's last present is done: its timing is known. */
        up_timing(s, crop, dst);
    } else {
        up_cmd_mark(s);
    }
    g_up.presents++;
    DkCmdBuf cb = g_up.cb;
    dkCmdBufWaitFence(cb, (DkFence *)before);
    DkImageView sv, tv, mv, av;
    dkImageViewDefaults(&sv, src);
    sv.format = nvn_window_raw_format(src_nvn_format); /* the bytes as they are, like the copy */
    dkImageViewDefaults(&tv, target);
    bool fsr = mode == O2N_UP_FSR1;
    if (fsr) {
        dkImageViewDefaults(&mv, &g_up.mid);
        dkImageViewDefaults(&av, &g_up.ana);
    }
    up_descriptors(s, &sv, fsr ? &mv : NULL, fsr ? &av : NULL, NULL);
    volatile uint64_t *ts = (volatile uint64_t *)up_cpu(s * UP_SLICE + UP_O_TS);
    ts[0] = ts[1] = ts[2] = ts[3] = 0;
    dkCmdBufReportCounter(cb, DkCounter_Timestamp, up_gpu(s * UP_SLICE + UP_O_TS));
    up_record(s, tex_w, tex_h, crop, &tv, target_h, dst, fsr ? &mv : NULL, g_up.mid_w,
              g_up.mid_h, fsr ? &av : NULL, g_up.ana_w, g_up.ana_h);
    dkCmdBufReportCounter(cb, DkCounter_Timestamp, up_gpu(s * UP_SLICE + UP_O_TS + 16));
    dkCmdBufSignalFence(cb, done, true);
    dkCmdBufSignalFence(cb, &g_up.fence[s], false);
    g_up.armed[s] = true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    dkQueueSubmitCommands(g_up.q, dkCmdBufFinishList(cb));
    dkQueueFlush(g_up.q);
    up_note(crop, dst);
    if (g_up.presents == 1) {
        up_cmd_measure(s);
        O2N_INFO("NVN: upscale: %s from %ux%u (of a %ux%u texture) to %ux%u on its own queue "
                 "(command memory used: at most %u of %u bytes)",
                 o2n_up_label(mode), crop.w, crop.h, tex_w, tex_h, dst.w, dst.h, g_up.cmd_max,
                 UP_CMD_SIZE);
    }
    return true;
}

static bool up_fx(uint32_t w, uint32_t h, bool fl);

bool o2n_up_scene_ready(uint32_t mode, bool fxaa, uint32_t nvn_format, uint32_t w, uint32_t h)
{
    if ((mode == O2N_UP_NONE && !fxaa) || mode >= O2N_UP_COUNT || (g_up.tried && !g_up.ready)) {
        return false;
    }
#ifndef O2N_UAM_PATCHED
    if (!g_up.tried) {
        g_up.tried = true;
        O2N_ERR("NVN: upscale: this runtime was built without Ounce2NX's uam (make "
                "shader-tools); the game's own stretch of its scene stays");
    }
    return false;
#endif
    /* RGBA8 and its sRGB form: the passes read and write the bytes as they
       are (an RGBA8 view), so they work on the encoded values, as FSR 1
       expects, and the intermediate keeps their precision. */
    if (nvn_format != 0x25 && nvn_format != 0x38) {
        static bool told;
        if (!told) {
            told = true;
            O2N_INFO("NVN: upscale: the game stretches its scene into a target of format 0x%x, "
                     "not one the scene upscaler takes; its own stretch stays",
                     nvn_format);
        }
        return false;
    }
    if (!g_up.tried) {
        g_up.tried = true;
        g_up.ready = up_setup(mode, fxaa);
    }
    /* FSR 1 after FXAA reads FXAA's result from a target of its own (EASU
       writes the intermediate); the one-pass upscalers read it from the
       intermediate. */
    return g_up.ready && !g_up.stuck && up_same(mode, fxaa) && ((mode==O2N_UP_SHARP && !fxaa) ? up_mid(sf_graphics.width,sf_graphics.height,sf_graphics.width+2,sf_graphics.height+2) : up_mid(w,h,sf_graphics.width+2,sf_graphics.height+2)) &&
           (!fxaa || mode != O2N_UP_FSR1 || up_fx(w, h, false));
}

bool o2n_up_scene(uint32_t mode, bool fxaa, const DkFence *before, const DkImage *img,
                  uint32_t w, uint32_t h, O2nUpRect vr, DkFence *done)
{
    extern bool sf_intro_filter(void);
    bool intro=mode==O2N_UP_FSR1 && !fxaa && w==1920 && h==1080 &&
        vr.w>=sf_graphics.min_w && vr.w<=sf_graphics.width && vr.h>=sf_graphics.min_h && vr.h<=sf_graphics.height && sf_intro_filter();
    bool fsr = mode == O2N_UP_FSR1 && !intro;
    if (!g_up.ready || mode != g_up.mode || fxaa != g_up.fxaa || g_up.stuck || !g_up.mid_mem ||
        (fsr && (vr.w+2u>g_up.ana_w || vr.h+2u>g_up.ana_h)) ||
        (fsr || fxaa ? (w > g_up.mid_w || h > g_up.mid_h) : (vr.w > g_up.mid_w || vr.h > g_up.mid_h)) || !vr.w || !vr.h || vr.x + vr.w > w || vr.y + vr.h > h ||
        (fxaa && fsr && (!g_up.fx_mem || w > g_up.fx_w || h > g_up.fx_h || g_up.fx_fl))) {
        return false;
    }
    /* Where the viewport put the scene in memory: the self-check found
       which way the window's rows run. */
    O2nUpRect crop = o2n_up_window_rect(vr, h, g_up.flip_window);
    O2nUpRect dst = {0, 0, w, h};
    uint32_t s = up_take();
    if (g_up.presents) {
        up_timing(s, crop, dst);
    } else {
        up_cmd_mark(s);
    }
    g_up.presents++;
    DkCmdBuf cb = g_up.cb;
    dkCmdBufWaitFence(cb, (DkFence *)before);
    DkImageView tv, mv, av, xv;
    dkImageViewDefaults(&tv, img);
    tv.format = DkImageFormat_RGBA8_Unorm;
    dkImageViewDefaults(&mv, &g_up.mid);
    dkImageViewDefaults(&av, &g_up.ana);
    volatile uint64_t *ts = (volatile uint64_t *)up_cpu(s * UP_SLICE + UP_O_TS);
    ts[0] = ts[1] = ts[2] = ts[3] = 0;
    dkCmdBufReportCounter(cb, DkCounter_Timestamp, up_gpu(s * UP_SLICE + UP_O_TS));
    O2nUpRect fr = {0, 0, crop.w, crop.h}; /* FXAA's result, in the corner */
    if (fxaa && fsr) {
        /* FXAA from the scene into its own target, EASU from there into the
           intermediate, RCAS from there over the whole target. */
        dkImageViewDefaults(&xv, &g_up.fx);
        up_descriptors(s, &xv, &mv, &av, &tv);
        up_fxaa(s, w, h, crop, &xv, g_up.fx_h, fr);
        up_record(s, g_up.fx_w, g_up.fx_h, fr, &tv, h, dst, &mv, g_up.mid_w, g_up.mid_h, &av,
                  g_up.ana_w, g_up.ana_h);
    } else if (fxaa) {
        /* FXAA from the scene into the intermediate (in place of the copy
           below), then the one pass from there over the whole target. */
        up_descriptors(s, &mv, NULL, NULL, &tv);
        up_fxaa(s, w, h, crop, &mv, g_up.mid_h, fr);
        up_record(s, g_up.mid_w, g_up.mid_h, fr, &tv, h, dst, NULL, 0, 0, NULL, 0, 0);
    } else if (fsr) {
        /* EASU from the scene into the intermediate, RCAS from there over
           the whole target. */
        up_descriptors(s, &tv, &mv, &av, NULL);
        up_record(s, w, h, crop, &tv, h, dst, &mv, g_up.mid_w, g_up.mid_h, &av, g_up.ana_w,
                  g_up.ana_h);
    } else {
        /* One pass: it cannot read the image it writes, so the scene is
           copied into the intermediate first (up_record's barrier waits for
           the copy). */
        DkImageRect from = {crop.x, crop.y, 0, crop.w, crop.h, 1};
        DkImageRect to = {0, 0, 0, crop.w, crop.h, 1};
        dkCmdBufCopyImage(cb, &tv, &from, &mv, &to, 0);
        O2nUpRect c2 = {0, 0, crop.w, crop.h};
        up_descriptors(s, &mv, NULL, NULL, NULL);
        up_record(s, g_up.mid_w, g_up.mid_h, c2, &tv, h, dst, NULL, 0, 0, NULL, 0, 0);
    }
    dkCmdBufReportCounter(cb, DkCounter_Timestamp, up_gpu(s * UP_SLICE + UP_O_TS + 16));
    dkCmdBufSignalFence(cb, done, true);
    dkCmdBufSignalFence(cb, &g_up.fence[s], false);
    g_up.armed[s] = true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    dkQueueSubmitCommands(g_up.q, dkCmdBufFinishList(cb));
    dkQueueFlush(g_up.q);
    up_note(crop, dst);
    if (g_up.presents == 1) {
        up_cmd_measure(s);
        O2N_INFO("NVN: upscale: %s from the scene's %ux%u (at %u,%u) to the game's %ux%u target "
                 "on its own queue (command memory used: at most %u of %u bytes)",
                 up_label(), crop.w, crop.h, crop.x, crop.y, w, h, g_up.cmd_max,
                 UP_CMD_SIZE);
    }
    return true;
}

/* --- the copy upscaler: the DLSS stand-in's copy, a game's copy into its
   window ------------------------------------------------------------------ */

static bool up_float_format(uint32_t f)
{
    return f == 0x29 || f == 0x3F; /* RGBA16F, RG11B10F */
}

static bool up_byte_format(uint32_t f)
{
    return f == 0x25 || f == 0x38; /* RGBA8 and its sRGB form */
}

/* The DLSS stand-in's FSR 1 intermediate (RGBA16F, the largest output so
   far) and its analysis, a texel more each side, in one block. A larger
   output (the boot self-test's comes first and is small) makes it again
   once this queue is idle. */
static bool up_fmid(uint32_t w, uint32_t h)
{
    if (g_up.fmid_mem && w <= g_up.fmid_w && h <= g_up.fmid_h) {
        return true;
    }
    if (g_up.fmid_failed) {
        return false; /* told once */
    }
    if (g_up.fmid_mem) {
        w = w > g_up.fmid_w ? w : g_up.fmid_w;
        h = h > g_up.fmid_h ? h : g_up.fmid_h;
        dkQueueWaitIdle(g_up.q);
        dkMemBlockDestroy(g_up.fmid_mem);
        g_up.fmid_mem = NULL;
        g_up.fmid_w = g_up.fmid_h = 0;
    }
    DkImageLayout l, la;
    if (!up_layout(w, h, DkImageFlags_UsageRender, DkImageFormat_RGBA16_Float, &l) ||
        !up_layout(w + 2u, h + 2u, DkImageFlags_UsageRender, DkImageFormat_RGBA16_Float, &la)) {
        g_up.fmid_failed = true;
        O2N_ERR("NVN: upscale: the copy upscaler's %ux%u FSR 1 intermediate cannot be laid out; "
                "it keeps its filtered copy",
                w, h);
        return false;
    }
    uint32_t o_ana = up_align(up_align((uint32_t)dkImageLayoutGetSize(&l),
                                       dkImageLayoutGetAlignment(&l)),
                              dkImageLayoutGetAlignment(&la));
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, g_nvn.dev,
                            up_align(o_ana + (uint32_t)dkImageLayoutGetSize(&la),
                                     DK_MEMBLOCK_ALIGNMENT));
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    g_up.fmid_mem = o2n_nvn_memblock(&mm);
    if (!g_up.fmid_mem) {
        g_up.fmid_failed = true;
        O2N_ERR("NVN: upscale: no memory for the copy upscaler's %ux%u FSR 1 intermediate; it "
                "keeps its filtered copy",
                w, h);
        return false;
    }
    dkImageInitialize(&g_up.fmid, &l, g_up.fmid_mem, 0);
    dkImageInitialize(&g_up.fana, &la, g_up.fmid_mem, o_ana);
    g_up.fmid_w = w;
    g_up.fmid_h = h;
    O2N_INFO("NVN: upscale: the copy upscaler's FSR 1 intermediate is %ux%u (RGBA16F), with "
             "its edge analysis %u KiB",
             w, h, (unsigned)(dkMemBlockGetSize(g_up.fmid_mem) >> 10));
    return true;
}

/* FXAA's result, which the upscale then reads: at least
   w x h (the input's size; the largest so far), RGBA16F for float colour
   (fl), else RGBA8. A larger input or the other kind makes it again once
   this queue is idle. */
static bool up_fx(uint32_t w, uint32_t h, bool fl)
{
    if (g_up.fx_mem && w <= g_up.fx_w && h <= g_up.fx_h && fl == g_up.fx_fl) {
        return true;
    }
    if (g_up.fx_failed) {
        return false; /* told once */
    }
    if (g_up.fx_mem) {
        if (fl == g_up.fx_fl) {
            w = w > g_up.fx_w ? w : g_up.fx_w;
            h = h > g_up.fx_h ? h : g_up.fx_h;
        }
        dkQueueWaitIdle(g_up.q);
        dkMemBlockDestroy(g_up.fx_mem);
        g_up.fx_mem = NULL;
        g_up.fx_w = g_up.fx_h = 0;
    }
    DkImageLayout l;
    if (!up_layout(w, h, DkImageFlags_UsageRender,
                   fl ? DkImageFormat_RGBA16_Float : DkImageFormat_RGBA8_Unorm, &l)) {
        g_up.fx_failed = true;
        O2N_ERR("NVN: upscale: the copy upscaler's %ux%u FXAA target cannot be laid out; it keeps "
                "its filtered copy",
                w, h);
        return false;
    }
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, g_nvn.dev,
                            up_align((uint32_t)dkImageLayoutGetSize(&l), DK_MEMBLOCK_ALIGNMENT));
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    g_up.fx_mem = o2n_nvn_memblock(&mm);
    if (!g_up.fx_mem) {
        g_up.fx_failed = true;
        O2N_ERR("NVN: upscale: no memory for the copy upscaler's %ux%u FXAA target; it keeps its "
                "filtered copy",
                w, h);
        return false;
    }
    dkImageInitialize(&g_up.fx, &l, g_up.fx_mem, 0);
    g_up.fx_w = w;
    g_up.fx_h = h;
    g_up.fx_fl = fl;
    O2N_INFO("NVN: upscale: the FXAA target is %ux%u (%s, %u KiB)", w, h,
             fl ? "RGBA16F" : "RGBA8", (unsigned)(dkMemBlockGetSize(g_up.fx_mem) >> 10));
    return true;
}

/* The float check (o2n/upscale.h), with the orientation the self-check
   found: 0 passed, else the wrong texels (UINT32_MAX: the GPU did not
   finish or the images could not be made). */
static uint32_t up_hdr_once(uint32_t *first)
{
    DkImageLayout ls, ld;
    if (!up_layout(O2N_UP_TEST_SRC, O2N_UP_TEST_SRC, 0, DkImageFormat_RGBA16_Float, &ls) ||
        !up_layout(O2N_UP_TEST_DST, O2N_UP_TEST_DST, DkImageFlags_UsageRender,
                   DkImageFormat_RGBA16_Float, &ld)) {
        return UINT32_MAX;
    }
    uint32_t ad = dkImageLayoutGetAlignment(&ld);
    uint32_t o_dst = up_align((uint32_t)dkImageLayoutGetSize(&ls), ad);
    uint32_t o_mid = up_align(o_dst + (uint32_t)dkImageLayoutGetSize(&ld), ad);
    uint32_t o_ana = up_align(o_mid + (uint32_t)dkImageLayoutGetSize(&ld), ad);
    uint32_t size = up_align(o_ana + (uint32_t)dkImageLayoutGetSize(&ld), DK_MEMBLOCK_ALIGNMENT);
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, g_nvn.dev, size);
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    DkMemBlock mem = o2n_nvn_memblock(&mm);
    if (!mem) {
        return UINT32_MAX;
    }
    DkImage is, id, im, ia;
    dkImageInitialize(&is, &ls, mem, 0);
    dkImageInitialize(&id, &ld, mem, o_dst);
    dkImageInitialize(&im, &ld, mem, o_mid);
    dkImageInitialize(&ia, &ld, mem, o_ana);
    DkImageView vs, vd, vm, va;
    dkImageViewDefaults(&vs, &is);
    dkImageViewDefaults(&vd, &id);
    dkImageViewDefaults(&vm, &im);
    dkImageViewDefaults(&va, &ia);
    o2n_up_hdr_source((uint16_t *)up_cpu(UP_O_TEST + UP_T_HSRC));
    uint16_t *fill = (uint16_t *)up_cpu(UP_O_TEST + UP_T_HFILL);
    uint16_t *read = (uint16_t *)up_cpu(UP_O_TEST + UP_T_HREAD);
    for (uint32_t i = 0; i < O2N_UP_TEST_DST * O2N_UP_TEST_DST * 4u; i++) {
        fill[i] = O2N_UP_HDR_MARKER;
        read[i] = 0;
    }
    uint32_t s = up_take();
    up_cmd_mark(s);
    DkCmdBuf cb = g_up.cb;
    DkImageRect rs = {0, 0, 0, O2N_UP_TEST_SRC, O2N_UP_TEST_SRC, 1};
    DkImageRect rd = {0, 0, 0, O2N_UP_TEST_DST, O2N_UP_TEST_DST, 1};
    DkCopyBuf cs = {up_gpu(UP_O_TEST + UP_T_HSRC), 0, 0};
    DkCopyBuf cf = {up_gpu(UP_O_TEST + UP_T_HFILL), 0, 0};
    DkCopyBuf cr = {up_gpu(UP_O_TEST + UP_T_HREAD), 0, 0};
    dkCmdBufCopyBufferToImage(cb, &cs, &vs, &rs, 0);
    dkCmdBufCopyBufferToImage(cb, &cf, &vd, &rd, 0);
    up_descriptors(s, &vs, &vm, &va, NULL);
    O2nUpRect crop = {O2N_UP_TEST_CROP_X, O2N_UP_TEST_CROP_Y, O2N_UP_TEST_CROP, O2N_UP_TEST_CROP};
    O2nUpRect r = {0, 0, O2N_UP_TEST_RECT, O2N_UP_TEST_RECT};
    g_up.tm = true;
    up_record(s, O2N_UP_TEST_SRC, O2N_UP_TEST_SRC, crop, &vd, O2N_UP_TEST_DST, r, &vm,
              O2N_UP_TEST_DST, O2N_UP_TEST_DST, &va, O2N_UP_TEST_DST, O2N_UP_TEST_DST);
    g_up.tm = false;
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    dkCmdBufCopyImageToBuffer(cb, &vd, &rd, &cr, 0);
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_L2Cache);
    dkCmdBufSignalFence(cb, &g_up.fence[s], true);
    g_up.armed[s] = true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    dkQueueSubmitCommands(g_up.q, dkCmdBufFinishList(cb));
    dkQueueFlush(g_up.q);
    up_cmd_measure(s);
    if (dkFenceWait(&g_up.fence[s], UP_TEST_WAIT_NS) != DkResult_Success) {
        g_up.stuck = true; /* the queue may still run: its memory stays */
        return UINT32_MAX;
    }
    g_up.armed[s] = false;
    uint32_t bad = o2n_up_hdr_check(read, first);
    dkMemBlockDestroy(mem);
    return bad;
}

bool o2n_up_dlss_ready(uint32_t mode, bool fxaa, uint32_t in_format, uint32_t out_format,
                       uint32_t w, uint32_t h, uint32_t fx_w, uint32_t fx_h)
{
    if ((mode == O2N_UP_NONE && !fxaa) || mode >= O2N_UP_COUNT || (g_up.tried && !g_up.ready)) {
        return false;
    }
#ifndef O2N_UAM_PATCHED
    if (!g_up.tried) {
        g_up.tried = true;
        O2N_ERR("NVN: upscale: this runtime was built without Ounce2NX's uam (make "
                "shader-tools); the filtered copy stays");
    }
    return false;
#endif
    bool fl = up_float_format(in_format) && up_float_format(out_format);
    if (!fl && !(up_byte_format(in_format) && up_byte_format(out_format))) {
        static bool told;
        if (!told) {
            told = true;
            O2N_INFO("NVN: upscale: a copy from format 0x%x to 0x%x, not a pair the "
                     "passes take (RGBA8, RGBA16F, RG11B10F); its filtered copy stays",
                     in_format, out_format);
        }
        return false;
    }
    if (!g_up.tried) {
        g_up.tried = true;
        g_up.ready = up_setup(mode, fxaa);
    }
    if (!g_up.ready || g_up.stuck || !up_same(mode, fxaa)) {
        return false;
    }
    if (fl && !g_up.hdr_tried) {
        g_up.hdr_tried = true;
        uint32_t first = 0, bad = up_hdr_once(&first);
        g_up.hdr_ok = bad == 0;
        if (g_up.hdr_ok) {
            O2N_INFO("NVN: upscale: %s float check passed (linear light through the tone map)",
                     o2n_up_label(mode));
        } else {
            O2N_ERR("NVN: upscale: %s float check failed (%s, first wrong texel at %u,%u); the "
                    "filtered copy stays for float colour",
                    o2n_up_label(mode), bad == UINT32_MAX ? "the GPU work did not run" : "wrong texels",
                    first % O2N_UP_TEST_DST, first / O2N_UP_TEST_DST);
        }
        if (g_up.hdr_ok && fxaa) {
            uint32_t blended = 0;
            bad = up_fxaa_once(true, &blended, &first);
            g_up.hdr_ok = bad == 0 && blended >= O2N_UP_FXAA_BLEND;
            if (g_up.hdr_ok) {
                O2N_INFO("NVN: upscale: FXAA float check passed (%u texels blended, at least %u "
                         "needed)",
                         blended, O2N_UP_FXAA_BLEND);
            } else if (bad == UINT32_MAX) {
                O2N_ERR("NVN: upscale: FXAA float check could not run (no memory, or the GPU work "
                        "did not finish); the filtered copy stays for float "
                        "colour");
            } else {
                O2N_ERR("NVN: upscale: FXAA float check failed (%u wrong texels, the first at "
                        "%u,%u; %u blended, at least %u needed); the filtered copy stays "
                        "for float colour",
                        bad, first % O2N_UP_FXAA_N, first / O2N_UP_FXAA_N, blended,
                        O2N_UP_FXAA_BLEND);
            }
        }
    }
    if ((fl && !g_up.hdr_ok) || g_up.stuck) {
        return false;
    }
    return (mode != O2N_UP_FSR1 || up_fmid(w, h)) && (!fxaa || !fx_w || up_fx(fx_w, fx_h, fl));
}

bool o2n_up_dlss(uint32_t mode, bool fxaa, const DkFence *before, const DkImage *in,
                 uint32_t in_format, uint32_t in_w, uint32_t in_h, O2nUpRect crop,
                 const DkImage *out, uint32_t out_format, uint32_t out_w, uint32_t out_h,
                 O2nUpRect dst, DkFence *done)
{
    bool fl = up_float_format(in_format);
    /* 1:1 (FXAA only, onto dst); else the upscale, after FXAA into g_up.fx
       (fx) when it is set up. */
    bool same = crop.w == dst.w && crop.h == dst.h;
    bool fsr = mode == O2N_UP_FSR1 && !same, fx = fxaa && !same;
    if (!g_up.ready || mode != g_up.mode || fxaa != g_up.fxaa || g_up.stuck ||
        (fl && !g_up.hdr_ok) || (same && !fxaa) || !crop.w || !crop.h || !dst.w || !dst.h ||
        crop.x + crop.w > in_w || crop.y + crop.h > in_h || dst.x + dst.w > out_w ||
        dst.y + dst.h > out_h || crop.w > dst.w || crop.h > dst.h ||
        (fsr && (!g_up.fmid_mem || dst.w > g_up.fmid_w || dst.h > g_up.fmid_h)) ||
        (fx && (!g_up.fx_mem || crop.w > g_up.fx_w || crop.h > g_up.fx_h || fl != g_up.fx_fl))) {
        return false;
    }
    uint32_t s = up_take();
    if (g_up.presents) {
        up_timing(s, crop, dst);
    } else {
        up_cmd_mark(s);
    }
    g_up.presents++;
    DkCmdBuf cb = g_up.cb;
    dkCmdBufWaitFence(cb, (DkFence *)before);
    DkImageView sv, tv, mv, av, xv;
    dkImageViewDefaults(&sv, in);
    dkImageViewDefaults(&tv, out);
    if (!fl) {
        /* The bytes as they are (an sRGB texture's too). */
        sv.format = DkImageFormat_RGBA8_Unorm;
        tv.format = DkImageFormat_RGBA8_Unorm;
    }
    if (fsr) {
        dkImageViewDefaults(&mv, &g_up.fmid);
        dkImageViewDefaults(&av, &g_up.fana);
    }
    if (fx) {
        dkImageViewDefaults(&xv, &g_up.fx);
    }
    /* The upscale reads descriptor 0: the input, or FXAA's result; FXAA
       reads the input as descriptor 3. */
    up_descriptors(s, fx ? &xv : &sv, fsr ? &mv : NULL, fsr ? &av : NULL, &sv);
    volatile uint64_t *ts = (volatile uint64_t *)up_cpu(s * UP_SLICE + UP_O_TS);
    ts[0] = ts[1] = ts[2] = ts[3] = 0;
    dkCmdBufReportCounter(cb, DkCounter_Timestamp, up_gpu(s * UP_SLICE + UP_O_TS));
    g_up.tm = fl;
    O2nUpRect fr = {0, 0, crop.w, crop.h}; /* FXAA's result in g_up.fx */
    if (fxaa) {
        up_fxaa(s, in_w, in_h, crop, same ? &tv : &xv, same ? out_h : g_up.fx_h,
                same ? dst : fr);
    }
    if (!same) {
        /* up_begin's barrier: FXAA's writes are done before this reads. */
        up_record(s, fx ? g_up.fx_w : in_w, fx ? g_up.fx_h : in_h, fx ? fr : crop, &tv, out_h,
                  dst, fsr ? &mv : NULL, g_up.fmid_w, g_up.fmid_h, fsr ? &av : NULL,
                  g_up.fmid_w + 2u, g_up.fmid_h + 2u);
    }
    g_up.tm = false;
    dkCmdBufReportCounter(cb, DkCounter_Timestamp, up_gpu(s * UP_SLICE + UP_O_TS + 16));
    dkCmdBufSignalFence(cb, done, true);
    dkCmdBufSignalFence(cb, &g_up.fence[s], false);
    g_up.armed[s] = true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    dkQueueSubmitCommands(g_up.q, dkCmdBufFinishList(cb));
    dkQueueFlush(g_up.q);
    up_note(crop, dst);
    static uint32_t logged, last;
    uint32_t key = crop.w << 16 ^ crop.h ^ dst.w << 8 ^ in_format << 24;
    if ((key != last || g_up.presents == 1) && logged < 16) {
        logged++;
        last = key;
        if (g_up.presents == 1) {
            up_cmd_measure(s);
        }
        O2N_INFO("NVN: upscale: %s in place of the filtered copy, from %ux%u (of a %ux%u "
                 "texture, format 0x%x) to %ux%u (of %ux%u, format 0x%x) on its own queue%s",
                 same ? "FXAA" : up_label(), crop.w, crop.h, in_w, in_h, in_format, dst.w, dst.h, out_w,
                 out_h, out_format, fl ? " through the tone map" : "");
    }
    return true;
}

void o2n_up_fini(void)
{
    if (g_up.stuck) {
        memset(&g_up, 0, sizeof(g_up)); /* left alone: the GPU may still use it */
        return;
    }
    if (g_up.q) {
        dkQueueWaitIdle(g_up.q);
        dkQueueDestroy(g_up.q);
    }
    if (g_up.cb) {
        dkCmdBufDestroy(g_up.cb);
    }
    if (g_up.mid_mem) {
        dkMemBlockDestroy(g_up.mid_mem);
    }
    if (g_up.fmid_mem) {
        dkMemBlockDestroy(g_up.fmid_mem);
    }
    if (g_up.fx_mem) {
        dkMemBlockDestroy(g_up.fx_mem);
    }
    if (g_up.data) {
        dkMemBlockDestroy(g_up.data);
    }
    if (g_up.code) {
        dkMemBlockDestroy(g_up.code);
    }
    memset(&g_up, 0, sizeof(g_up));
}
