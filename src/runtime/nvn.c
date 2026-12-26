/*
 * NVN entry points, as the game calls them (on its own threads).
 *
 * Rules for this file: no libnx and no newlib calls (the game's threads have
 * no libnx thread state); memcpy/memset only through o2n_mem*. It is built
 * with floating point (NVN takes floats), so it must not run inside the SVC
 * gate. Work that needs libnx goes to the service thread (nvn_dk.c) through
 * o2n_gfx_run. The only deko3d calls here are its image layout and
 * descriptor code, which call nothing (checked with nm; see the Makefile's
 * game-thread symbol check).
 *
 * Every entry point the game looked up and this file does not implement
 * keeps its stop stub (gfx.c): calling it names the function and stops.
 * Commands the replay cannot do yet are recorded as OP_UNSUPPORTED, counted,
 * and logged once when replayed.
 */

#include <deko3d.h>
#include <stdbool.h>
#include <switch/arm/counter.h>
#include <switch/kernel/svc.h>
#include <switch/result.h>
#include <stdint.h>

#include "nvn_priv.h"
#include "o2n/blocklinear.h"
#include "o2n/codec.h"
#include "o2n/commit.h"
#include "o2n/config.h"
#include "o2n/freekeep.h"
#include "o2n/gfx.h"
#include "o2n/fpsblock.h"
#include "o2n/log.h"
#include "o2n/nvn_cmd.h"
#include "o2n/nvn_fmt.h"
#include "o2n/nvn_pack.h"
#include "o2n/nvn_state.h"
#include "o2n/nvn_vmap.h"
#include "o2n/gate.h"
#include "o2n/levelshift.h"
#include "o2n/livesize.h"
#include "o2n/pgate.h"
#include "o2n/rpace.h"
#include "o2n/sched.h"
#include "o2n/util.h"

NvnState g_nvn;
NvnCensus g_nvn_census[NVN_CENSUS_POOLS];
/* Mapped runs of virtual pools: the service thread counts them
   (nvn_vpool.c), nvnMemoryPoolFinalize reads it. */
uint32_t g_nvn_vp_runs;

/* Data cache clean and invalidate by address (libnx's armDCacheFlush does
   the same; game threads make no libnx calls). */
static void dcache_flush(void *addr, size_t size)
{
    uintptr_t a = (uintptr_t)addr & ~(uintptr_t)63, end = (uintptr_t)addr + size;
    __asm__ volatile("dsb ish" ::: "memory");
    for (; a < end; a += 64) {
        __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    }
    __asm__ volatile("dsb ish" ::: "memory");
}

#define ONCE(...)                                                                                  \
    do {                                                                                           \
        static bool once_;                                                                         \
        if (!__atomic_exchange_n(&once_, true, __ATOMIC_RELAXED)) {                                \
            O2N_ERR(__VA_ARGS__);                                                                  \
        }                                                                                          \
    } while (0)
/* Once, at info level: calls that are handled but worth one note. */
#define NOTE_ONCE(...)                                                                             \
    do {                                                                                           \
        static bool once_;                                                                         \
        if (!__atomic_exchange_n(&once_, true, __ATOMIC_RELAXED)) {                                \
            O2N_INFO(__VA_ARGS__);                                                                 \
        }                                                                                          \
    } while (0)

/* --- formats, layouts and views (also used by nvn_dk.c) -------------------- */

/* Block height in pixels of an NVN format: 4 for BC1..BC7, the ASTC block
   heights for the ASTC formats (0x79.., 14 sizes, linear then sRGB). */
static uint32_t format_block_h(uint32_t f)
{
    static const uint8_t astc_h[14] = {4, 4, 5, 5, 6, 5, 6, 8, 5, 6, 8, 10, 10, 12};
    if (f >= 0x41 && f <= 0x50) {
        return 4;
    }
    if (f >= 0x79 && f <= 0x94) {
        return astc_h[(f - 0x79) % 14];
    }
    return 1;
}

/* Block width in pixels, as format_block_h (ASTC block sizes 4x4 .. 12x12). */
static uint32_t format_block_w(uint32_t f)
{
    static const uint8_t astc_w[14] = {4, 5, 5, 6, 6, 8, 8, 8, 10, 10, 10, 10, 12, 12};
    if (f >= 0x41 && f <= 0x50) {
        return 4;
    }
    if (f >= 0x79 && f <= 0x94) {
        return astc_w[(f - 0x79) % 14];
    }
    return 1;
}

void o2n_nvn_block_size(uint32_t format, uint32_t *bw, uint32_t *bh)
{
    *bw = format_block_w(format);
    *bh = format_block_h(format);
}

static uint32_t pick_tile(uint32_t gobs)
{
    return gobs >= 16 ? 4 : gobs >= 8 ? 3 : gobs >= 4 ? 2 : gobs >= 2 ? 1 : 0;
}

/* The block height NVN gives a 2D-per-layer block-linear texture, as
   log2 GOBs (DkTileSize). Data the game swizzled on the CPU (packaged
   assets, or its own swizzle into a pool) is laid out with it, so deko3d
   must use the same one. The NVN driver's rules (from the reference HLE): a
   packaged layout's byte 0 low nibble is the block height; else block rows
   x 1.5 / 8, truncated (deko3d rounds up, one step more at 6-10, 17-21,
   38-42 and 81-85 block rows); MINIMAL_LAYOUT keeps that only when the
   layer is no larger than with 1-GOB blocks (checked by the caller). NVN2
   is taken to use the same rules. */
static uint32_t nvn_tile_h(const NvnTex *t)
{
    if (t->has_layout) {
        uint32_t th = t->layout[0] & 0xF;
        return th <= DkTileSize_ThirtyTwoGobs ? th : DkTileSize_SixteenGobs;
    }
    uint32_t sy = t->samples >= 4 ? 2 : 1;
    uint32_t h = (uint32_t)(t->height > 0 ? t->height : 1) * sy;
    uint32_t bh = format_block_h(t->format);
    uint32_t rows = (h + bh - 1) / bh;
    return pick_tile(rows * 3 / 16);
}

/* The layout of t, from level cut on (0: the whole chain): the same maker
   (tile size from t's own size), with the sizes and level count of level
   cut. deko3d lays each level out by its own size and the chain's tile size
   (dk_image.cpp calcLevelOffset: adjustTileSize per level), so these levels
   lie as they do in the whole chain, cut levels' bytes in (tex_cut checks
   the sizes add up). */
static bool layout_make(const NvnTex *t, uint32_t cut, DkImageLayout *out);

bool o2n_nvn_layout(const NvnTex *t, DkImageLayout *out)
{
    return layout_make(t, 0, out);
}

bool o2n_nvn_layout_cut(const NvnTex *t, DkImageLayout *out)
{
    return layout_make(t, t->cut, out);
}

static bool layout_make(const NvnTex *t, uint32_t cut, DkImageLayout *out)
{
    const O2nNvnFormat *f = o2n_nvn_format(t->format);
    if (!f || !f->image || t->target > NVN_TARGET_BUFFER ||
        !__atomic_load_n(&g_nvn.device_up, __ATOMIC_ACQUIRE)) {
        return false;
    }
    bool compressed = f->image >= DkImageFormat_RGB_BC1 &&
                      f->image <= DkImageFormat_RGBA_ASTC_12x12_sRGB;
    DkImageLayoutMaker m;
    dkImageLayoutMakerDefaults(&m, g_nvn.dev);
    m.type = (DkImageType)(t->target + 1);
    m.format = (DkImageFormat)f->image;
    m.dimensions[0] = (uint32_t)(t->width > 0 ? t->width : 1);
    m.dimensions[1] = (uint32_t)(t->height > 0 ? t->height : 1);
    bool partial;
    m.dimensions[2] = o2n_nvn_dk_depth(t->target, t->depth, &partial);
    if (partial) {
        ONCE("NVN: a cube map array texture of depth %d (not whole cubes of 6 faces); deko3d "
             "gets %u cubes",
             t->depth, m.dimensions[2]);
    }
    m.mipLevels = (uint32_t)(t->levels > 0 ? t->levels : 1);
    m.msMode = t->samples >= 8 ? DkMsMode_8x : t->samples >= 4 ? DkMsMode_4x
             : t->samples >= 2 ? DkMsMode_2x : DkMsMode_1x;
    if (t->target == NVN_TARGET_BUFFER) {
        /* A texel buffer: width texels in a row at the storage offset, no
           tiling, levels or samples (deko3d dk_image.cpp: size = bytes per
           texel x width, alignment = bytes per texel; tic_generate.cpp: TIC
           1D buffer). Block-compressed formats cannot be texel buffers. */
        if (compressed) {
            return false;
        }
        m.type = DkImageType_Buffer;
        m.dimensions[1] = m.dimensions[2] = 1;
        m.mipLevels = 1;
        m.msMode = DkMsMode_1x;
        m.flags = (t->flags & NVN_TEX_IMAGE) ? DkImageFlags_UsageLoadStore : 0;
        dkImageLayoutInitialize(out, &m);
        return true;
    }
    uint32_t fl = 0;
    /* deko3d's format traits (maxwell/format_traits.inc): these cannot be
       render targets, and the RGB32 ones cannot use the 2D engine either. */
    uint32_t df = f->image;
    bool rgb32 = df >= DkImageFormat_RGB32_Float && df <= DkImageFormat_RGB32_Sint;
    bool no_render = rgb32 || (df >= DkImageFormat_RGBA4_Unorm && df <= DkImageFormat_RGB565_Unorm) ||
                     df == DkImageFormat_E5BGR9_Float || df == DkImageFormat_A5BGR5_Unorm;
    if (!compressed) {
        /* NVN has no usage flags: any texture may be rendered to or copied
           with the 2D engine (presenting copies window textures with it). */
        if (!no_render) {
            fl |= DkImageFlags_UsageRender;
        }
        if (t->target != NVN_TARGET_3D && !rgb32) {
            fl |= DkImageFlags_Usage2DEngine; /* deko3d: not with 3D images */
        }
    }
    /* Games set IMAGE on nearly every texture, BC1/BC7 ones included;
       block-compressed formats cannot be load/store images. The flag only
       feeds deko3d's debug checks. */
    if ((t->flags & NVN_TEX_IMAGE) && !compressed) {
        fl |= DkImageFlags_UsageLoadStore;
    }
    if (t->flags & NVN_TEX_DISPLAY) {
        fl |= DkImageFlags_UsagePresent;
    }
    if (t->flags & (NVN_TEX_LINEAR | NVN_TEX_LINEAR_RENDER_TARGET)) {
        fl |= DkImageFlags_PitchLinear;
        m.pitchStride = (uint32_t)(t->stride > 0 ? t->stride : 0);
        if (!m.pitchStride) {
            return false;
        }
    }
    bool per_layer_2d = t->target == NVN_TARGET_2D || t->target == NVN_TARGET_2D_ARRAY ||
                        t->target == NVN_TARGET_2D_MULTISAMPLE ||
                        t->target == NVN_TARGET_2D_MULTISAMPLE_ARRAY ||
                        t->target == NVN_TARGET_RECTANGLE || t->target == NVN_TARGET_CUBEMAP ||
                        t->target == NVN_TARGET_CUBEMAP_ARRAY;
    if (!(fl & DkImageFlags_PitchLinear)) {
        if (per_layer_2d) {
            fl |= DkImageFlags_CustomTileSize;
            m.tileSize = (DkTileSize)nvn_tile_h(t);
        } else if (t->target == NVN_TARGET_3D && t->has_layout) {
            /* deko3d takes a custom size as the block depth for 3D images
               (their block height stays one GOB). */
            fl |= DkImageFlags_CustomTileSize;
            m.tileSize = (DkTileSize)((t->layout[0] >> 4) <= 5 ? t->layout[0] >> 4 : 4);
            if (t->layout[0] & 0xF) {
                ONCE("NVN: a packaged 3D texture asks for a block height of %u GOBs; deko3d keeps "
                     "one GOB for 3D images",
                     1u << (t->layout[0] & 0xF));
            }
        }
        if (t->has_layout && (t->layout[1] & 0xF)) {
            ONCE("NVN: a packaged texture has a width alignment (%u GOBs, sparse tiles); "
                 "deko3d does not pad it",
                 1u << (t->layout[1] & 0xF));
        }
    }
    m.flags = fl;
    if (cut) {
        if (cut >= m.mipLevels || t->target != NVN_TARGET_2D || !(fl & DkImageFlags_CustomTileSize)) {
            return false;
        }
        m.dimensions[0] = m.dimensions[0] >> cut ? m.dimensions[0] >> cut : 1;
        m.dimensions[1] = m.dimensions[1] >> cut ? m.dimensions[1] >> cut : 1;
        m.mipLevels -= cut;
        /* The tile height the whole chain has at level cut (deko3d
           adjustTileSize: halved while half of it still covers the level's
           block rows). deko3d hands an image's first level its tile height
           as set, so the image gets the one its level has in the chain; the
           levels after it shrink from there as in the chain. */
        uint32_t bh = format_block_h(t->format), rows = (m.dimensions[1] + bh - 1) / bh;
        uint32_t th = (uint32_t)m.tileSize;
        while (th && (8u << (th - 1)) >= rows) {
            th--;
        }
        m.tileSize = (DkTileSize)th;
        dkImageLayoutInitialize(out, &m);
        return true;
    }
    dkImageLayoutInitialize(out, &m);
    if ((t->flags & NVN_TEX_MINIMAL_LAYOUT) && !t->has_layout && per_layer_2d &&
        (fl & DkImageFlags_CustomTileSize) && m.tileSize != DkTileSize_OneGob) {
        DkImageLayout one;
        m.tileSize = DkTileSize_OneGob;
        dkImageLayoutInitialize(&one, &m);
        if (dkImageLayoutGetSize(&one) != dkImageLayoutGetSize(out)) {
            *out = one;
        }
    }
    return true;
}

bool o2n_nvn_view(uint32_t tex, const NvnView *v, DkImageView *out)
{
    NvnTexHost *h = nvn_tex_host(tex);
    if (!h || !h->ok) {
        return false;
    }
    dkImageViewDefaults(out, &h->img);
    if (h->has_swizzle) {
        for (int i = 0; i < 4; i++) {
            out->swizzle[i] = (DkImageSwizzle)h->swizzle[i];
        }
    }
    if (h->dsmode) {
        out->dsSource = DkDsSource_Stencil;
    }
    if (!v) {
        return true;
    }
    if (v->set & NVN_VIEW_FORMAT) {
        const O2nNvnFormat *f = o2n_nvn_format(v->format);
        if (f && f->image) {
            out->format = (DkImageFormat)f->image;
        }
    }
    /* A buffer image keeps its type: a view cannot turn texels in a row into
       a tiled image, or the reverse. */
    if (v->set & NVN_VIEW_TARGET && v->target < NVN_TARGET_BUFFER && !h->buffer) {
        out->type = (DkImageType)(v->target + 1);
    }
    if (v->set & NVN_VIEW_LEVELS) {
        uint32_t base = v->base_level, n = v->nlevels;
        if (h->cut) {
            /* Levels count from the cut (texture_size); a view from a level
               left out starts at the first one kept. */
            uint32_t last = n ? base + n - 1 : 0;
            base = base > h->cut ? base - h->cut : 0;
            if (n) {
                last = last > h->cut ? last - h->cut : 0;
                n = last >= base ? last - base + 1 : 1;
            }
        }
        out->mipLevelOffset = (uint8_t)base;
        out->mipLevelCount = (uint8_t)n;
    }
    if (v->set & NVN_VIEW_LAYERS) {
        out->layerOffset = v->min_layer;
        out->layerCount = v->nlayers;
    }
    if (v->set & NVN_VIEW_SWIZZLE) {
        for (int i = 0; i < 4; i++) {
            out->swizzle[i] = (DkImageSwizzle)v->swizzle[i];
        }
    }
    if (v->set & NVN_VIEW_DSMODE) {
        out->dsSource = v->dsmode ? DkDsSource_Stencil : DkDsSource_Depth;
    }
    return true;
}

/* --- helpers ---------------------------------------------------------------- */

#define FIRST(name)                                                                                \
    do {                                                                                           \
        static bool once_;                                                                         \
        if (!__atomic_exchange_n(&once_, true, __ATOMIC_RELAXED)) {                                \
            O2N_INFO("NVN: first call of " name);                                                  \
        }                                                                                          \
    } while (0)

uint64_t g_nvn_wait_ticks[2], g_nvn_wait_max;
NvnFeedStat g_nvn_feed;
/* NvnFeedStat: fence wait ticks by sync (all threads), the sync the
   figures follow, and when the last wait on it returned (0 once a fence on
   it was counted). */
static uint64_t g_sw_ticks[NVN_MAX_SYNCS], g_sw_seen[NVN_MAX_SYNCS];
static uint32_t g_feed_slot;
static uint64_t g_feed_ret;
/* NvnFeedStat's frame figures, on the window texture thread: when its frame
   began (now) and the frame before it (was; ticks, 0: not known), that
   frame's CPU part and its end on the GPU (ns from its begin), whether its
   window wait came and the fence wait after it did not yet, and both parts
   of the last frames counted, logged when the game changes its present
   interval. */
#define FR_LAST 8u
static struct {
    uint64_t now, was, cpu, gpu;
    bool window;
    uint32_t n;
    uint64_t last[FR_LAST][2];
} g_fr;
/* gpu_frame_ahead (nvn_priv.h). */
uint32_t g_nvn_fa_slot, g_nvn_fa_pending;
/* The fence answered early (gpu_frame_ahead), written under g_nvn_fa_seq
   (odd while written) before g_nvn_fa_pending: the settle waits for it. */
uint32_t g_nvn_fa_seq, g_nvn_fa_val;
volatile uint32_t *g_nvn_fa_sem;
uint64_t g_nvn_fa_answers, g_nvn_fa_prev_waits, g_nvn_fa_later;

/* The window texture thread comes to its next window wait at tick t0: the
   frame before the one that ends here is complete (its GPU time was read
   during this one). */
static void frame_time_window(uint64_t t0)
{
    o2n_sched_note(O2N_SCHED_WINDOW);
    if (g_fr.was) {
        const uint64_t c = g_fr.cpu, g = g_fr.gpu, m = c > g ? c : g;
        const uint32_t bin = m < 30000000u   ? 0
                             : m < 33300000u ? 1
                             : m < 36700000u ? 2
                             : m < 40000000u ? 3
                             : m < 50000000u ? 4
                                             : 5;
        __atomic_add_fetch(&g_nvn_feed.fr_n, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_nvn_feed.fr_cpu, c, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_nvn_feed.fr_gpu, g, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_nvn_feed.fr_bins[bin], 1, __ATOMIC_RELAXED);
        uint64_t *l = g_fr.last[g_fr.n++ % FR_LAST];
        l[0] = c;
        l[1] = g;
    }
    g_fr.was = g_fr.now;
    g_fr.cpu = g_fr.was ? armTicksToNs(t0 - g_fr.was) : 0;
    g_fr.window = true;
}

/* Its first fence wait after that ended at tick t1: the next frame begins. */
static void frame_time_fence(uint64_t t1)
{
    o2n_sched_note(O2N_SCHED_FRAME);
    g_fr.window = false;
    g_fr.gpu = g_fr.was ? armTicksToNs(t1 - g_fr.was) : 0;
    g_fr.now = t1;
}

/* It reads a GPU time (ns): the newest one of the frame that ended. The
   GPU's clock and the CPU's count from the same moment (the frame trace's
   lists begin right after they are handed over). */
static void frame_time_gpu(uint64_t ns)
{
    static uint64_t of; /* the frame g_fr.gpu has a GPU time of */
    if (g_fr.window || !g_fr.was) {
        return;
    }
    const uint64_t from = armTicksToNs(g_fr.was);
    if (ns > from && ns <= armTicksToNs(g_fr.now)) {
        if (of != g_fr.was || ns - from > g_fr.gpu) {
            g_fr.gpu = ns - from;
        }
        of = g_fr.was;
    }
}

uint32_t o2n_nvn_feed_pick(uint64_t *ticks)
{
    uint32_t best = 0;
    uint64_t most = 0;
    for (uint32_t i = 0; i < NVN_MAX_SYNCS; i++) {
        uint64_t t = __atomic_load_n(&g_sw_ticks[i], __ATOMIC_RELAXED);
        uint64_t d = t - g_sw_seen[i];
        g_sw_seen[i] = t;
        if (d > most) {
            most = d;
            best = i + 1;
        }
    }
    if (best) {
        /* gpu_frame_ahead: the frame sync, once the same sync came out
           longest twice and the thread that waits on it also waits for
           window textures. */
        uint64_t wt = __atomic_load_n(&g_nvn_feed.wait_tls, __ATOMIC_RELAXED);
        if (!__atomic_load_n(&g_nvn_fa_slot, __ATOMIC_RELAXED) &&
            best == __atomic_load_n(&g_feed_slot, __ATOMIC_RELAXED) && wt &&
            wt == __atomic_load_n(&g_nvn_feed.win_tls, __ATOMIC_RELAXED) &&
            __atomic_load_n(&g_nvn.syncs[best - 1].used, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&g_nvn_fa_slot, best, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&g_feed_slot, best, __ATOMIC_RELAXED);
    }
    *ticks = most;
    return best;
}

bool g_nvn_present_game;
uint32_t g_nvn_present_display;
bool g_nvn_present_alternate;
NvnFrameFence g_nvn_rel[NVN_FW_SLOTS];
uint64_t g_nvn_release_waits, g_nvn_release_ticks, g_nvn_release_lost;
uint64_t g_nvn_acquire_waits, g_nvn_acquire_wait_ticks;
uint32_t g_nvn_ts_want, g_nvn_ts_done;
uint32_t g_nvn_sync_hold;
/* gpu_present_wait = game: the thread that took a window texture last
   (its TLS address) and the present that frees that texture. Work that
   thread queues while that present has not run waits for it in the replay
   (NvnPostEntry.need): a game that never waits for the texture's sync
   still draws into it only after the present that shows it. */
static uint64_t g_acq_tls;
static uint32_t g_acq_need;

static uint64_t tls_self(void);

void o2n_nvn_set_present_wait(uint32_t mode)
{
    g_nvn_present_game = mode != O2N_PRESENT_WAIT_SERVICE;
    g_nvn_present_alternate = mode == O2N_PRESENT_WAIT_ALTERNATE;
    __atomic_store_n(&g_nvn_present_display,
                     mode == O2N_PRESENT_WAIT_DISPLAY || g_nvn_present_alternate,
                     __ATOMIC_RELAXED);
}

static uint32_t rpc(NvnCall *c)
{
    uint64_t t0 = armGetSystemTick();
    uint32_t op = c->op;
    uint32_t rc = o2n_gfx_run(o2n_nvn_service, c, NVN_RPC_MS);
    uint64_t dt = armGetSystemTick() - t0;
    bool gpu = op == NC_SYNC_POLL || op == NC_QUEUE_FINISH || op == NC_PRESENT;
    __atomic_fetch_add(&g_nvn_wait_ticks[gpu ? 0 : 1], dt, __ATOMIC_RELAXED);
    uint64_t m = __atomic_load_n(&g_nvn_wait_max, __ATOMIC_RELAXED);
    while (dt > m && !__atomic_compare_exchange_n(&g_nvn_wait_max, &m, dt, true,
                                                  __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    if (rc) {
        O2N_ERR("NVN: service call %u failed: 0x%x", c->op, rc);
        c->result = rc;
    }
    /* After gfx's own line for the same call (its mailbox and answer wait). */
    static uint32_t slow_lines;
    if (armTicksToNs(dt) >= 100000000ull &&
        __atomic_fetch_add(&slow_lines, 1, __ATOMIC_RELAXED) < 32) {
        u64 tid = 0;
        svcGetThreadId(&tid, CUR_THREAD_HANDLE);
        O2N_INFO("NVN: that slow service call of thread %lu was op %u (NC_*, %lu ms)",
                 (unsigned long)tid, op, (unsigned long)(armTicksToNs(dt) / 1000000ull));
    }
    return c->result;
}

/* --- queued queue work (nvn_priv.h NvnPost) ------------------------------------------- */

NvnPost g_nvn_post;

bool o2n_nvn_post_busy(void)
{
    return __atomic_load_n(&g_nvn_post.tail, __ATOMIC_ACQUIRE) !=
           __atomic_load_n(&g_nvn_post.head, __ATOMIC_ACQUIRE);
}

static void post_lock(uint32_t *l)
{
    uint32_t v = 0;
    if (__atomic_compare_exchange_n(l, &v, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return;
    }
    while (__atomic_exchange_n(l, 2, __ATOMIC_ACQUIRE) != 0) {
        svcWaitForAddress(l, ArbitrationType_WaitIfEqual, 2, -1);
    }
}

static void post_unlock(uint32_t *l)
{
    if (__atomic_exchange_n(l, 0, __ATOMIC_RELEASE) == 2) {
        svcSignalToAddress(l, SignalType_Signal, 0, 1);
    }
}

/* The start of a run of len entries of NvnPost.ctl at *pos, which moves
   past it: a run never wraps (one that would starts at the ring's start). */
static uint32_t post_run(uint32_t *pos, uint32_t len)
{
    if (*pos % NVN_POST_CTL + len > NVN_POST_CTL) {
        *pos += NVN_POST_CTL - *pos % NVN_POST_CTL;
    }
    uint32_t at = *pos;
    *pos += len;
    return at;
}

/* Queues c (with n handles for a submit) for the service thread and wakes
   it; false if queued work is off or the call does not fit (the caller then
   makes it synchronously, which runs everything queued before it first).
   A submit's handle list and control lists are copied (NvnPost.ctl), each
   in one run, and the copied handles name the copied lists; a list that is
   broken or too long, or more than NVN_POST_HANDLES handles, makes the
   submit synchronous, so its memory holds while the replay reads it.
   kind: 0 submit, 1 fence, 2 queue wait, 3 present, 4 texture or sync finalize. */
static bool post(const NvnCall *c, const uint64_t *h, uint32_t n, uint32_t kind)
{
    NvnPost *p = &g_nvn_post;
    uint32_t len[NVN_POST_HANDLES]; /* a list's pieces and its end entry */
    bool fits = n <= NVN_POST_HANDLES;
    int32_t why = 0;
    for (uint32_t i = 0; fits && i < n; i++) {
        int32_t k = o2n_nvn_cmd_pieces(h[i], NVN_POST_CTL / 2);
        len[i] = (uint32_t)(k + 1);
        fits = k >= 0;
        why = k < 0 ? k : why;
        if (k > 0 && (uint32_t)k > __atomic_load_n(&p->long_most, __ATOMIC_RELAXED)) {
            __atomic_store_n(&p->long_most, (uint32_t)k, __ATOMIC_RELAXED);
        }
    }
    if (!__atomic_load_n(&p->on, __ATOMIC_ACQUIRE) || !fits || o2n_gfx_stuck()) {
        if (__atomic_load_n(&p->on, __ATOMIC_RELAXED)) {
            __atomic_add_fetch(&p->sync_calls, 1, __ATOMIC_RELAXED);
            if (!fits) {
                __atomic_add_fetch(why == -2 ? &p->sync_long : &p->sync_broken, 1,
                                   __ATOMIC_RELAXED);
                NOTE_ONCE("NVN: a submit of %u command buffers is made synchronously: %s", n,
                     n > NVN_POST_HANDLES ? "more than the queue holds"
                     : why == -2          ? "a list is too long to copy"
                                          : "a list does not read as one");
            }
        }
        return false;
    }
    uint32_t pos;
    post_lock(&p->lock);
    for (;;) {
        pos = p->ctl_head;
        if (n) {
            (void)post_run(&pos, n); /* the handle list */
        }
        for (uint32_t i = 0; i < n; i++) {
            (void)post_run(&pos, len[i]);
        }
        if (pos - p->ctl_head > NVN_POST_CTL) {
            post_unlock(&p->lock);
            __atomic_add_fetch(&p->sync_calls, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&p->sync_ring, 1, __ATOMIC_RELAXED);
            NOTE_ONCE("NVN: a submit of %u command buffers is made synchronously: its %u "
                      "control entries do not fit the copy ring (%u)",
                      n, pos - p->ctl_head, NVN_POST_CTL);
            return false;
        }
        if (p->head - __atomic_load_n(&p->tail, __ATOMIC_ACQUIRE) < NVN_POST_SLOTS &&
            pos - __atomic_load_n(&p->ctl_tail, __ATOMIC_ACQUIRE) <= NVN_POST_CTL) {
            break;
        }
        /* Full: the service thread is that far behind; wait for room. A
           stuck service thread never makes room: the call goes to rpc,
           which fails at once then. */
        post_unlock(&p->lock);
        if (o2n_gfx_stuck()) {
            return false;
        }
        __atomic_add_fetch(&p->full_waits, 1, __ATOMIC_RELAXED);
        o2n_gfx_kick();
        svcSleepThread(200000);
        post_lock(&p->lock);
    }
    NvnPostEntry *e = &p->e[p->head % NVN_POST_SLOTS];
    e->c = *c;
    /* The same runs as above, now filled. */
    pos = p->ctl_head;
    uint64_t *hl = n ? &p->ctl[post_run(&pos, n) % NVN_POST_CTL] : NULL;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t *d = &p->ctl[post_run(&pos, len[i]) % NVN_POST_CTL];
        o2n_nvn_cmd_flatten(h[i], d, (int32_t)len[i] - 1);
        hl[i] = (uint64_t)(uintptr_t)d;
    }
    e->handles = hl;
    p->ctl_head = pos;
    e->ctl_end = pos;
    e->need = 0;
    if (g_nvn_present_game && tls_self() == __atomic_load_n(&g_acq_tls, __ATOMIC_ACQUIRE)) {
        uint32_t need = __atomic_load_n(&g_acq_need, __ATOMIC_ACQUIRE);
        if ((int32_t)(__atomic_load_n(&p->presents_run, __ATOMIC_ACQUIRE) - need) < 0) {
            e->need = need;
        }
    }
    if (c->op == NC_QUEUE_FENCE) {
        uint32_t s = (uint32_t)c->a[1];
        __atomic_add_fetch(&g_nvn.syncs[s - 1].posted, 1, __ATOMIC_RELEASE);
    }
    if (c->op == NC_PRESENT) {
        __atomic_store_n(&p->presents_made, o2n_fg_makes((int32_t)(c->a[2] >> 32)),
                         __ATOMIC_RELAXED);
        uint32_t seq = __atomic_add_fetch(&p->presents_posted, 1, __ATOMIC_RELEASE);
        uint32_t q = seq - __atomic_load_n(&p->presents_run, __ATOMIC_ACQUIRE);
        if (q > __atomic_load_n(&p->presents_most, __ATOMIC_RELAXED)) {
            __atomic_store_n(&p->presents_most, q, __ATOMIC_RELAXED);
        }
        /* The window texture's last present (gpu_present_wait). */
        uint64_t ws = c->a[1], ti = (uint32_t)c->a[2];
        if (ws && ws <= NVN_MAX_WINDOWS && ti < NVN_WINDOW_TEXTURES) {
            __atomic_store_n(&g_nvn.wins[ws - 1].present_seq[ti], seq, __ATOMIC_RELEASE);
        }
    }
    __atomic_store_n(&p->head, p->head + 1, __ATOMIC_RELEASE);
    p->posts[kind]++;
    post_unlock(&p->lock);
    o2n_gfx_kick();
    return true;
}

/* Before a present is queued: waits while NVN_POST_PRESENTS_AHEAD presents
   are queued and not yet run (counted as a wait for the display). */
static void present_room(void)
{
    NvnPost *p = &g_nvn_post;
    if (!__atomic_load_n(&p->on, __ATOMIC_ACQUIRE)) {
        return;
    }
    uint64_t t0 = 0;
    for (;;) {
        uint32_t run = __atomic_load_n(&p->presents_run, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&p->presents_posted, __ATOMIC_ACQUIRE) - run <
                NVN_POST_PRESENTS_AHEAD ||
            o2n_gfx_stuck()) {
            break;
        }
        if (!t0) {
            t0 = armGetSystemTick();
            __atomic_add_fetch(&p->present_waits, 1, __ATOMIC_RELAXED);
        }
        o2n_gfx_kick();
        svcWaitForAddress(&p->presents_run, ArbitrationType_WaitIfEqual, (s32)run, 100000000ll);
    }
    if (t0) {
        __atomic_fetch_add(&g_nvn_wait_ticks[0], armGetSystemTick() - t0, __ATOMIC_RELAXED);
    }
}

static void ensure_device(void)
{
    if (__atomic_load_n(&g_nvn.device_up, __ATOMIC_ACQUIRE)) {
        return;
    }
    NvnCall c = {.op = NC_DEVICE, .a = {g_nvn.origin, g_nvn.depth}};
    rpc(&c);
}

static uint32_t take_slot(uint32_t *used, size_t stride, uint32_t n)
{
    o2n_spin_lock(&g_nvn.lock);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t *u = (uint32_t *)((uint8_t *)used + i * stride);
        if (!*u) {
            *u = 1;
            o2n_spin_unlock(&g_nvn.lock);
            return i + 1;
        }
    }
    o2n_spin_unlock(&g_nvn.lock);
    return 0;
}

static NvnPoolHost *pool_host(const NvnPool *p)
{
    if (!p || p->magic != NVN_POOL_MAGIC || p->slot == 0 || p->slot > NVN_MAX_POOLS) {
        return 0;
    }
    return &g_nvn.pools[p->slot - 1];
}

/* GPU address of a pool, making its memory block on first use. */
static uint64_t pool_gpu(const NvnPool *p)
{
    NvnPoolHost *h = pool_host(p);
    if (!h) {
        return 0;
    }
    if (__atomic_load_n(&h->state, __ATOMIC_ACQUIRE) == 0) {
        NvnCall c = {.op = NC_POOL_BLOCK, .a = {p->slot}};
        rpc(&c);
    }
    return __atomic_load_n(&h->state, __ATOMIC_ACQUIRE) == 1 ? h->gpu : 0;
}

/* The GPU address of [off, off + size) of the pool in slot (1-based), 0 if
   it has none: the whole-pool block (or a shader code pool's address) if
   there is one, else a partial block, found in the pool's window index
   without a call to the service thread when one covers the range. A buffer
   (standin) whose range cannot get memory gets the service's stand-in block
   instead, so the GPU never reads at 0. */
static uint64_t slot_range_addr(uint32_t slot, int64_t off, uint64_t size, bool standin)
{
    NvnPoolHost *h = slot && slot <= NVN_MAX_POOLS ? &g_nvn.pools[slot - 1] : NULL;
    if (!h || off < 0) {
        return 0;
    }
    if (!size) {
        size = 1;
    }
    /* An address into a virtual pool goes out: MapVirtual maps every later
       run at once (nvn_vpool.c). A virtual pool with runs still to map asks
       the service thread, which maps the ones under the range first. */
    if ((h->flags & NVN_POOL_VIRTUAL) && !__atomic_load_n(&h->vraw, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&h->vraw, 1, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&h->state, __ATOMIC_ACQUIRE) == 1 &&
        !__atomic_load_n(&h->vpend, __ATOMIC_ACQUIRE)) {
        return h->gpu + (uint64_t)off;
    }
    /* A shader code pool's partial blocks (its data's, made by textures
       before the pool had its address) never go out here: the game names
       shaders by the addresses it is told, and those must stay made up
       (nvn_priv.h NVN_SHADER_POOL_GPU): a buffer address from a partial
       block could name a shader's code, which then could not be keyed. The
       service thread gives the pool its address. */
    NvnRange **win = (h->flags & NVN_POOL_SHADER_CODE) ? NULL
                                                       : __atomic_load_n(&h->win, __ATOMIC_ACQUIRE);
    uint64_t w0 = (uint64_t)off >> NVN_RANGE_SHIFT;
    if (win && w0 < h->nwin) {
        NvnRange *e = __atomic_load_n(&win[w0], __ATOMIC_ACQUIRE);
        if (e && e->lo <= (uint64_t)off && (uint64_t)off + size <= e->hi) {
            return e->gpu + ((uint64_t)off - e->lo);
        }
    }
    NvnCall c = {.op = NC_RANGE, .a = {slot, (uint64_t)off, size, 0, standin}};
    rpc(&c);
    return c.a[3];
}

/* The same for the game's pool object p. */
static uint64_t range_addr(const NvnPool *p, int64_t off, uint64_t size, bool standin)
{
    return pool_host(p) ? slot_range_addr(p->slot, off, size, standin) : 0;
}

/* For an address that goes to the GPU: as slot_range_addr, but in a shader
   code pool its partial blocks instead of the made-up address that names its
   shaders (nvn_priv.h NVN_SHADER_POOL_GPU). */
static uint64_t slot_data_addr(uint32_t slot, int64_t off, uint64_t size, bool standin)
{
    NvnPoolHost *h = slot && slot <= NVN_MAX_POOLS ? &g_nvn.pools[slot - 1] : NULL;
    if (!h || off < 0 || !(h->flags & NVN_POOL_SHADER_CODE)) {
        return slot_range_addr(slot, off, size, standin);
    }
    if (!size) {
        size = 1;
    }
    NvnRange **win = __atomic_load_n(&h->win, __ATOMIC_ACQUIRE);
    uint64_t w0 = (uint64_t)off >> NVN_RANGE_SHIFT;
    if (win && w0 < h->nwin) {
        NvnRange *e = __atomic_load_n(&win[w0], __ATOMIC_ACQUIRE);
        if (e && e->lo <= (uint64_t)off && (uint64_t)off + size <= e->hi) {
            return e->gpu + ((uint64_t)off - e->lo);
        }
    }
    NvnCall c = {.op = NC_RANGE,
                 .a = {slot, (uint64_t)off, size, 0,
                       NVN_RANGE_DATA | (standin ? NVN_RANGE_STANDIN : 0u)}};
    rpc(&c);
    return c.a[3];
}

static uint64_t data_addr(const NvnPool *p, int64_t off, uint64_t size, bool standin)
{
    return pool_host(p) ? slot_data_addr(p->slot, off, size, standin) : 0;
}

/* A made-up shader code pool address in a buffer address the game gives a
   command (a buffer of that pool, nvnBufferGetAddress): the GPU memory of
   those bytes. Returns a unchanged if it names no such pool's memory. */
static uint64_t shader_pool_data(uint64_t a, uint64_t n, const char *what)
{
    uint64_t slot = (a - (1ull << 40)) >> 32, off = a & 0xFFFFFFFFull;
    const NvnPoolHost *h = slot && slot <= NVN_MAX_POOLS ? &g_nvn.pools[slot - 1] : NULL;
    if (!h || !__atomic_load_n(&h->used, __ATOMIC_ACQUIRE) ||
        !(h->flags & NVN_POOL_SHADER_CODE) || __atomic_load_n(&h->state, __ATOMIC_ACQUIRE) != 1 ||
        h->gpu != NVN_SHADER_POOL_GPU(slot) || off + (n ? n : 1) > h->size) {
        ONCE("NVN: %s: address 0x%lx lies where shader code pools are named but in none of "
             "them; the address is left as it is",
             what, (unsigned long)a);
        return a;
    }
    uint64_t g = slot_data_addr((uint32_t)slot, (int64_t)off, n, true);
    static bool noted;
    if (!__atomic_exchange_n(&noted, true, __ATOMIC_RELAXED)) {
        O2N_INFO("NVN: %s: address 0x%lx is data in shader code pool %u (+ 0x%lx); used as its "
                 "GPU address 0x%lx (0x%lx bytes)",
                 what, (unsigned long)a, (unsigned)slot, (unsigned long)off, (unsigned long)g,
                 (unsigned long)n);
    }
    return g ? g : a;
}

/* --- buffer addresses that are CPU pointers -----------------------------------
 *
 * A Switch 2 maps a pool whose memory the game provides at that memory's own
 * address on the GPU too (o2n/nvn_vmap.h), so a game may give a command a
 * buffer's mapped pointer instead of its GPU address (a movie player may
 * copy its pictures so). Here pools have GPU addresses of their
 * own; such an address is moved to the pool's GPU address over the bytes the
 * command touches: in copies, ClearBuffer, uniform, storage and vertex
 * buffer binds, index buffers, indirect and multi-draw arguments, indirect
 * dispatch, counter and value reports and UpdateUniformBuffer. g_cpu_map has a bit per
 * 2 MiB of the 39-bit address space that pool memory has touched so far
 * (bits are only set; g_cpu_far: some pool lies above it), g_pool_top is the
 * highest pool slot used so far: an address leaves at one bit test unless
 * pool memory shares its 2 MiB. The game's heap and modules are placed
 * above deko3d's GPU address range (o2n_loader_find), but not when there is
 * no room or the heap is not aliased, so a bound on the addresses alone
 * would not sort them. With pool memory inside that range, most of the
 * game's GPU addresses pass the bit test: they are found in g_nvn_gpu_spans
 * (a binary search over the GPU blocks the runtime gave) before any walk
 * over the pools: walking every pool and its windows for each of them is
 * far too slow at tens of thousands of binds a frame. */
#define CPU_GRAIN_SHIFT 21
#define CPU_GRAINS (1ull << (39 - CPU_GRAIN_SHIFT))
static uint64_t g_cpu_map[CPU_GRAINS / 64];
static bool g_cpu_far;
static uint32_t g_pool_top;

static void cpu_span_note(uint32_t slot, const void *mem, uint64_t size)
{
    uint64_t lo = (uint64_t)(uintptr_t)mem;
    if (mem && size) {
        uint64_t last = (lo + size - 1) >> CPU_GRAIN_SHIFT;
        for (uint64_t g = lo >> CPU_GRAIN_SHIFT; g <= last; g++) {
            if (g >= CPU_GRAINS) {
                __atomic_store_n(&g_cpu_far, true, __ATOMIC_RELEASE);
                break;
            }
            __atomic_fetch_or(&g_cpu_map[g / 64], 1ull << (g % 64), __ATOMIC_RELEASE);
        }
    }
    uint32_t t = __atomic_load_n(&g_pool_top, __ATOMIC_RELAXED);
    while (slot > t && !__atomic_compare_exchange_n(&g_pool_top, &t, slot, true,
                                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    }
}

O2nSpanSet g_nvn_gpu_spans;
uint64_t g_nvn_addr_slow, g_nvn_addr_walks, g_nvn_addr_ticks;

/* Whether a lies in a GPU mapping the runtime gave the game: a pool's
   whole-pool block (a virtual pool's range, a shader code pool's address)
   or one of its partial blocks. The index answers with a binary search;
   the walk over every pool and its windows (thousands for a large pool)
   is left for when it cannot. The index also holds partial blocks a larger
   one replaced in the window index: they stay mapped until the pool goes,
   so an address in one is still one the runtime gave. */
static bool gpu_given(uint64_t a)
{
    uint32_t slot = 0;
    int r = o2n_spanset_find(&g_nvn_gpu_spans, a, &slot);
    if (r >= 0) {
        return r == 1 && slot && slot <= NVN_MAX_POOLS &&
               __atomic_load_n(&g_nvn.pools[slot - 1].used, __ATOMIC_ACQUIRE);
    }
    __atomic_add_fetch(&g_nvn_addr_walks, 1, __ATOMIC_RELAXED);
    uint32_t top = __atomic_load_n(&g_pool_top, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < top; i++) {
        NvnPoolHost *h = &g_nvn.pools[i];
        if (!__atomic_load_n(&h->used, __ATOMIC_ACQUIRE)) {
            continue;
        }
        if (__atomic_load_n(&h->state, __ATOMIC_ACQUIRE) == 1 && h->gpu && a >= h->gpu &&
            a - h->gpu < h->size) {
            return true;
        }
        NvnRange **win = __atomic_load_n(&h->win, __ATOMIC_ACQUIRE);
        for (uint32_t w = 0; win && w < h->nwin; w++) {
            NvnRange *e = __atomic_load_n(&win[w], __ATOMIC_ACQUIRE);
            if (e && a >= e->gpu && a - e->gpu < e->hi - e->lo) {
                return true;
            }
        }
    }
    return false;
}

/* Whether pool memory shares a's 2 MiB (or, above the map, lies there). */
static bool cpu_grain_hit(uint64_t a)
{
    uint64_t g = a >> CPU_GRAIN_SHIFT;
    return g >= CPU_GRAINS
               ? __atomic_load_n(&g_cpu_far, __ATOMIC_ACQUIRE)
               : (__atomic_load_n(&g_cpu_map[g / 64], __ATOMIC_ACQUIRE) >> (g % 64)) & 1;
}

/* The pool (1-based slot) whose memory holds the bytes [a, a + n) (*off
   their offset), 0 if none does. *cross: one holds where they begin but not
   where they end. */
static uint32_t cpu_pool(uint64_t a, uint64_t n, uint64_t *off, bool *cross)
{
    *cross = false;
    if (!cpu_grain_hit(a)) {
        return 0;
    }
    uint32_t top = __atomic_load_n(&g_pool_top, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < top; i++) {
        const NvnPoolHost *h = &g_nvn.pools[i];
        if (!__atomic_load_n(&h->used, __ATOMIC_ACQUIRE) || (h->flags & NVN_POOL_VIRTUAL)) {
            continue;
        }
        uint32_t r = o2n_cpuaddr_in_pool(a, n, (uint64_t)(uintptr_t)h->cpu, h->size, off);
        if (r == O2N_CPUADDR_IN) {
            return i + 1;
        }
        *cross |= r == O2N_CPUADDR_CROSS;
    }
    return 0;
}

/* A buffer address the game gives the command named what, over n bytes, as a
   GPU address (see above). *noted keeps the entry's one info line. shrink:
   bytes that begin in a pool's memory and end past it are moved over their
   first byte instead of not at all (index buffers: what the GPU reads past
   the pool's end is wrong either way, the rest is right). */
static uint64_t game_buf_addr_slow(uint64_t a, uint64_t n, const char *what, bool *noted,
                                   bool shrink);

static uint64_t buf_addr(uint64_t a, uint64_t n, const char *what, bool *noted, bool shrink)
{
    if (a - NVN_SHADER_POOL_LO < NVN_SHADER_POOL_HI - NVN_SHADER_POOL_LO) {
        return shader_pool_data(a, n, what); /* above the GPU's 40 bits: never a GPU address */
    }
    if (!cpu_grain_hit(a)) {
        return a; /* no pool memory in its 2 MiB: one bit test */
    }
    uint64_t t0 = armGetSystemTick();
    uint64_t r = game_buf_addr_slow(a, n, what, noted, shrink);
    __atomic_add_fetch(&g_nvn_addr_slow, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_nvn_addr_ticks, armGetSystemTick() - t0, __ATOMIC_RELAXED);
    return r;
}

static uint64_t game_buf_addr(uint64_t a, uint64_t n, const char *what, bool *noted)
{
    return buf_addr(a, n, what, noted, false);
}

static uint64_t game_idx_addr(uint64_t a, uint64_t n, const char *what, bool *noted)
{
    return buf_addr(a, n, what, noted, true);
}

/* A GPU address the runtime gave stays as it is, whether or not pool memory
   lies at the same number; only the rest is looked up in the pools' memory. */
static uint64_t game_buf_addr_slow(uint64_t a, uint64_t n, const char *what, bool *noted,
                                   bool shrink)
{
    uint64_t off = 0;
    bool cross;
    if (gpu_given(a)) {
        static uint32_t looks; /* the note below: only the first few look */
        if (__atomic_add_fetch(&looks, 1, __ATOMIC_RELAXED) <= 16 && cpu_pool(a, n, &off, &cross)) {
            NOTE_ONCE("NVN: %s: address 0x%lx is both a pool's memory and a GPU address the "
                      "runtime gave the game; used as the GPU address",
                      what, (unsigned long)a);
        }
        return a;
    }
    uint32_t slot = cpu_pool(a, n, &off, &cross);
    if (!slot && !cross) {
        return a;
    }
    if (!slot && shrink) {
        ONCE("NVN: %s: 0x%lx bytes at 0x%lx begin in a pool's memory and end past it; the "
             "address is moved over its first byte",
             what, (unsigned long)n, (unsigned long)a);
        n = 1;
        slot = cpu_pool(a, n, &off, &cross);
    }
    if (!slot) {
        ONCE("NVN: %s: 0x%lx bytes at 0x%lx begin in a pool's memory and end past it; the "
             "address is left as it is",
             what, (unsigned long)n, (unsigned long)a);
        return a;
    }
    nvn_pool_mixed(&g_nvn.pools[slot - 1]); /* the command may write there */
    uint64_t g = slot_data_addr(slot, (int64_t)off, n, true);
    if (!__atomic_exchange_n(noted, true, __ATOMIC_RELAXED)) {
        /* What the CPU sees in the middle of the bytes now: a movie player
           may fill its source just before the copy, so a GPU result that
           differs from it means the GPU reads other memory. A pool the
           CPU may not touch is not read (its pages may be given back). */
        if (!(g_nvn.pools[slot - 1].flags & NVN_POOL_CPU_NO_ACCESS)) {
            uint64_t m = (a + n / 2) & ~3ull;
            O2N_INFO("NVN: %s: address 0x%lx is pool %u's memory + 0x%lx (a Switch 2 maps the "
                     "pool there on the GPU too); used as its GPU address 0x%lx (0x%lx bytes; "
                     "the word at +0x%lx reads %08x now)",
                     what, (unsigned long)a, slot, (unsigned long)off, (unsigned long)g,
                     (unsigned long)n, (unsigned long)(m - a),
                     *(const volatile uint32_t *)(uintptr_t)m);
        } else {
            O2N_INFO("NVN: %s: address 0x%lx is pool %u's memory + 0x%lx (a Switch 2 maps the "
                     "pool there on the GPU too); used as its GPU address 0x%lx (0x%lx bytes)",
                     what, (unsigned long)a, slot, (unsigned long)off, (unsigned long)g,
                     (unsigned long)n);
        }
    }
    return g ? g : a;
}

/* The pool (1-based slot) whose GPU block holds gpu by the index of GPU
   blocks, which holds every pool's whole-pool block and range blocks: 0 none,
   -1 the index cannot say (walk the pools). With diagnostics on, texture
   descriptors are read for each draw, and walking thousands of pools for
   each would take most of the service thread's time. */
int o2n_nvn_gpu_pool(uint64_t gpu)
{
    uint32_t slot = 0;
    int r = o2n_spanset_find(&g_nvn_gpu_spans, gpu, &slot);
    return r < 0 ? -1 : r == 1 && slot <= nvn_pools_top() ? (int)slot : 0;
}

/* The CPU address of a GPU address inside a pool that has a memory block. */
const uint8_t *o2n_nvn_gpu_to_cpu(uint64_t gpu, uint64_t size)
{
    int slot = o2n_nvn_gpu_pool(gpu);
    if (!slot) {
        return 0;
    }
    for (uint32_t i = slot > 0 ? (uint32_t)slot - 1 : 0, ptop = slot > 0 ? (uint32_t)slot : nvn_pools_top();
         i < ptop; i++) {
        NvnPoolHost *h = &g_nvn.pools[i];
        if (h->used && h->cpu && __atomic_load_n(&h->state, __ATOMIC_ACQUIRE) == 1 &&
            gpu >= h->gpu && gpu - h->gpu + size <= h->size) {
            return h->cpu + (gpu - h->gpu);
        }
    }
    return 0;
}

/* gpu_cached_pools (o2n/config.h). The Switch 2 NVN driver's
   nvnMemoryPoolFlushMappedRange and InvalidateMappedRange return at once
   (both are a bare ret), so its games treat CPU-cached pools as coherent
   with the GPU and write them without a flush: a game may have no
   CPU-uncached pool at all. The Switch 1's GPU does not see the CPU's
   caches, so a write still in a cache line never reaches it. Uncached (the
   default) maps such pools uncached for the CPU in their GPU memory blocks,
   as the Switch 1 maps a CPU-uncached pool: writes go to memory, reads are
   slow. Pools the GPU never uses (shader code, command memory: the
   runtime's own records) get no memory block and stay cached. Here, in
   game-thread code, as the game's flush calls (cache_flush) read it. */
static uint32_t g_cached_pools;

void o2n_nvn_set_cached_pools(uint32_t mode)
{
    g_cached_pools = mode;
}

bool o2n_nvn_pool_cpu_cached(uint32_t flags)
{
    return (flags & NVN_POOL_CPU_CACHED) && g_cached_pools == O2N_CACHED_POOLS_CACHED;
}

/* Set when the kernel kept a GPU memory block over a game pool cached for
   the CPU (nvn_dk.c pool_attr_check; libnx ignores the refusal, as when a
   page of the range was in an IPC call): from then on the game's flushes
   of CPU-cached pools run. */
static bool g_cached_left;

void o2n_nvn_cached_pool_left(void)
{
    __atomic_store_n(&g_cached_left, true, __ATOMIC_RELAXED);
}

static void cache_flush(const NvnPool *p, int64_t off, size_t n)
{
    NvnPoolHost *h = pool_host(p);
    /* With gpu_cached_pools = uncached (the default) there is nothing to
       clean or invalidate: memory a GPU block covers is uncached for the
       CPU, and memory no block covers is cleaned when one is made (libnx's
       nvMapCreate, and the kernel when it changes the attribute). Unless a
       block stayed cached (g_cached_left). */
    bool cached = o2n_nvn_pool_cpu_cached(h ? h->flags : 0) ||
                  (h && (h->flags & NVN_POOL_CPU_CACHED) &&
                   __atomic_load_n(&g_cached_left, __ATOMIC_RELAXED));
    if (!h || !h->cpu || !cached || off < 0 || (uint64_t)off >= h->size || !n) {
        return; /* no CPU memory (a virtual pool) or nothing cached */
    }
    if ((uint64_t)off + n > h->size) {
        n = (size_t)(h->size - (uint64_t)off);
    }
    /* Lazy memory not mapped yet holds nothing to clean, and dc civac there
       faults and maps it: a flush of a large new pool would map all of it
       and can run out of memory. Only mapped chunks are flushed. */
    const O2nCommit *c = &g_o2n_commit;
    uint64_t a = (uint64_t)(uintptr_t)(h->cpu + off), end = a + n;
    if (!o2n_commit_inside(c, a)) {
        dcache_flush(h->cpu + off, n);
        return;
    }
    uint64_t ch = 1ull << c->shift, run = 0;
    for (; a < end; a = (a & ~(ch - 1)) + ch) {
        bool m = o2n_commit_mapped(c, a);
        if (m && !run) {
            run = a;
        } else if (!m && run) {
            dcache_flush((void *)(uintptr_t)run, a - run);
            run = 0;
        }
    }
    if (run) {
        dcache_flush((void *)(uintptr_t)run, end - run);
    }
}

/* --- watched textures: how their data arrives (diagnostic) --------------------
 *
 * Watched are packaged textures and block-compressed ones (asset data). Data
 * the game puts into a texture's storage itself (a CPU write or a raw buffer
 * copy) is tiled for the Switch 2, whose GOBs swap offset bits 5 and 6
 * against the X1 (the 32-byte chunks at +32 and +64 of every 128 bytes trade
 * places); data written through the GPU or WriteTexels is tiled by whoever
 * writes it. Converting needs the moment the data is in the storage, and the
 * game writes it after nvnTextureInitialize (its loader allocates the
 * storage just before). This tracker finds out how:
 * a signature of the first 4 KiB of the storage is taken at init and compared
 * at the first registration, at each supervisor status tick and at the stop
 * (a CPU write, flushed or not), and GPU writes into the storage are noted (a
 * buffer copy over its address range, or a texture-targeted copy or
 * WriteTexels, which the GPU or the runtime tiles itself). The first
 * PKG_TRACK watched textures are tracked; nothing is changed. */

#define PKG_TRACK 256
#define PKG_SAMPLE 4096u
#define PKG_ZERO_INIT 0x1u   /* first bytes zero at nvnTextureInitialize */
#define PKG_REGISTERED 0x2u  /* registered in a texture pool */
#define PKG_DATA_AT_REG 0x4u /* changed since init by the first registration */
#define PKG_FLUSHED 0x8u     /* a FlushMappedRange covered its storage */
#define PKG_COPIED 0x10u     /* a CopyBufferToBuffer wrote into its storage */
#define PKG_CHANGED 0x20u    /* the first bytes differ from init (any check) */
#define PKG_TEX_WRITE 0x40u  /* a texture-targeted copy or WriteTexels wrote it */
#define PKG_LOG_FIRST 8u     /* per-texture lines for the first eight only */

typedef struct {
    const NvnPool *pool; /* the game's object: read only on the game thread at init */
    uint32_t tex_slot;
    uint32_t pool_slot;
    uint32_t pool_serial; /* the runtime's pool record's serial at init */
    const uint8_t *cpu;   /* NULL: not CPU-visible */
    uint64_t off, size, gpu;
    uint64_t sig; /* signature of the first bytes at init (0: all zero) */
    uint32_t state;
    uint32_t ready; /* set (release) once the fields above are filled */
} PkgTrack;

static PkgTrack g_pkg[PKG_TRACK];

static bool pkg_watched(const NvnTex *t)
{
    return t->has_layout || format_block_w(t->format) > 1;
}
static uint32_t g_pkg_n; /* entries claimed */
/* Pool slots (0: a slot out of range) some entry lies in, set when the
   entry is made (entries stay): a game's flush of any other pool walks
   none of them. */
static uint8_t g_pkg_in_pool[NVN_MAX_POOLS + 1];
static uint32_t g_pkg_total;
static uint32_t g_pkg_events; /* bumped on every state change, for the status line */
static uint32_t g_pkg_ticks;  /* supervisor status checks so far */

/* The filled entry i, or NULL. */
static PkgTrack *pkg_entry(uint32_t i)
{
    return __atomic_load_n(&g_pkg[i].ready, __ATOMIC_ACQUIRE) ? &g_pkg[i] : NULL;
}

static uint32_t pkg_count(void)
{
    uint32_t n = __atomic_load_n(&g_pkg_n, __ATOMIC_RELAXED);
    return n < PKG_TRACK ? n : PKG_TRACK;
}

/* Sets bits in an entry's state; returns the bits that were already set. */
static uint32_t pkg_mark(PkgTrack *e, uint32_t bits)
{
    uint32_t old = __atomic_fetch_or(&e->state, bits, __ATOMIC_RELAXED);
    if ((old & bits) != bits) {
        __atomic_add_fetch(&g_pkg_events, 1, __ATOMIC_RELAXED);
    }
    return old;
}

/* Signature of the first 4 KiB (or less) of a storage range; 0 only when all
   of it is zero (or practically never otherwise). */
static uint64_t pkg_sig(const uint8_t *p, uint64_t n)
{
    if (!p) {
        return 0;
    }
    uint64_t lim = n < PKG_SAMPLE ? n : PKG_SAMPLE, h = 0, any = 0;
    for (uint64_t i = 0; i + 8 <= lim; i += 8) {
        uint64_t w = *(const volatile uint64_t *)(p + i);
        any |= w;
        h = (h << 7 | h >> 57) ^ w;
        h *= 0x9E3779B97F4A7C15ull;
    }
    return any ? (h ? h : 1) : 0;
}

/* Whether the entry's pool is still the one it was made on. Asked from the
   runtime's own pool record: the supervisor thread must not read the game's
   NvnPool object, whose memory the game may have freed and unmapped. */
static bool pkg_pool_alive(const PkgTrack *e)
{
    uint32_t s = e->pool_slot;
    if (!s || s > NVN_MAX_POOLS) {
        return false;
    }
    const NvnPoolHost *h = &g_nvn.pools[s - 1];
    return __atomic_load_n(&h->used, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&h->serial, __ATOMIC_RELAXED) == e->pool_serial;
}

/* Whether the bytes pkg_check reads (the signature sample, and the 72 bytes
   of its log line) are mapped readable now. The supervisor thread has no
   fault handler for lazy or given-back memory of a live pool. */
static bool pkg_mapped(const PkgTrack *e)
{
    uint64_t want = e->size < PKG_SAMPLE ? e->size : PKG_SAMPLE;
    want = ((want < 72 ? 72 : want) + 15) & ~15ull; /* as pkg_check's safe copy reads */
    uint64_t a = (uint64_t)(uintptr_t)e->cpu, end = a + want;
    while (a < end) {
        MemoryInfo mi;
        u32 pi;
        /* Mapped for the GPU (DeviceShared) or uncached for the CPU (the
           default gpu_cached_pools) is still plain memory to read;
           IPC-locked or borrowed is passed over. */
        if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || !(mi.perm & Perm_R) || mi.type == 0 ||
            mi.addr + mi.size <= a ||
            (mi.attr & ~(u32)(MemAttr_IsDeviceMapped | MemAttr_IsUncached))) {
            return false;
        }
        a = mi.addr + mi.size;
    }
    return true;
}

static void pkg_summary(const char *why)
{
    uint32_t n = pkg_count();
    uint32_t zi = 0, reg = 0, dr = 0, ch = 0, fl = 0, cp = 0, tw = 0, unconv = 0;
    for (uint32_t i = 0; i < n; i++) {
        PkgTrack *e = pkg_entry(i);
        if (!e) {
            continue;
        }
        uint32_t s = __atomic_load_n(&e->state, __ATOMIC_RELAXED);
        zi += !!(s & PKG_ZERO_INIT);
        reg += !!(s & PKG_REGISTERED);
        dr += !!(s & PKG_DATA_AT_REG);
        ch += !!(s & PKG_CHANGED);
        fl += !!(s & PKG_FLUSHED);
        cp += !!(s & PKG_COPIED);
        tw += !!(s & PKG_TEX_WRITE);
        /* In a CPU-visible pool, data present at nvnTextureInitialize is
           converted from the Switch 2's tiling there (raw_init), and what a
           flush covers at the flush (raw_flush); a change without either is
           drawn unconverted. */
        unconv += e->cpu && (s & PKG_CHANGED) &&
                  !(s & (PKG_FLUSHED | PKG_COPIED | PKG_TEX_WRITE));
    }
    static bool unconv_said;
    if (unconv && !__atomic_exchange_n(&unconv_said, true, __ATOMIC_RELAXED)) {
        O2N_ERR("NVN: %u packaged texture(s) in a CPU-visible pool changed after "
                "nvnTextureInitialize without a flush: the new data is drawn in the Switch 2's "
                "tiling, not converted",
                unconv);
    }
    O2N_INFO("NVN: watched textures (%s): %u made, %u tracked; empty at init %u; registered "
             "%u, changed by then %u; changed at any check %u; flushed by the game %u; GPU "
             "buffer copy into the storage %u; texture copy or WriteTexels %u",
             why, __atomic_load_n(&g_pkg_total, __ATOMIC_RELAXED), n, zi, reg, dr, ch, fl, cp,
             tw);
}

/* skip: bytes of levels left out at the storage's start (tex_cut): the
   entry watches the storage from the cut on, since those bytes are given
   back and a read would map them again. */
static void pkg_init(const NvnTex *t, uint64_t skip)
{
    uint32_t total = __atomic_add_fetch(&g_pkg_total, 1, __ATOMIC_RELAXED);
    if (total == 64 || total == 512 || total % 4096 == 0) {
        pkg_summary("so far");
    }
    const NvnPool *p = t->pool;
    if (!p || p->magic != NVN_POOL_MAGIC) {
        return;
    }
    uint32_t i = __atomic_fetch_add(&g_pkg_n, 1, __ATOMIC_RELAXED);
    if (i >= PKG_TRACK) {
        return;
    }
    PkgTrack *e = &g_pkg[i];
    e->pool = p;
    e->tex_slot = t->slot;
    e->pool_slot = p->slot;
    e->pool_serial = p->slot && p->slot <= NVN_MAX_POOLS
                         ? __atomic_load_n(&g_nvn.pools[p->slot - 1].serial, __ATOMIC_RELAXED)
                         : 0;
    skip = skip < t->storage_size ? skip : 0;
    e->off = (uint64_t)t->off + skip;
    e->size = t->storage_size - skip;
    e->cpu = (p->flags & NVN_POOL_CPU_NO_ACCESS) || !p->mem ? NULL : p->mem + t->off + skip;
    e->gpu = t->gpu;
    e->sig = pkg_sig(e->cpu, e->size);
    e->state = e->cpu && !e->sig ? PKG_ZERO_INIT : 0;
    __atomic_store_n(&g_pkg_in_pool[p->slot <= NVN_MAX_POOLS ? p->slot : 0], 1,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&e->ready, 1, __ATOMIC_RELEASE);
    if (i < PKG_LOG_FIRST) {
        O2N_INFO("NVN: watched texture %u (format 0x%x, %dx%d, %d levels, %s): pool %u flags "
                 "0x%x, offset 0x%lx, 0x%lx bytes, layout bytes %02x %02x; storage %s at init",
                 t->slot, t->format, t->width, t->height, t->levels,
                 t->has_layout ? "packaged" : "compressed", p->slot, p->flags,
                 (unsigned long)t->off, (unsigned long)t->storage_size, t->layout[0],
                 t->layout[1],
                 !e->cpu ? "not CPU-visible" : (e->state & PKG_ZERO_INIT) ? "empty" : "filled");
    }
}

/* Compares the entry's first bytes with init; logs the first change. when
   and tick (the supervisor's status count, 0 before the first) say where.
   safe: the supervisor's status check, which reads a copy made with the
   safe read (o2n_safe_copy, passed in) into its own buffer: a plain read of lazy
   memory that faults would take the supervisor itself into the lazy fault
   path, where a map that fails waits for the supervisor's own pass. */
static void pkg_check(PkgTrack *e, uint32_t i, const char *when, uint32_t tick,
                      int (*safe)(void *, const void *, size_t))
{
    if (!e->cpu || (__atomic_load_n(&e->state, __ATOMIC_RELAXED) & PKG_CHANGED)) {
        return;
    }
    static uint8_t copy[PKG_SAMPLE] __attribute__((aligned(16))); /* supervisor only */
    const uint8_t *b = e->cpu;
    uint64_t n = e->size;
    if (safe) {
        uint64_t want = n < PKG_SAMPLE ? n : PKG_SAMPLE;
        want = ((want < 72 ? 72 : want) + 15) & ~15ull; /* the safe copy reads 16 bytes a step */
        if (safe(copy, b, want) != 0) {
            return; /* not readable now: checked again at the next status */
        }
        b = copy;
        n = n < PKG_SAMPLE ? n : PKG_SAMPLE;
    }
    if (pkg_sig(b, n) == e->sig ||
        (pkg_mark(e, PKG_CHANGED) & PKG_CHANGED) || i >= PKG_LOG_FIRST) {
        return;
    }
    O2N_INFO("NVN: watched texture %u changed since init (%s, status tick %u): %08x %08x %08x "
             "%08x | +32: %08x %08x | +64: %08x %08x",
             e->tex_slot, when, tick, o2n_rd32(b), o2n_rd32(b + 4),
             o2n_rd32(b + 8), o2n_rd32(b + 12), o2n_rd32(b + 32), o2n_rd32(b + 36),
             o2n_rd32(b + 64), o2n_rd32(b + 68));
}

static void pkg_register(uint32_t tex_slot)
{
    uint32_t n = pkg_count();
    for (uint32_t i = 0; i < n; i++) {
        PkgTrack *e = pkg_entry(i);
        if (!e || e->tex_slot != tex_slot || (pkg_mark(e, PKG_REGISTERED) & PKG_REGISTERED)) {
            continue;
        }
        bool before = __atomic_load_n(&e->state, __ATOMIC_RELAXED) & PKG_CHANGED;
        pkg_check(e, i, "at its first registration",
                  __atomic_load_n(&g_pkg_ticks, __ATOMIC_RELAXED), NULL);
        if (!before && (__atomic_load_n(&e->state, __ATOMIC_RELAXED) & PKG_CHANGED)) {
            pkg_mark(e, PKG_DATA_AT_REG);
        } else if (i < PKG_LOG_FIRST) {
            O2N_INFO("NVN: watched texture %u registered; storage %s", tex_slot,
                     !e->cpu ? "not CPU-visible"
                     : before ? "changed before" : "as at init");
        }
        if (i == 15) {
            pkg_summary("16 tracked registered");
        }
    }
}

static void pkg_flush(const NvnPool *p, int64_t off, size_t n)
{
    if (!p || !__atomic_load_n(&g_pkg_in_pool[p->slot <= NVN_MAX_POOLS ? p->slot : 0],
                               __ATOMIC_RELAXED)) {
        return;
    }
    uint32_t cnt = pkg_count();
    for (uint32_t i = 0; i < cnt && p; i++) {
        PkgTrack *e = pkg_entry(i);
        if (e && e->pool_slot == p->slot && (uint64_t)off < e->off + e->size &&
            (uint64_t)off + n > e->off && !(pkg_mark(e, PKG_FLUSHED) & PKG_FLUSHED) &&
            i < PKG_LOG_FIRST) {
            O2N_INFO("NVN: watched texture %u: the game flushed its storage (CPU write)",
                     e->tex_slot);
        }
    }
}

static void pkg_copy(uint64_t dst, size_t n)
{
    uint32_t cnt = pkg_count();
    for (uint32_t i = 0; i < cnt; i++) {
        PkgTrack *e = pkg_entry(i);
        if (e && e->gpu && dst < e->gpu + e->size && dst + n > e->gpu &&
            !(pkg_mark(e, PKG_COPIED) & PKG_COPIED) && i < PKG_LOG_FIRST) {
            O2N_INFO("NVN: watched texture %u: a GPU buffer copy writes into its storage "
                     "(0x%lx bytes)",
                     e->tex_slot, (unsigned long)n);
        }
    }
}

/* --- Switch 2 tiled data the CPU writes ---------------------------------------
 *
 * The game loads its block-linear textures by writing their file data, which
 * its tools tiled for the Switch 2, straight into the storage and flushing
 * it. The Switch 2's GOBs swap offset bits 5 and 6 against the X1's (as an
 * emulator's decoder, NativeGobOffset, has it): of every 128 bytes, the
 * 32-byte chunks at +32 and +64 trade places. At the game's flush the
 * runtime exchanges them in place. Block heights and mip offsets are taken
 * to be equal (the runtime gives textures NVN's block heights, and NVN2 is
 * taken to pick the same ones).
 *
 * A texture is a candidate from nvnTextureInitialize until its whole storage
 * has been converted: block-linear, not a render target (COMPRESSIBLE,
 * DISPLAY), in a CPU-visible pool. It stops being one when the GPU writes it
 * (a texture copy, WriteTexels, a render target or image binding) or it is
 * finalized. A flush converts the part of a candidate's storage it covers;
 * the converted range is kept so no byte is exchanged twice, and a part the
 * exchange leaves unchanged (both chunks equal, zeros) does not count as
 * converted.
 *
 * A game may also write the data before nvnTextureInitialize and never
 * flush after. So an asset texture (packaged or block-compressed) whose
 * storage is not empty at init is converted there (raw_init), its whole
 * storage at once. Its mark after the exchange (RawMark: raw_sig's
 * samples and two probes) is kept twice: in the candidate, so a later flush
 * of the same data converts nothing and a flush of data the game wrote again
 * is converted as any; and in a table by CPU address, so a texture made again
 * over data already converted (after the first was finalized, or in a pool
 * made again over the same memory) is not exchanged a second time.
 *
 * Storage a flush converted whole goes into that table too (raw_flush). A
 * game may load a texture into the same storage more than once, each time
 * making the texture, writing the file's bytes and flushing. Without that
 * entry the next init would find the converted copy and exchange it back,
 * and the flush of the same bytes would then find nothing to convert. With
 * it, the init leaves the old copy, and the flush sees the new copy by the
 * probes below.
 *
 * The samples alone cannot tell converted data from the same data written
 * again in the Switch 2's order wherever the exchange changes nothing (both
 * chunks equal: flat colour). So the mark also keeps two probes: words of
 * 128-byte units whose chunks differ, as they read after the exchange. Data
 * counts as converted only where its samples and both probes match
 * (raw_holds): the same data in the Switch 2's order reads the probes'
 * words exchanged. Data with no unequal chunks has no
 * probe and never counts as converted (converting it again changes
 * nothing; other data written over it since is converted).
 *
 * A texture with levels left out (texture_size, tex_cut) is a candidate for
 * the part from the cut on only: that part is what is converted, signed and
 * compared, and the bytes of the levels left out are never read, since they
 * are given back after the texture's image is made (a read would map them
 * again as zero). Its entries keep where its storage starts (base, and the
 * table's cpu), so a texture made over the same storage still meets them. */

#define RAW_MAX 4096u
#define RAW_LOG_FIRST 8u
#define RAW_LOG_MORE 32u /* lines for rarer events (raw_init, raw_flush) */

/* What converted storage reads as (raw_mark, raw_holds). */
#define RAW_PROBES 2u
#define RAW_NO_PROBE 0xFFFFFFFFu
typedef struct {
    uint64_t sig; /* raw_sig after the exchange */
    /* Probes: the word index (from the storage's start) of a word at +32 of
       a 128-byte unit, a its value there and b the word 32 bytes on, with
       a != b; RAW_NO_PROBE: none. */
    uint32_t at[RAW_PROBES], a[RAW_PROBES], b[RAW_PROBES];
} RawMark;

typedef struct {
    uint32_t slot, pool_slot;
    uint64_t off, end; /* the storage from its cut on (all of it if none), pool offsets */
    uint64_t lo, hi;   /* its converted part (lo == hi: none yet) */
    uint64_t gpu;
    RawMark mark; /* converted at init (raw_init): the storage after the exchange */
    bool at_init;
    bool again; /* raw_init found it converted before and left it */
    uint64_t base; /* where the storage starts (off without the levels left out) */
} RawTex;

/* Storage converted whole, at init (raw_init) or by the game's flushes
   (raw_flush), by CPU address: a table of RAW_INIT_MAX slots, each address in
   a window of RAW_INIT_WAYS slots from its hash; a full window replaces its
   entry noted first. 56 bytes a slot. Under g_raw_lock. */
#define RAW_INIT_MAX 16384u
#define RAW_INIT_WAYS 8u
typedef struct {
    uint64_t cpu;        /* the storage's start; 0: a free slot */
    uint32_t size, skip; /* bytes; skip: levels left out at its start (tex_cut) */
    uint32_t stamp;      /* when it was noted */
    bool flush;          /* converted by flushes (raw_flush), not at init */
    RawMark mark;        /* of the storage from skip on */
} RawInit;
static RawInit g_raw_init[RAW_INIT_MAX];
static uint32_t g_raw_init_stamp;
static uint64_t g_raw_init_done, g_raw_init_bytes, g_raw_init_again, g_raw_init_flushed,
    g_raw_init_rewritten, g_raw_init_overlaps, g_raw_init_grown, g_raw_taken,
    g_raw_init_noted_flush, g_raw_init_big_logged, g_raw_init_again_rewritten;

static RawTex g_raw[RAW_MAX];
static uint32_t g_raw_n;
static O2nSpin g_raw_lock = O2N_SPIN_INIT;
/* Candidates by their pool's slot (0: a slot out of range), so that a flush
   of a pool with none walks nothing: a game may hold thousands of
   candidates and flush buffers often. Changed under g_raw_lock; raw_flush
   reads it without, as it does g_raw_n. */
static uint16_t g_raw_in_pool[NVN_MAX_POOLS + 1];

static uint32_t raw_pool_ix(uint32_t slot)
{
    return slot <= NVN_MAX_POOLS ? slot : 0;
}
/* Under g_raw_lock: */
static uint64_t g_raw_made, g_raw_done, g_raw_partial, g_raw_bytes, g_raw_gone, g_raw_full,
    g_raw_split, g_raw_alias, g_raw_copies;
static uint64_t g_raw_logged; /* g_raw_done when the last summary was written */
static uint64_t g_raw_init_logged; /* inits counted then (raw_init) */

/* Exchanges the 32-byte chunks at +32 and +64 of every 128 bytes; whether
   any pair differed. */
static bool raw_swap(uint8_t *p, uint64_t n)
{
    uint64_t diff = 0;
    for (uint64_t i = 0; i + 128 <= n; i += 128) {
        uint64_t *a = (uint64_t *)(p + i + 32), *b = (uint64_t *)(p + i + 64);
        for (int k = 0; k < 4; k++) {
            uint64_t x = a[k], y = b[k];
            diff |= x ^ y;
            a[k] = y;
            b[k] = x;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    return diff != 0;
}

/* A signature of n bytes of storage: 16 samples of 512 bytes spread evenly
   from its start to its end (pkg_sig), so data written over any sizeable
   part of it changes the signature; 0 if every sample is zero. */
#define RAW_SIG_SAMPLES 16u
#define RAW_SIG_BYTES 512u
static uint64_t raw_sig(const uint8_t *p, uint64_t n)
{
    if (n <= RAW_SIG_SAMPLES * RAW_SIG_BYTES) {
        return pkg_sig(p, n);
    }
    uint64_t h = 0, any = 0, span = n - RAW_SIG_BYTES;
    for (uint64_t i = 0; i < RAW_SIG_SAMPLES; i++) {
        uint64_t at = (span * i / (RAW_SIG_SAMPLES - 1)) & ~127ull;
        uint64_t v = pkg_sig(p + at, RAW_SIG_BYTES);
        any |= v;
        h = (h << 23 | h >> 41) ^ (v + 0x632BE59BD9B4E019ull * (i + 1));
        h *= 0x9E3779B97F4A7C15ull;
    }
    return any ? (h ? h : 1) : 0;
}

static bool page_mapped(const void *p);

/* raw_sig, but only where every byte it reads is mapped: false (and nothing
   read) if a sample lies in memory never mapped or given back, which a read
   would map again as zero. */
static bool raw_sig_mapped(const uint8_t *p, uint64_t n, uint64_t *out)
{
    if (n <= RAW_SIG_SAMPLES * RAW_SIG_BYTES) {
        uint64_t lim = n < PKG_SAMPLE ? n : PKG_SAMPLE;
        if (!lim || !page_mapped(p) || !page_mapped(p + lim - 1)) {
            return false;
        }
    } else {
        uint64_t span = n - RAW_SIG_BYTES;
        for (uint64_t i = 0; i < RAW_SIG_SAMPLES; i++) {
            uint64_t at = (span * i / (RAW_SIG_SAMPLES - 1)) & ~127ull;
            if (!page_mapped(p + at) || !page_mapped(p + at + RAW_SIG_BYTES - 1)) {
                return false;
            }
        }
    }
    *out = raw_sig(p, n);
    return true;
}

/* A probe for raw_mark: the first word pair from byte `from` (a multiple of
   128) on that differs between the chunks at +32 and +64 of a 128-byte unit,
   in pages that are mapped (a read elsewhere would map them again as zero). */
static bool raw_probe(const uint8_t *p, uint64_t n, uint64_t from, uint32_t *at, uint32_t *a,
                      uint32_t *b)
{
    bool mapped = false;
    for (uint64_t i = from; i + 128 <= n; i += 128) {
        if (i == from || !(((uintptr_t)(p + i)) & 0xFFF)) {
            mapped = page_mapped(p + i);
        }
        if (!mapped) {
            continue;
        }
        const volatile uint32_t *x = (const volatile uint32_t *)(p + i + 32);
        const volatile uint32_t *y = (const volatile uint32_t *)(p + i + 64);
        for (uint32_t k = 0; k < 8; k++) {
            uint32_t u = x[k], v = y[k];
            if (u != v && (i + 32) / 4 + k < RAW_NO_PROBE) {
                *at = (uint32_t)((i + 32) / 4 + k);
                *a = u;
                *b = v;
                return true;
            }
        }
    }
    return false;
}

/* The mark of n bytes of converted storage: raw_sig, and probes from its
   start and from its middle on. */
static void raw_mark(const uint8_t *p, uint64_t n, RawMark *m)
{
    m->sig = raw_sig(p, n);
    for (uint32_t i = 0; i < RAW_PROBES; i++) {
        m->at[i] = RAW_NO_PROBE;
        m->a[i] = m->b[i] = 0;
    }
    if (!raw_probe(p, n, 0, &m->at[0], &m->a[0], &m->b[0])) {
        return; /* no unequal chunks: the exchange changes nothing */
    }
    uint64_t mid = (n / 2) & ~127ull;
    if ((uint64_t)m->at[0] * 4 < mid) {
        raw_probe(p, n, mid, &m->at[1], &m->a[1], &m->b[1]);
    }
}

/* Whether n bytes of storage still hold what their mark was taken from:
   the same samples, and every probe's words as they were (not exchanged).
   A mark with no probe never holds: its data read the same in both orders,
   so converting it again changes nothing, and data written over it since
   (in places no sample reads) is converted. mapped: only where every byte
   read is mapped (raw_sig_mapped). */
static bool raw_holds(const uint8_t *p, uint64_t n, const RawMark *m, bool mapped)
{
    uint64_t s = 0;
    if (mapped) {
        if (!raw_sig_mapped(p, n, &s)) {
            return false;
        }
    } else {
        s = raw_sig(p, n);
    }
    if (s != m->sig || m->at[0] == RAW_NO_PROBE) {
        return false;
    }
    for (uint32_t i = 0; i < RAW_PROBES; i++) {
        if (m->at[i] == RAW_NO_PROBE) {
            continue;
        }
        const uint8_t *w = p + (uint64_t)m->at[i] * 4;
        if ((uint64_t)m->at[i] * 4 + 36 > n || !page_mapped(w)) {
            return false;
        }
        if (*(const volatile uint32_t *)w != m->a[i] ||
            *(const volatile uint32_t *)(w + 32) != m->b[i]) {
            return false;
        }
    }
    return true;
}

/* The first slot of an address's window in g_raw_init. */
static uint32_t raw_init_hash(uint64_t cpu)
{
    return (uint32_t)(((cpu >> 7) * 0x9E3779B97F4A7C15ull) >> 40) & (RAW_INIT_MAX - 1);
}

/* Notes storage converted whole (from skip on, its mark taken after the
   exchange): a slot of the same storage is taken again, else a free one, else
   the one noted first in the window. Lock held. */
static void raw_init_note(uint64_t cpu, uint64_t size, uint64_t skip, const RawMark *m,
                          bool flush)
{
    if (!cpu || size > UINT32_MAX || skip >= size) {
        return;
    }
    uint32_t h0 = raw_init_hash(cpu), pick = RAW_INIT_MAX, oldest = RAW_INIT_MAX;
    for (uint32_t k = 0; k < RAW_INIT_WAYS && pick == RAW_INIT_MAX; k++) {
        uint32_t i = (h0 + k) & (RAW_INIT_MAX - 1);
        const RawInit *r = &g_raw_init[i];
        if (r->cpu == cpu && r->size == size && r->skip == skip) {
            pick = i;
        } else if (!r->cpu) {
            oldest = oldest == RAW_INIT_MAX || g_raw_init[oldest].cpu ? i : oldest;
        } else if (oldest == RAW_INIT_MAX ||
                   (g_raw_init[oldest].cpu &&
                    g_raw_init_stamp - r->stamp > g_raw_init_stamp - g_raw_init[oldest].stamp)) {
            oldest = i;
        }
    }
    if (pick == RAW_INIT_MAX) {
        pick = oldest;
    }
    g_raw_init[pick] = (RawInit){.cpu = cpu,
                                 .size = (uint32_t)size,
                                 .skip = (uint32_t)skip,
                                 .stamp = g_raw_init_stamp++,
                                 .flush = flush,
                                 .mark = *m};
}

/* Removes candidate i. Lock held. */
static void raw_remove(uint32_t i)
{
    NvnTexHost *h = nvn_tex_host(g_raw[i].slot);
    if (h) {
        __atomic_store_n(&h->raw, 0, __ATOMIC_RELAXED);
    }
    __atomic_fetch_sub(&g_raw_in_pool[raw_pool_ix(g_raw[i].pool_slot)], 1, __ATOMIC_RELAXED);
    g_raw[i] = g_raw[--g_raw_n];
}

/* Whether candidate o, converted at its init, still holds what it was left
   with (its mark). Lock held. */
static bool raw_intact(const NvnPool *p, const RawTex *o)
{
    return raw_holds(p->mem + o->off, o->end - o->off, &o->mark, false);
}

/* Whether the texture became a candidate (not one over a candidate's
   storage). at_init: raw_init runs for it next (pkg_watched). skip: bytes of
   levels left out at the storage's start (tex_cut), never read. */
static bool raw_add(const NvnTex *t, bool at_init, uint64_t skip)
{
    const NvnPool *p = t->pool;
    if (t->target == NVN_TARGET_BUFFER || !p || p->magic != NVN_POOL_MAGIC || !p->mem ||
        (p->flags & NVN_POOL_CPU_NO_ACCESS) || t->off < 0 || (t->off & 127) ||
        t->storage_size < 128 || (t->storage_size & 127) || (skip & 127) ||
        skip >= t->storage_size ||
        (t->flags & (NVN_TEX_LINEAR | NVN_TEX_LINEAR_RENDER_TARGET | NVN_TEX_COMPRESSIBLE |
                     NVN_TEX_DISPLAY))) {
        return false;
    }
    NvnTexHost *h = nvn_tex_host(t->slot);
    if (!h) {
        return false;
    }
    uint64_t off = (uint64_t)t->off;
    o2n_spin_lock(&g_raw_lock);
    for (uint32_t i = 0; i < g_raw_n; i++) {
        /* A second texture over the same storage: the first one converts it.
           Unless the first was converted at its init and the game has written
           other data there since, or the second reaches further: then the
           second takes its place, and raw_init converts what the first did
           not cover (only if raw_init runs for it: else a later flush would
           convert the first one's part again). */
        if (g_raw[i].pool_slot == p->slot && g_raw[i].base == off) {
            if (at_init && g_raw[i].at_init &&
                (off + t->storage_size > g_raw[i].end || !raw_intact(p, &g_raw[i]))) {
                g_raw_taken++;
                raw_remove(i);
                break;
            }
            g_raw_alias++;
            o2n_spin_unlock(&g_raw_lock);
            return false;
        }
    }
    if (g_raw_n == RAW_MAX) {
        g_raw_full++;
        raw_remove(0);
    }
    g_raw[g_raw_n++] = (RawTex){.slot = t->slot,
                                .pool_slot = p->slot,
                                .off = off + skip,
                                .end = off + t->storage_size,
                                .gpu = t->gpu,
                                .base = off};
    __atomic_fetch_add(&g_raw_in_pool[raw_pool_ix(p->slot)], 1, __ATOMIC_RELAXED);
    g_raw_made++;
    __atomic_store_n(&h->raw, 1, __ATOMIC_RELAXED);
    o2n_spin_unlock(&g_raw_lock);
    return true;
}

/* An asset texture just made a candidate (raw_add) whose storage holds data
   at nvnTextureInitialize: converted there, except for what an earlier init
   at the same address converted and still holds (the list's signature over
   that init's size: a texture over the same data with fewer levels, or more,
   is not converted twice). Storage that starts elsewhere but overlaps a
   candidate converted at its init is counted and logged, not handled.
   skip: bytes of levels left out at the storage's start (tex_cut): not
   read, not converted. An earlier init's part counts as converted up to
   its end, the levels it left out included (they were given back, and an
   exchange would map them again). Game thread. */
static void raw_init(const NvnTex *t, uint64_t skip)
{
    const NvnPool *p = t->pool;
    uint8_t *s = p->mem + t->off;
    uint64_t n = t->storage_size;
    if (skip >= n) {
        return;
    }
    uint64_t kn = n - skip;
    if (!pkg_sig(s + skip, kn < PKG_SAMPLE ? kn : PKG_SAMPLE)) {
        return; /* empty: the game fills it later, a flush converts it */
    }
    uint64_t cpu = (uint64_t)(uintptr_t)s, room = p->size - (uint64_t)t->off;
    bool swapped = false;
    uint64_t covered = 0;
    RawMark mark;
    o2n_spin_lock(&g_raw_lock);
    RawTex *e = NULL;
    for (uint32_t i = 0; i < g_raw_n && !e; i++) {
        e = g_raw[i].slot == t->slot ? &g_raw[i] : NULL;
    }
    if (!e) {
        o2n_spin_unlock(&g_raw_lock);
        return;
    }
    bool by_flush = false; /* the entry that covered it: converted by flushes */
    for (uint32_t k = 0, h0 = raw_init_hash(cpu); k < RAW_INIT_WAYS; k++) {
        const RawInit *r = &g_raw_init[(h0 + k) & (RAW_INIT_MAX - 1)];
        if (r->cpu == cpu && r->size > covered && r->size <= room && r->skip < r->size &&
            raw_holds(s + r->skip, r->size - r->skip, &r->mark, true)) {
            covered = r->size;
            by_flush = r->flush;
        }
    }
    uint64_t from = covered > skip ? covered : skip;
    bool again = from >= n;
    if (again) {
        g_raw_init_again++;
    } else {
        swapped = raw_swap(s + from, n - from);
        dcache_flush(s + from, n - from);
        g_raw_init_done++;
        g_raw_init_bytes += n - from;
        g_raw_init_grown += covered != 0;
    }
    raw_mark(s + skip, kn, &mark);
    if (!again) {
        raw_init_note(cpu, n, skip, &mark, false);
    }
    e->lo = e->off;
    e->hi = e->end;
    e->at_init = true;
    e->again = again;
    e->mark = mark;
    /* Overlap with a candidate converted at its init that starts elsewhere. */
    uint32_t o_slot = 0;
    uint64_t o_off = 0, o_end = 0;
    for (uint32_t i = 0; i < g_raw_n && !o_slot; i++) {
        const RawTex *o = &g_raw[i];
        if (o != e && o->pool_slot == e->pool_slot && o->at_init && o->off != e->off &&
            o->off < e->end && o->end > e->off) {
            o_slot = o->slot;
            o_off = o->off;
            o_end = o->end;
        }
    }
    uint64_t ko = o_slot ? ++g_raw_init_overlaps : 0;
    /* Lines: the first RAW_LOG_FIRST conversions (the self-test's among
       them), then up to RAW_LOG_MORE more of 512 KiB or larger; up to
       RAW_LOG_MORE textures found converted before. */
    bool log = again ? g_raw_init_again <= RAW_LOG_MORE
                     : g_raw_init_done <= RAW_LOG_FIRST ||
                           (n >= 0x80000 && ++g_raw_init_big_logged <= RAW_LOG_MORE);
    o2n_spin_unlock(&g_raw_lock);
    if (log) {
        O2N_INFO("NVN: texture %u (format 0x%x, %dx%d, %d levels): Switch 2 tiled data in its "
                 "storage at init (pool %u + 0x%lx, 0x%lx bytes): %s",
                 t->slot, t->format, t->width, t->height, t->levels, p->slot,
                 (unsigned long)t->off, (unsigned long)n,
                 again && by_flush ? "converted before by a flush, left as it is"
                 : again           ? "converted before at an init, left as it is"
                 : covered         ? "converted past the part converted before"
                 : swapped         ? "converted there"
                                   : "converted there (the exchange changed nothing)");
    }
    if (ko && ko <= RAW_LOG_FIRST) {
        O2N_INFO("NVN: texture %u (pool %u + 0x%lx..0x%lx) overlaps texture %u (+ 0x%lx..0x%lx), "
                 "both converted at their init: the shared part was converted again if "
                 "it still held the other's data",
                 t->slot, p->slot, (unsigned long)t->off, (unsigned long)(t->off + (int64_t)n),
                 o_slot, (unsigned long)o_off, (unsigned long)o_end);
    }
}

/* The texture is no candidate any more (finalized, or the GPU writes it). */
static void raw_drop(const NvnTex *t, bool gpu_write)
{
    if (!t || t->magic != NVN_TEX_MAGIC) {
        return;
    }
    NvnTexHost *h = nvn_tex_host(t->slot);
    if (!h || !__atomic_load_n(&h->raw, __ATOMIC_RELAXED)) {
        return;
    }
    o2n_spin_lock(&g_raw_lock);
    for (uint32_t i = 0; i < g_raw_n; i++) {
        if (g_raw[i].slot == t->slot) {
            g_raw_gone += gpu_write;
            raw_remove(i);
            break;
        }
    }
    o2n_spin_unlock(&g_raw_lock);
}

/* nvnMemoryPoolFlushMappedRange: converts what the range covers of each
   candidate's storage, before the flush itself. */
static void raw_flush(const NvnPool *p, int64_t off, size_t n)
{
    if (!__atomic_load_n(&g_raw_n, __ATOMIC_RELAXED) || !p || p->magic != NVN_POOL_MAGIC ||
        !p->mem || off < 0 || !n ||
        !__atomic_load_n(&g_raw_in_pool[raw_pool_ix(p->slot)], __ATOMIC_RELAXED)) {
        return;
    }
    uint64_t f0 = (uint64_t)off, f1 = f0 + n;
    o2n_spin_lock(&g_raw_lock);
    for (uint32_t i = 0; i < g_raw_n;) {
        RawTex *e = &g_raw[i];
        if (e->pool_slot != p->slot || f0 >= e->end || f1 <= e->off) {
            i++;
            continue;
        }
        if (e->at_init) {
            /* Converted at init (raw_init): the same data flushed converts
               nothing; data the game wrote again since is converted. */
            NvnTexHost *h = nvn_tex_host(e->slot);
            if (raw_holds(p->mem + e->off, e->end - e->off, &e->mark, false)) {
                if (++g_raw_init_flushed <= RAW_LOG_MORE) {
                    O2N_INFO("NVN: texture %u (format 0x%x, %ux%u; pool %u + 0x%lx, 0x%lx "
                             "bytes): flushed holding what it held after init%s: nothing "
                             "converted",
                             e->slot, h ? h->format : 0, h ? h->width : 0, h ? h->height : 0,
                             e->pool_slot, (unsigned long)e->base,
                             (unsigned long)(e->end - e->base),
                             e->again ? " (found converted there)" : "");
                }
                raw_remove(i);
                continue;
            }
            g_raw_init_rewritten++;
            if (e->again && ++g_raw_init_again_rewritten <= RAW_LOG_MORE) {
                O2N_INFO("NVN: texture %u (format 0x%x, %ux%u; pool %u + 0x%lx): found converted "
                         "at init, written again by its flush: converted there",
                         e->slot, h ? h->format : 0, h ? h->width : 0, h ? h->height : 0,
                         e->pool_slot, (unsigned long)e->base);
            }
            e->at_init = false;
            e->again = false;
            e->lo = e->hi = 0;
        }
        /* The covered part, widened to whole 128-byte units of the storage. */
        uint64_t a = f0 > e->off ? f0 : e->off, b = f1 < e->end ? f1 : e->end;
        a = e->off + ((a - e->off) & ~127ull);
        b = e->off + ((b - e->off + 127) & ~127ull);
        bool changed = false;
        if (e->lo == e->hi) {
            changed = raw_swap(p->mem + a, b - a);
            if (changed) {
                e->lo = a;
                e->hi = b;
            }
        } else {
            if (a < e->lo) {
                changed |= raw_swap(p->mem + a, (b < e->lo ? b : e->lo) - a);
            }
            if (b > e->hi) {
                uint64_t s = a > e->hi ? a : e->hi;
                changed |= raw_swap(p->mem + s, b - s);
            }
            if (changed && a <= e->hi && b >= e->lo) {
                e->lo = a < e->lo ? a : e->lo;
                e->hi = b > e->hi ? b : e->hi;
            } else if (changed) {
                /* Two converted parts with a gap: only one range is kept;
                   the gap would be converted by a later flush over it, and
                   the part not kept a second time. */
                g_raw_split++;
                if (b - a > e->hi - e->lo) {
                    e->lo = a;
                    e->hi = b;
                }
            }
        }
        if (changed) {
            g_raw_bytes += b - a;
        }
        if (e->lo == e->off && e->hi == e->end) {
            if (g_raw_done < RAW_LOG_FIRST) {
                NvnTexHost *h = nvn_tex_host(e->slot);
                O2N_INFO("NVN: texture %u (format 0x%x, %ux%u): Switch 2 tiled data converted at "
                         "the game's flush (pool %u offset 0x%lx, 0x%lx bytes; flush 0x%lx + "
                         "0x%lx)",
                         e->slot, h ? h->format : 0, h ? h->width : 0, h ? h->height : 0,
                         e->pool_slot, (unsigned long)e->off, (unsigned long)(e->end - e->off),
                         (unsigned long)f0, (unsigned long)n);
            }
            /* Noted by address, as at init: a texture made again over this
               data must not exchange it back. */
            RawMark mk;
            raw_mark(p->mem + e->off, e->end - e->off, &mk);
            raw_init_note((uint64_t)(uintptr_t)(p->mem + e->base), e->end - e->base,
                          e->off - e->base, &mk, true);
            g_raw_init_noted_flush++;
            g_raw_done++;
            raw_remove(i);
            continue;
        }
        if (changed && g_raw_partial++ < RAW_LOG_FIRST) {
            O2N_INFO("NVN: texture %u: a flush covers part of its storage (0x%lx..0x%lx of "
                     "0x%lx..0x%lx); that part converted",
                     e->slot, (unsigned long)a, (unsigned long)b, (unsigned long)e->off,
                     (unsigned long)e->end);
        }
        i++;
    }
    o2n_spin_unlock(&g_raw_lock);
}

/* A GPU buffer copy into a candidate's storage: tiled data on a path that is
   not converted. Logged. */
static void raw_copy(uint64_t dst, size_t n)
{
    if (!__atomic_load_n(&g_raw_n, __ATOMIC_RELAXED)) {
        return;
    }
    o2n_spin_lock(&g_raw_lock);
    for (uint32_t i = 0; i < g_raw_n; i++) {
        const RawTex *e = &g_raw[i];
        if (e->gpu && dst < e->gpu + (e->end - e->off) && dst + n > e->gpu) {
            if (g_raw_copies++ < RAW_LOG_FIRST) {
                O2N_INFO("NVN: texture %u: a GPU buffer copy (0x%lx bytes) writes into its "
                         "storage; Switch 2 tiled data on that path is not converted",
                         e->slot, (unsigned long)n);
            }
            break;
        }
    }
    o2n_spin_unlock(&g_raw_lock);
}

static void raw_summary(bool final)
{
    o2n_spin_lock(&g_raw_lock);
    bool show = final ? g_raw_made != 0 : g_raw_done != g_raw_logged;
    uint64_t made = g_raw_made, done = g_raw_done, bytes = g_raw_bytes, gone = g_raw_gone,
             full = g_raw_full, split = g_raw_split, alias = g_raw_alias, copies = g_raw_copies;
    uint64_t idone = g_raw_init_done, ibytes = g_raw_init_bytes, iagain = g_raw_init_again,
             iflushed = g_raw_init_flushed, irewritten = g_raw_init_rewritten,
             ioverlaps = g_raw_init_overlaps, igrown = g_raw_init_grown, taken = g_raw_taken,
             noted = g_raw_init_noted_flush;
    uint32_t left = g_raw_n;
    show = show || (!final && idone + iagain != g_raw_init_logged);
    g_raw_logged = done;
    g_raw_init_logged = idone + iagain;
    o2n_spin_unlock(&g_raw_lock);
    if (show) {
        O2N_INFO("NVN: Switch 2 tiled CPU data: %lu candidate textures, %lu converted whole at a "
                 "flush (%lu MiB exchanged), %u waiting, %lu written by the GPU, %lu dropped "
                 "(list full), %lu with split parts, %lu aliases, %lu GPU copies in",
                 (unsigned long)made, (unsigned long)done, (unsigned long)(bytes >> 20), left,
                 (unsigned long)gone, (unsigned long)full, (unsigned long)split,
                 (unsigned long)alias, (unsigned long)copies);
        /* Short: a log line holds O2N_LOG_LINE_MAX bytes. */
        O2N_INFO("NVN: tiled CPU data at init: %lu converted (%lu MiB, %lu past an earlier "
                 "part), %lu found converted, %lu took over, %lu overlaps; then %lu flushed "
                 "unchanged, %lu written again; %lu flush conversions noted",
                 (unsigned long)idone, (unsigned long)(ibytes >> 20), (unsigned long)igrown,
                 (unsigned long)iagain, (unsigned long)taken, (unsigned long)ioverlaps,
                 (unsigned long)iflushed, (unsigned long)irewritten, (unsigned long)noted);
    }
}

/* --- Switch 2 tiled data already in CPU-inaccessible storage -----------------
 *
 * The CPU may not touch a pool made without CPU access once
 * nvnMemoryPoolInitialize has run (NVN flushes it there), so whatever data
 * such a pool holds is in it from then on: the game reads a texture file,
 * makes a pool over it and the texture in it (packaged textures, for
 * example, in pools of flags 0x21, each the size of its texture). No flush
 * follows, so raw_flush never sees that data; it is converted from the
 * Switch 2's GOB order at nvnTextureInitialize instead, before the texture's
 * memory block is made. Only packaged and block-compressed textures (asset
 * data): render targets and textures the GPU fills have no data at init.
 * Each range of a pool is converted once per pool lifetime (a second
 * texture over the same storage, as a view, finds it done), and pages of
 * lazy memory never mapped (never written: zeros) are left alone.
 *
 * Data that arrives later. A page the exchange left unchanged at init (lazy
 * memory never mapped, or every chunk pair equal, as in zeros) stays pending:
 * its data may come later. At each submit (service thread, before the commands
 * that may read them) one 128-byte unit of each pending texture is probed;
 * once one has unequal chunk pairs, every pending page of that texture is
 * exchanged, and a page the exchange changes is done and cleaned from the
 * CPU's cache (the Switch 2 is coherent, so the game cleans nothing).
 * Exchanging a page whose pairs are all equal changes nothing, so a pending
 * page can be tried again safely. Not covered: a page the game has written
 * only partly when it is exchanged (the rest stays in Switch 2 order), and new
 * data whose pairs are all equal (it reads the same either way, but stays
 * uncleaned). Pages under a GPU copy, clear or resolve into the storage
 * (through any texture over it), of a finalized texture or pool, and of a
 * texture still unchanged after NOCPU_PEND_SWEEPS submits are not tried any
 * more. Textures shaders may store to or the video decoder writes get no
 * pending pages. */

#define NOCPU_MAX 4096u
#define NOCPU_PEND_MAX 512u
#define NOCPU_PEND_WORDS 8192u    /* 64-bit words of page bits: 512 Ki pages */
#define NOCPU_PEND_SWEEPS 4096u   /* submits a texture with no new data is probed */
#define NOCPU_SWEEP_BYTES (4u << 20) /* exchanged per submit at most */

typedef struct {
    uint32_t pool_slot, serial;
    uint64_t off, end;
} NoCpuRange;

/* A texture with pending pages: bit i of its words is page i of its storage
   (the first and last pages may be partial). */
typedef struct {
    uint8_t *base;
    uint64_t off, size; /* in the pool */
    uint32_t id, pool_slot, serial, tex;
    uint32_t word0, nwords, npages, left;
    uint32_t cursor, sweeps;
    bool ready; /* every page was tried at init (until then the sweep leaves it) */
    bool hot;   /* new data seen: its pending pages are being exchanged */
} NoCpuPend;

static NoCpuRange g_nocpu[NOCPU_MAX];
static uint32_t g_nocpu_n;
static O2nSpin g_nocpu_lock = O2N_SPIN_INIT;
static uint64_t g_nocpu_tex, g_nocpu_bytes, g_nocpu_again, g_nocpu_zero;
/* Under g_nocpu_lock: */
static NoCpuPend g_pend[NOCPU_PEND_MAX];
static uint32_t g_pend_n, g_pend_ids, g_pend_words;
static uint64_t g_pend_bits[NOCPU_PEND_WORDS];
/* Relaxed atomics (o2n_nvn_pkg_status logs them): textures with pending
   pages, converted later (and bytes), given up (and pages), stopped (GPU
   write, finalize) and not tracked (table full). */
static uint64_t g_pend_made, g_pend_late, g_pend_late_bytes, g_pend_gaveup, g_pend_gaveup_pages,
    g_pend_stopped, g_pend_full;
/* Set once the first texture has pending pages: before, nothing looks. */
static uint32_t g_pend_n_seen;

/* Forgets the ranges of pools gone (or made again). Lock held. */
static void nocpu_compact(void)
{
    uint32_t k = 0;
    for (uint32_t i = 0; i < g_nocpu_n; i++) {
        const NvnPoolHost *h = &g_nvn.pools[g_nocpu[i].pool_slot - 1];
        if (__atomic_load_n(&h->used, __ATOMIC_RELAXED) && h->serial == g_nocpu[i].serial) {
            g_nocpu[k++] = g_nocpu[i];
        }
    }
    g_nocpu_n = k;
}

/* Page i of a pending texture: its bytes and length. */
static uint8_t *pend_page(const NoCpuPend *e, uint32_t i, uint64_t *len)
{
    uintptr_t b = (uintptr_t)e->base, end = b + e->size;
    uintptr_t lo = i ? (b & ~(uintptr_t)0xFFF) + ((uintptr_t)i << 12) : b;
    uintptr_t hi = (lo | 0xFFF) + 1;
    *len = (hi < end ? hi : end) - lo;
    return (uint8_t *)lo;
}

static bool pend_bit(const NoCpuPend *e, uint32_t i)
{
    return (g_pend_bits[e->word0 + (i >> 6)] >> (i & 63)) & 1;
}

/* Whether the page holds what was written there: not lazy memory never
   mapped, nor a chunk given back (both read zero, and a touch would map
   them). */
static bool page_mapped(const void *p)
{
    uint64_t a = (uint64_t)(uintptr_t)p;
    return (!o2n_commit_inside(&g_o2n_commit, a) || o2n_commit_mapped(&g_o2n_commit, a)) &&
           !o2n_nvn_gb_out(a);
}

/* Removes pending texture i. Lock held. */
static void pend_remove(uint32_t i)
{
    NoCpuPend *e = &g_pend[i];
    if (e->word0 + e->nwords == g_pend_words) {
        g_pend_words = e->word0; /* the last bits made: free them */
    }
    g_pend[i] = g_pend[--g_pend_n];
    if (!g_pend_n) {
        g_pend_words = 0;
    }
}

/* Moves the page bits of the pending textures together, so the space of
   those removed is used again (in the order of their words: each moves
   down, never over one not moved yet). Lock held. */
static void pend_pack(void)
{
    uint32_t w = 0;
    for (uint32_t k = 0; k < g_pend_n; k++) {
        int best = -1;
        for (uint32_t i = 0; i < g_pend_n; i++) {
            if (g_pend[i].word0 >= w && (best < 0 || g_pend[i].word0 < g_pend[best].word0)) {
                best = (int)i;
            }
        }
        if (best < 0) {
            break;
        }
        NoCpuPend *e = &g_pend[best];
        for (uint32_t j = 0; j < e->nwords; j++) {
            g_pend_bits[w + j] = g_pend_bits[e->word0 + j];
            __asm__ volatile("" ::: "memory"); /* no memmove call (game threads) */
        }
        e->word0 = w;
        w += e->nwords;
    }
    g_pend_words = w;
}

/* A pending texture for the pool storage [off, off + size) at base, not
   ready yet; its id, or 0 when the table is full. Lock held. */
static uint32_t pend_add(uint8_t *base, uint64_t off, uint64_t size, uint32_t pool_slot,
                         uint32_t serial)
{
    uintptr_t b = (uintptr_t)base;
    uint32_t npages = (uint32_t)(((b + size - 1) >> 12) - (b >> 12) + 1);
    uint32_t nwords = (npages + 63) / 64;
    if (nwords > NOCPU_PEND_WORDS - g_pend_words) {
        pend_pack();
    }
    if (g_pend_n == NOCPU_PEND_MAX || nwords > NOCPU_PEND_WORDS - g_pend_words) {
        return 0;
    }
    uint32_t id = ++g_pend_ids ? g_pend_ids : ++g_pend_ids;
    g_pend[g_pend_n++] = (NoCpuPend){.base = base, .off = off, .size = size, .id = id,
                                     .pool_slot = pool_slot, .serial = serial,
                                     .word0 = g_pend_words, .nwords = nwords, .npages = npages};
    memset(&g_pend_bits[g_pend_words], 0, nwords * sizeof(uint64_t));
    g_pend_words += nwords;
    return id;
}

static int pend_find(uint32_t id)
{
    for (uint32_t i = 0; i < g_pend_n; i++) {
        if (g_pend[i].id == id) {
            return (int)i;
        }
    }
    return -1;
}

/* nvnTextureInitialize after its call: the texture slot of a pending
   texture (slot 0: the texture was not made, so it goes). */
static void nocpu_pend_bind(uint32_t id, uint32_t slot)
{
    if (!id) {
        return;
    }
    o2n_spin_lock(&g_nocpu_lock);
    int i = pend_find(id);
    if (i >= 0) {
        if (slot) {
            g_pend[i].tex = slot;
        } else {
            pend_remove((uint32_t)i);
        }
    }
    o2n_spin_unlock(&g_nocpu_lock);
}

/* The texture is finalized (by_storage false: its own pages), or the GPU
   writes it (true: the pages of every pending texture over its storage,
   which a view shares; the GPU tiles what it writes itself). Those pages
   are not tried any more. */
static void nocpu_pend_tex_gone(const NvnTex *t, bool by_storage)
{
    if (!t || !__atomic_load_n(&g_pend_n_seen, __ATOMIC_RELAXED)) {
        return;
    }
    const NvnPoolHost *h = by_storage ? pool_host(t->pool) : NULL;
    if (by_storage && (!h || t->off < 0)) {
        return;
    }
    uint64_t off = (uint64_t)t->off, end = off + t->storage_size;
    o2n_spin_lock(&g_nocpu_lock);
    for (uint32_t i = 0; i < g_pend_n;) {
        const NoCpuPend *e = &g_pend[i];
        bool hit = by_storage ? e->pool_slot == t->pool->slot && e->serial == h->serial &&
                                    off < e->off + e->size && e->off < end
                              : t->slot && e->tex == t->slot;
        if (hit) {
            __atomic_add_fetch(&g_pend_stopped, 1, __ATOMIC_RELAXED);
            pend_remove(i);
        } else {
            i++;
        }
    }
    o2n_spin_unlock(&g_nocpu_lock);
}

/* nvnMemoryPoolFinalize, before the game may free the memory: nothing reads
   it any more (a sweep in progress holds the lock). */
static void nocpu_pend_pool_gone(uint32_t pool_slot)
{
    if (!__atomic_load_n(&g_pend_n_seen, __ATOMIC_RELAXED)) {
        return;
    }
    o2n_spin_lock(&g_nocpu_lock);
    for (uint32_t i = 0; i < g_pend_n;) {
        if (g_pend[i].pool_slot == pool_slot) {
            __atomic_add_fetch(&g_pend_stopped, 1, __ATOMIC_RELAXED);
            pend_remove(i);
        } else {
            i++;
        }
    }
    o2n_spin_unlock(&g_nocpu_lock);
}

/* Whether the pool in slot (with its serial) has converted ranges. */
static bool nocpu_pool_has(uint32_t slot, uint32_t serial)
{
    if (!__atomic_load_n(&g_nocpu_tex, __ATOMIC_RELAXED)) {
        return false;
    }
    bool has = false;
    o2n_spin_lock(&g_nocpu_lock);
    for (uint32_t i = 0; i < g_nocpu_n && !has; i++) {
        has = g_nocpu[i].pool_slot == slot && g_nocpu[i].serial == serial;
    }
    o2n_spin_unlock(&g_nocpu_lock);
    return has;
}

/* Under g_nocpu_lock: bytes put back, pools. */
static uint64_t g_nocpu_back_bytes;
static uint32_t g_nocpu_back_pools;

/* The pool in slot is finalized: its converted ranges go back to the Switch
   2's order (o2n/nvn_priv.h). On the console a finalized pool's memory keeps
   its bytes, and a game may make a pool over them again with its textures over
   the same data without writing it; the new pool's textures are converted at
   nvnTextureInitialize, and the exchange is its own inverse, so data left in
   the Switch 1's order would go back to the Switch 2's (a lattice of swapped
   32-byte chunks). Pages never exchanged stay as they are: lazy memory never
   mapped, chunks given back, and pages still pending (their data has not
   arrived, or the sweep has not exchanged it yet). A page the GPU wrote goes
   back as well: the Switch 2 order of what it wrote, which the new pool's
   conversion turns back. Service thread, after the pool's GPU blocks are gone
   and before its memory is noted or given back (fin_keep); the sweep runs on
   this thread too, so no exchange is under way. */
void o2n_nvn_nocpu_pool_gone(uint32_t slot)
{
    if (!slot || slot > NVN_MAX_POOLS || !__atomic_load_n(&g_nocpu_tex, __ATOMIC_RELAXED)) {
        return;
    }
    const NvnPoolHost *h = &g_nvn.pools[slot - 1];
    uint32_t serial = h->serial;
    uint8_t *mem = h->cpu;
    uint64_t back = 0;
    o2n_spin_lock(&g_nocpu_lock);
    uint32_t k = 0;
    for (uint32_t i = 0; i < g_nocpu_n; i++) {
        const NoCpuRange r = g_nocpu[i];
        if (r.pool_slot != slot || r.serial != serial) {
            g_nocpu[k++] = r;
            continue;
        }
        if (!mem) {
            continue;
        }
        const NoCpuPend *e = NULL; /* its pending pages, if any */
        for (uint32_t j = 0; j < g_pend_n && !e; j++) {
            if (g_pend[j].pool_slot == slot && g_pend[j].serial == serial &&
                g_pend[j].off == r.off) {
                e = &g_pend[j];
            }
        }
        uint32_t page = 0;
        for (uint64_t a = r.off; a < r.end; page++) {
            uint64_t addr = (uint64_t)(uintptr_t)(mem + a);
            uint64_t len = ((addr | 0xFFF) + 1) - addr;
            if (len > r.end - a) {
                len = r.end - a;
            }
            if (page_mapped(mem + a) && !(e && page < e->npages && pend_bit(e, page))) {
                dcache_flush(mem + a, len);
                raw_swap(mem + a, len);
                dcache_flush(mem + a, len);
                back += len;
            }
            a += len;
        }
    }
    g_nocpu_n = k;
    for (uint32_t i = 0; i < g_pend_n;) {
        if (g_pend[i].pool_slot == slot) {
            __atomic_add_fetch(&g_pend_stopped, 1, __ATOMIC_RELAXED);
            pend_remove(i);
        } else {
            i++;
        }
    }
    if (back) {
        g_nocpu_back_bytes += back;
        g_nocpu_back_pools++;
    }
    o2n_spin_unlock(&g_nocpu_lock);
}

/* Whether one 128-byte unit of a pending page (the cursor's) has unequal
   chunk pairs: new data. Lock held. */
static bool pend_probe(NoCpuPend *e)
{
    for (uint32_t k = 0; k < e->npages; k++) {
        uint32_t i = (e->cursor + k) % e->npages;
        if (!pend_bit(e, i)) {
            continue;
        }
        e->cursor = i + 1;
        uint64_t len;
        uint8_t *p = pend_page(e, i, &len);
        if (len < 128 || !page_mapped(p)) {
            return false;
        }
        uint64_t unit = (uint64_t)(e->sweeps * 7u) % (len / 128);
        const uint64_t *a = (const uint64_t *)(p + unit * 128 + 32);
        const uint64_t *b = (const uint64_t *)(p + unit * 128 + 64);
        return ((a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2]) | (a[3] ^ b[3])) != 0;
    }
    return false;
}

/* Exchanges the pending pages of a texture with new data, up to *budget
   bytes; whether it got through them all. Lock held. */
static bool pend_exchange(NoCpuPend *e, uint64_t *budget)
{
    for (uint32_t i = 0; i < e->npages; i++) {
        if (!pend_bit(e, i)) {
            continue;
        }
        uint64_t len;
        uint8_t *p = pend_page(e, i, &len);
        if (!page_mapped(p)) {
            continue;
        }
        if (len > *budget) {
            return false;
        }
        *budget -= len;
        dcache_flush(p, len);
        if (raw_swap(p, len)) {
            dcache_flush(p, len);
            g_pend_bits[e->word0 + (i >> 6)] &= ~(1ull << (i & 63));
            e->left--;
            e->sweeps = 0;
            __atomic_add_fetch(&g_pend_late_bytes, len, __ATOMIC_RELAXED);
        }
    }
    return true;
}

/* Service thread, at each submit: converts pending pages whose data has
   arrived since. */
void o2n_nvn_nocpu_sweep(void)
{
    if (!__atomic_load_n(&g_pend_n_seen, __ATOMIC_RELAXED)) {
        return;
    }
    uint64_t budget = NOCPU_SWEEP_BYTES;
    o2n_spin_lock(&g_nocpu_lock);
    for (uint32_t i = 0; i < g_pend_n;) {
        NoCpuPend *e = &g_pend[i];
        if (!e->ready) {
            i++;
            continue;
        }
        const NvnPoolHost *h = &g_nvn.pools[e->pool_slot - 1];
        if (!__atomic_load_n(&h->used, __ATOMIC_ACQUIRE) || h->serial != e->serial) {
            __atomic_add_fetch(&g_pend_stopped, 1, __ATOMIC_RELAXED);
            pend_remove(i);
            continue;
        }
        if (!e->hot) {
            if (++e->sweeps > NOCPU_PEND_SWEEPS) {
                __atomic_add_fetch(&g_pend_gaveup, 1, __ATOMIC_RELAXED);
                __atomic_add_fetch(&g_pend_gaveup_pages, e->left, __ATOMIC_RELAXED);
                pend_remove(i);
                continue;
            }
            e->hot = pend_probe(e);
        }
        if (e->hot && budget) {
            if (pend_exchange(e, &budget)) {
                e->hot = false; /* through them all: what is left waits for more data */
            }
            if (!e->left) {
                __atomic_add_fetch(&g_pend_late, 1, __ATOMIC_RELAXED);
                pend_remove(i);
                continue;
            }
        }
        i++;
    }
    o2n_spin_unlock(&g_nocpu_lock);
}

/* Converts the texture's storage; the id of its pending pages (0: none). */
/* skip: bytes at the start of the storage that are never read (levels a
   texture leaves out, tex_cut): not converted, never pending. */
static uint32_t nocpu_convert(const NvnTex *t, uint64_t skip, uint64_t size)
{
    const NvnPool *p = t->pool;
    NvnPoolHost *h = pool_host(p);
    uint32_t bw = 1, bh = 1;
    o2n_nvn_block_size(t->format, &bw, &bh);
    size &= ~127ull;
    if (!h || !p->mem || !(p->flags & NVN_POOL_CPU_NO_ACCESS) || (p->flags & NVN_POOL_VIRTUAL) ||
        t->target == NVN_TARGET_BUFFER || (!t->has_layout && bw == 1 && bh == 1) ||
        (t->flags & (NVN_TEX_LINEAR | NVN_TEX_LINEAR_RENDER_TARGET | NVN_TEX_COMPRESSIBLE |
                     NVN_TEX_DISPLAY)) ||
        t->off < 0 || (t->off & 127) || size < 128 || (uint64_t)t->off > p->size ||
        size > p->size - (uint64_t)t->off || skip >= size) {
        return 0;
    }
    uint64_t off = (uint64_t)t->off + skip, end = (uint64_t)t->off + size;
    size = end - off;
    o2n_spin_lock(&g_nocpu_lock);
    for (uint32_t i = 0; i < g_nocpu_n; i++) {
        const NoCpuRange *r = &g_nocpu[i];
        if (r->pool_slot == p->slot && r->serial == h->serial && off < r->end && r->off < end) {
            g_nocpu_again++;
            o2n_spin_unlock(&g_nocpu_lock);
            return 0;
        }
    }
    if (g_nocpu_n == NOCPU_MAX) {
        nocpu_compact();
    }
    if (g_nocpu_n == NOCPU_MAX) {
        o2n_spin_unlock(&g_nocpu_lock);
        ONCE("NVN: more than %u textures with Switch 2 tiled data in live CPU-inaccessible "
             "pools; the next ones are not converted",
             NOCPU_MAX);
        return 0;
    }
    g_nocpu[g_nocpu_n++] = (NoCpuRange){p->slot, h->serial, off, end};
    /* Pages the exchange leaves unchanged stay pending (not in pools that
       give memory back, whose pages are the GPU's, nor in textures shaders
       may store to or the video decoder writes: the GPU tiles those). */
    uint32_t id = 0;
    if (!(p->flags & (NVN_POOL_COMPRESSIBLE | NVN_POOL_PHYSICAL)) &&
        !(t->flags & (NVN_TEX_IMAGE | NVN_TEX_VIDEO_DECODE))) {
        id = pend_add(p->mem + off, off, size, p->slot, h->serial);
        if (!id) {
            __atomic_add_fetch(&g_pend_full, 1, __ATOMIC_RELAXED);
        }
    }
    o2n_spin_unlock(&g_nocpu_lock);
    /* Page by page: a page in a chunk of lazy memory never mapped holds
       zeros (a page reclaim gave back faults in as zeros again). Any line
       still in the CPU's cache goes to memory first and the result after,
       since the pool's memory block may make the pages uncached. */
    uint64_t done = 0, acc = 0; /* acc: pending page bits of word page / 64 */
    uint32_t page = 0, left = 0;
    bool zero = true; /* the first page reads 0: the data may not be there yet */
    for (uint64_t a = off; a < end; page++) {
        uint64_t addr = (uint64_t)(uintptr_t)(p->mem + a);
        uint64_t len = ((addr | 0xFFF) + 1) - addr;
        if (len > end - a) {
            len = end - a;
        }
        bool changed = false;
        if (page_mapped(p->mem + a)) {
            dcache_flush(p->mem + a, len);
            if (a == off) {
                const uint64_t *w = (const uint64_t *)(p->mem + a);
                for (uint64_t i = 0; i < len / 8 && zero; i++) {
                    zero = w[i] == 0;
                }
            }
            changed = raw_swap(p->mem + a, len);
            dcache_flush(p->mem + a, len);
            done += len;
        }
        if (!changed && id) {
            acc |= 1ull << (page & 63);
            left++;
        }
        a += len;
        if (acc && ((page & 63) == 63 || a >= end)) {
            /* Under the lock: the entry's words may move (pend_pack) or the
               entry may go (a GPU write, a finalize). */
            o2n_spin_lock(&g_nocpu_lock);
            int i = pend_find(id);
            if (i >= 0) {
                g_pend_bits[g_pend[i].word0 + (page >> 6)] |= acc;
            }
            o2n_spin_unlock(&g_nocpu_lock);
            acc = 0;
        }
    }
    if (id) {
        o2n_spin_lock(&g_nocpu_lock);
        int i = pend_find(id);
        if (i >= 0 && left) {
            g_pend[i].left = left;
            g_pend[i].ready = true;
            __atomic_store_n(&g_pend_n_seen, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_pend_made, 1, __ATOMIC_RELAXED);
        } else if (i >= 0) {
            pend_remove((uint32_t)i);
            id = 0;
        }
        o2n_spin_unlock(&g_nocpu_lock);
    }
    /* Data a reclaim gave back under it reads zero now (the game may still
       write it later). */
    uint64_t lost = o2n_nvn_lost_zero(p->mem + off, size);
    if (lost) {
        static uint32_t told;
        if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 64) {
            O2N_ERR("NVN: a texture (format 0x%x, %dx%d, pool %u + 0x%lx, 0x%lx bytes) reads zero "
                    "over %lu KiB that a reclaim gave back from data a finalized pool left",
                    t->format, t->width, t->height, p->slot, (unsigned long)off,
                    (unsigned long)size, (unsigned long)(lost >> 10));
        }
    }
    uint64_t k = __atomic_add_fetch(&g_nocpu_tex, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_nocpu_bytes, done, __ATOMIC_RELAXED);
    uint64_t z = zero ? __atomic_add_fetch(&g_nocpu_zero, 1, __ATOMIC_RELAXED)
                      : __atomic_load_n(&g_nocpu_zero, __ATOMIC_RELAXED);
    if (k <= RAW_LOG_FIRST || !(k & (k - 1))) {
        O2N_INFO("NVN: texture %lu with Switch 2 tiled data in a CPU-inaccessible pool (format "
                 "0x%x, %dx%d, pool %u + 0x%lx, 0x%lx bytes%s) converted at "
                 "nvnTextureInitialize (%lu MiB so far; %lu over storage done before, %lu whose "
                 "first page read 0)",
                 (unsigned long)k, t->format, t->width, t->height, p->slot, (unsigned long)off,
                 (unsigned long)size, zero ? ", first page 0: data not there yet?" : "",
                 (unsigned long)(__atomic_load_n(&g_nocpu_bytes, __ATOMIC_RELAXED) >> 20),
                 (unsigned long)__atomic_load_n(&g_nocpu_again, __ATOMIC_RELAXED),
                 (unsigned long)z);
    }
    return id;
}

/* A texture-targeted write (CopyBufferToTexture, CopyTextureToTexture,
   WriteTexels): the GPU or the runtime tiles that data itself. */
static void pkg_tex_write(const NvnTex *t, const char *how)
{
    raw_drop(t, true);
    nocpu_pend_tex_gone(t, true);
    if (!t || !pkg_watched(t)) {
        return;
    }
    uint32_t cnt = pkg_count();
    for (uint32_t i = 0; i < cnt; i++) {
        PkgTrack *e = pkg_entry(i);
        if (e && e->tex_slot == t->slot && !(pkg_mark(e, PKG_TEX_WRITE) & PKG_TEX_WRITE) &&
            i < PKG_LOG_FIRST) {
            O2N_INFO("NVN: watched texture %u: written by %s", t->slot, how);
        }
    }
}

/* Supervisor thread: the pending pages' line, when anything changed (always
   at the stop once there were any). */
static void pend_summary(bool final)
{
    static uint64_t last = ~0ull;
    uint64_t made = __atomic_load_n(&g_pend_made, __ATOMIC_RELAXED),
             late = __atomic_load_n(&g_pend_late, __ATOMIC_RELAXED),
             bytes = __atomic_load_n(&g_pend_late_bytes, __ATOMIC_RELAXED),
             gaveup = __atomic_load_n(&g_pend_gaveup, __ATOMIC_RELAXED),
             pages = __atomic_load_n(&g_pend_gaveup_pages, __ATOMIC_RELAXED),
             stopped = __atomic_load_n(&g_pend_stopped, __ATOMIC_RELAXED),
             full = __atomic_load_n(&g_pend_full, __ATOMIC_RELAXED);
    uint64_t sum = made + late * 3 + bytes + gaveup * 5 + stopped * 7 + full * 11;
    if ((!made && !full) || (!final && sum == last)) {
        return;
    }
    last = sum;
    o2n_spin_lock(&g_nocpu_lock);
    uint32_t open = g_pend_n;
    o2n_spin_unlock(&g_nocpu_lock);
    O2N_INFO("NVN: Switch 2 tiled textures with pages the exchange left unchanged at "
             "nvnTextureInitialize (no data yet?): %lu; their data arrived and was converted "
             "later in %lu (%lu KiB), still unchanged after %u submits in %lu (%lu pages), "
             "stopped by a GPU write or finalize in %lu, still waiting %u%s",
             (unsigned long)made, (unsigned long)late, (unsigned long)(bytes >> 10),
             NOCPU_PEND_SWEEPS, (unsigned long)gaveup, (unsigned long)pages,
             (unsigned long)stopped, open, full ? "; the table was full for some" : "");
}

/* Supervisor thread: the line of converted textures put back in the Switch
   2's order at finalize (o2n_nvn_nocpu_pool_gone), when it changed. */
static void back_summary(bool final)
{
    static uint64_t last;
    o2n_spin_lock(&g_nocpu_lock);
    uint64_t bytes = g_nocpu_back_bytes;
    uint32_t pools = g_nocpu_back_pools;
    o2n_spin_unlock(&g_nocpu_lock);
    if (!bytes || (!final && bytes == last)) {
        return;
    }
    last = bytes;
    O2N_INFO("NVN: Switch 2 tiled textures in CPU-inaccessible pools put back in the Switch 2 "
             "order when their pool was finalized: %lu KiB in %u pools",
             (unsigned long)(bytes >> 10), pools);
}

/* With diagnostics on: what the game reads back from the GPU
   (nvnMemoryPoolInvalidateMappedRange), by the place it asks from: how
   often, and how often the range's first word was 0. A count the GPU writes
   each frame reads 0 when the game looks before the GPU has written it. */
#define READBACK_SITES 8
static struct {
    uint64_t site, calls, zero;
} g_readback[READBACK_SITES];

static void readback_note(const NvnPool *p, int64_t off, size_t n, uint64_t site)
{
    NvnPoolHost *h = g_o2n_gfx.diagnostics ? pool_host(p) : NULL;
    if (!h || !h->cpu || off < 0 || (off & 3) || n < 4 || h->size < 4 ||
        (uint64_t)off > h->size - 4) {
        return;
    }
    const bool zero = !*(const volatile uint32_t *)(const void *)(h->cpu + off);
    for (int k = 0; k < READBACK_SITES; k++) {
        uint64_t have = __atomic_load_n(&g_readback[k].site, __ATOMIC_RELAXED);
        if (!have && __atomic_compare_exchange_n(&g_readback[k].site, &have, site, false,
                                                 __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            have = site;
        }
        if (have == site) {
            __atomic_add_fetch(&g_readback[k].calls, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_readback[k].zero, zero, __ATOMIC_RELAXED);
            return;
        }
    }
}

bool o2n_nvn_readback(uint32_t k, uint64_t *site, uint64_t *calls, uint64_t *zero)
{
    if (k >= READBACK_SITES || !__atomic_load_n(&g_readback[k].site, __ATOMIC_RELAXED)) {
        return false;
    }
    *site = g_readback[k].site;
    *calls = __atomic_load_n(&g_readback[k].calls, __ATOMIC_RELAXED);
    *zero = __atomic_load_n(&g_readback[k].zero, __ATOMIC_RELAXED);
    return true;
}

/* Supervisor thread: re-checks the tracked storage and logs a summary when
   anything changed since the last one (always when final). */
void o2n_nvn_pkg_status(bool final, int (*copy)(void *dst, const void *src, size_t n))
{
    static uint32_t last_events = ~0u;
    uint32_t ticks = __atomic_add_fetch(&g_pkg_ticks, 1, __ATOMIC_RELAXED);
    uint32_t n = pkg_count();
    /* No reads of game memory while a game thread waits for memory or has
       waited since the last check, or under O2N_RPACE_LOW free: a read that
       faults enters the exception entry, one thread at a time, behind the
       waiting thread, which waits for this thread's pass: a deadlock. The
       entries are checked again at the next status line. */
    static uint64_t waits_seen;
    O2nCommit *c = &g_o2n_commit;
    uint64_t waits = __atomic_load_n(&c->oom_waits, __ATOMIC_ACQUIRE);
    bool waited = waits != waits_seen;
    waits_seen = waits;
    u64 used = 0, total = 0;
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    bool read = copy && !__atomic_load_n(&c->oom_want, __ATOMIC_ACQUIRE) &&
                (final || (!waited && total >= used + O2N_RPACE_LOW));
    for (uint32_t i = 0; read && i < n; i++) {
        if (__atomic_load_n(&c->oom_want, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&c->oom_waits, __ATOMIC_ACQUIRE) != waits) {
            break; /* a thread began to wait: the rest at the next check */
        }
        PkgTrack *e = pkg_entry(i);
        if (e && e->cpu && pkg_pool_alive(e) && pkg_mapped(e)) {
            pkg_check(e, i, final ? "at the stop" : "status check", ticks, copy);
        }
    }
    uint32_t ev = __atomic_load_n(&g_pkg_events, __ATOMIC_RELAXED);
    if (n && (final || ev != last_events)) {
        last_events = ev;
        pkg_summary(final ? "at the stop" : "status");
    }
    raw_summary(final);
    pend_summary(final);
    back_summary(final);
}

/* --- device ------------------------------------------------------------------ */

static void nvnDeviceBuilderSetDefaults(NvnDevBuilder *b)
{
    FIRST("nvnDeviceBuilderSetDefaults");
    b->flags = 0;
}

static void nvnDeviceBuilderSetFlags(NvnDevBuilder *b, int f)
{
    b->flags = (uint32_t)f;
}

/* The clock of the recorder's callback times (o2n/nvn_cmd.h). */
static uint64_t cb_clock(void)
{
    return armGetSystemTick();
}

static bool nvnDeviceInitialize(NvnDev *d, const NvnDevBuilder *b)
{
    FIRST("nvnDeviceInitialize");
    g_o2n_nvn_cb_clock = cb_clock;
    o2n_memset(d, 0, sizeof(*d));
    d->magic = NVN_DEV_MAGIC;
    d->flags = b->flags;
    d->origin = NVN_ORIGIN_LOWER_LEFT;
    d->depth = NVN_DEPTH_NEAR_IS_MINUS_W;
    g_nvn.origin = d->origin;
    g_nvn.depth = d->depth;
    O2N_INFO("NVN: device initialized (flags 0x%x); the deko3d device is made at first use",
             b->flags);
    return true;
}

static void nvnDeviceFinalize(NvnDev *d)
{
    FIRST("nvnDeviceFinalize");
    d->magic = 0;
}

static void nvnDeviceGetInteger(const NvnDev *d, int what, int *out)
{
    (void)d;
    int32_t v = 0;
    if (!o2n_nvn_device_info((uint32_t)what, &v)) {
        O2N_ERR("NVN: nvnDeviceGetInteger item 0x%x has no answer here; returning 0", what);
        v = 0;
    } else {
        O2N_DEBUG("NVN: nvnDeviceGetInteger 0x%x -> %d", what, v);
    }
    if (out) {
        *out = v;
    }
}

static void nvnDeviceSetWindowOriginMode(NvnDev *d, int m)
{
    FIRST("nvnDeviceSetWindowOriginMode");
    d->origin = (uint32_t)m;
    if (__atomic_load_n(&g_nvn.device_up, __ATOMIC_ACQUIRE) && g_nvn.origin != (uint32_t)m) {
        ONCE("NVN: window origin mode changed to %d after the deko3d device was made; ignored",
             m);
        return;
    }
    g_nvn.origin = (uint32_t)m;
}

static void nvnDeviceSetDepthMode(NvnDev *d, int m)
{
    FIRST("nvnDeviceSetDepthMode");
    d->depth = (uint32_t)m;
    if (__atomic_load_n(&g_nvn.device_up, __ATOMIC_ACQUIRE) && g_nvn.depth != (uint32_t)m) {
        ONCE("NVN: depth mode changed to %d after the deko3d device was made; ignored", m);
        return;
    }
    g_nvn.depth = (uint32_t)m;
}

static uint64_t nvnDeviceGetTextureHandle(const NvnDev *d, int tex, int samp)
{
    (void)d;
    return (uint64_t)(uint32_t)tex | (uint64_t)(uint32_t)samp << 20;
}

static uint64_t nvnDeviceGetImageHandle(const NvnDev *d, int id)
{
    (void)d;
    return (uint64_t)(uint32_t)id;
}

static void nvnDeviceFinalizeCommandHandle(NvnDev *d, uint64_t h)
{
    (void)d;
    (void)h;
    /* Submits replay synchronously, so a handle holds nothing afterwards:
       nothing failed, so this is a note, not an error. */
    NOTE_ONCE("NVN: FinalizeCommandHandle: nothing to release (replay is synchronous)");
}

/* --- queues ------------------------------------------------------------------- */

static void nvnQueueBuilderSetDefaults(NvnQueueBuilder *b)
{
    FIRST("nvnQueueBuilderSetDefaults");
    void *dev = b->dev; /* games set the device before the defaults */
    o2n_memset(b, 0, sizeof(*b));
    b->dev = dev;
}

static void nvnQueueBuilderSetDevice(NvnQueueBuilder *b, void *d)
{
    b->dev = d;
}

static void nvnQueueBuilderSetFlags(NvnQueueBuilder *b, int f)
{
    b->flags = (uint32_t)f;
}

static void nvnQueueBuilderSetCommandMemorySize(NvnQueueBuilder *b, size_t n)
{
    b->cmd_size = (uint32_t)n;
}

static void nvnQueueBuilderSetComputeMemorySize(NvnQueueBuilder *b, size_t n)
{
    b->comp_size = (uint32_t)n;
}

static void nvnQueueBuilderSetControlMemorySize(NvnQueueBuilder *b, size_t n)
{
    b->ctl_size = (uint32_t)n;
}

static void nvnQueueBuilderSetCommandFlushThreshold(NvnQueueBuilder *b, size_t n)
{
    b->flush = (uint32_t)n;
}

static void nvnQueueBuilderSetPrimaryQueue(NvnQueueBuilder *b, void *q)
{
    b->primary = q;
}

static bool nvnQueueInitialize(NvnQueue *q, const NvnQueueBuilder *b)
{
    FIRST("nvnQueueInitialize");
    o2n_memset(q, 0, sizeof(*q));
    ensure_device();
    uint32_t slot = take_slot(&g_nvn.queues[0].used, sizeof(NvnQueueHost), NVN_MAX_QUEUES);
    if (!slot) {
        O2N_ERR("NVN: more than %u queues", NVN_MAX_QUEUES);
        return false;
    }
    NvnCall c = {.op = NC_QUEUE_INIT, .a = {slot, b->flags}};
    if (rpc(&c) != 0) {
        g_nvn.queues[slot - 1].used = 0;
        return false;
    }
    q->magic = NVN_QUEUE_MAGIC;
    q->slot = slot;
    q->dev = b->dev;
    O2N_INFO("NVN: queue %u up (flags 0x%x, command memory 0x%x, control 0x%x, compute 0x%x)",
             slot, b->flags, b->cmd_size, b->ctl_size, b->comp_size);
    return true;
}

static bool queue_ok(const NvnQueue *q)
{
    return q && q->magic == NVN_QUEUE_MAGIC && q->slot && q->slot <= NVN_MAX_QUEUES;
}

static void nvnQueueFinalize(NvnQueue *q)
{
    FIRST("nvnQueueFinalize");
    if (!queue_ok(q)) {
        return;
    }
    NvnCall c = {.op = NC_QUEUE_FINI, .a = {q->slot}};
    rpc(&c);
    q->magic = 0;
}

static uint64_t pgate_submit_flags(void);
static bool g_defer_used; /* the game recorded a deferred bind or push */
static void defer_snapshot(uint64_t handle);

/* The frame trace's calls (below, "frame trace"). */
enum {
    FT_GATE,    /* a: 1 the frame is shown; b: the gate's frame number */
    FT_FENCE,   /* a: sync slot; b: bit 0 queued in a shown frame of the gate's thread,
                   bits 8.. the queue */
    FT_WAIT,    /* a: sync slot; b: bit 0 a wait gpu_sync_ahead may answer, bit 1 the
                   sync's last fence came from a shown frame, bits 8..15 its fences
                   queued and not run, bits 16.. the timeout in ms */
    FT_WAITED,  /* a: NVN_SYNC_* result; b: microseconds waited */
    FT_QWAIT,   /* a: sync slot; b: the queue */
    FT_SUBMIT,  /* a: lists, bits 24.. the queue; b: NVN_SUBMIT_* flags */
    FT_ACQUIRE, /* a: sync slot */
    FT_PRESENT,
    FT_FINISH,
    FT_STEPS,      /* a: the steps frame_steps gave; b: microseconds since the last such frame */
    FT_SV_ACQUIRE, /* service thread: a: microseconds its image acquire waited; b: the image */
    FT_SV_REPLAY,  /* service thread: a: lists; b: microseconds the replay of a submit took */
    FT_SV_CPU,     /* that replay (nvn_priv.h NVN_FT_SV_CPU): a: CPU time; b: ring waits */
    FT_SV_GPU,     /* a: hand-offs to the GPU; b: GPU blocks made (NVN_FT_NUS) */
    FT_SV_LOAD,    /* a: shader loads (NVN_FT_NUS); b: their shader pack reads */
    FT_SV_FRAME,   /* a frame's timestamps read: a: its GPU busy time; b: time since its present */
    FT_SV_FENCE,   /* service thread: a: sync slot; b: the queue it was fenced on */
    FT_SV_QWAIT,   /* service thread: a: sync slot; b: the queue that waits for it */
    FT_KINDS,
};
/* Counted between those calls, not logged one by one. */
enum { FT_REC_BEGIN, FT_REC_END, FT_FLUSH, FT_COUNTED };
static void ft_ev(uint32_t kind, uint32_t a, uint32_t b);
static void ft_count(uint32_t kind);
static void ft_gate(bool show, bool steps);

static void nvnQueueSubmitCommands(NvnQueue *q, int n, const uint64_t *h)
{
    FIRST("nvnQueueSubmitCommands");
    if (!queue_ok(q) || n <= 0 || !h) {
        return;
    }
    q->submits++;
    /* A handle whose first control word is neither a piece nor a link at
       submit time (the replay drops it as "list broken"): its caller, the
       first 4. */
    static uint32_t bad;
    for (int i = 0; i < n && __atomic_load_n(&bad, __ATOMIC_RELAXED) < 4; i++) {
        uint64_t w = h[i] && !(h[i] & 7) ? *(const uint64_t *)(uintptr_t)h[i] : 0;
        if (w && w >> 62 != O2N_NVN_CTL_PIECE && w >> 62 != O2N_NVN_CTL_LINK &&
            __atomic_fetch_add(&bad, 1, __ATOMIC_RELAXED) < 4) {
            O2N_ERR("NVN: nvnQueueSubmitCommands(queue %u, handle %d of %d = 0x%lx): word 0x%lx is "
                    "not a command list of the runtime's; called from 0x%lx",
                    q->slot, i, n, (unsigned long)h[i], (unsigned long)w,
                    (unsigned long)(uintptr_t)__builtin_return_address(0));
        }
    }
    if (__atomic_load_n(&g_defer_used, __ATOMIC_RELAXED)) {
        for (int i = 0; i < n; i++) {
            defer_snapshot(h[i]);
        }
    }
    NvnCall c = {.op = NC_SUBMIT, .a = {q->slot, (uint64_t)n, pgate_submit_flags()}, .p = {h}};
    ft_ev(FT_SUBMIT, ((uint32_t)n & 0xFFFFFFu) | (uint32_t)q->slot << 24, (uint32_t)c.a[2]);
    if (!post(&c, h, (uint32_t)n, 0)) {
        rpc(&c);
    }
}

static void nvnQueueFlush(NvnQueue *q)
{
    (void)q; /* every submit is flushed */
}

static void nvnQueueFinish(NvnQueue *q)
{
    FIRST("nvnQueueFinish");
    if (!queue_ok(q)) {
        return;
    }
    ft_ev(FT_FINISH, 0, 0);
    /* Fenced once, then waited for in slices: the mailbox is free for other
       threads between them. */
    for (uint64_t again = 0;; again = 1) {
        NvnCall c = {.op = NC_QUEUE_FINISH, .a = {q->slot, again}};
        if (rpc(&c) != 1) {
            return;
        }
    }
}

static uint32_t pgate_frame(void);

static uint32_t sync_slot(const NvnSync *s)
{
    return s && s->magic == NVN_SYNC_MAGIC && s->slot <= NVN_MAX_SYNCS ? s->slot : 0;
}

/* A fence of sync slot (queued or in a command buffer) replaces a window
   texture's condition (state 3, gpu_present_wait = game): a wait on the sync then
   waits for the fence, in its turn, as for a sync never fenced. */
static void sync_fenced(uint32_t slot)
{
    uint32_t three = 3;
    if (slot) {
        __atomic_compare_exchange_n(&g_nvn.syncs[slot - 1].state, &three, 0u, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    }
}

static void nvnQueueFenceSync(NvnQueue *q, NvnSync *s, int cond, int flags)
{
    (void)cond;
    (void)flags;
    if (!queue_ok(q) || !sync_slot(s)) {
        return;
    }
    sync_fenced(s->slot);
    if (s->slot == __atomic_load_n(&g_feed_slot, __ATOMIC_RELAXED)) {
        /* The frame hand-off (NvnFeedStat): the thread that fences it. */
        uint64_t me = tls_self();
        if (__atomic_exchange_n(&g_o2n_feed_tls, me, __ATOMIC_RELAXED) != me) {
            uint64_t tid = 0;
            svcGetThreadId(&tid, CUR_THREAD_HANDLE);
            __atomic_store_n(&g_nvn_feed.feed_tid, tid, __ATOMIC_RELAXED);
        }
        uint64_t ret = __atomic_exchange_n(&g_feed_ret, 0, __ATOMIC_ACQ_REL);
        if (ret) {
            uint64_t gap = armGetSystemTick() - ret;
            uint64_t ms = armTicksToNs(gap) / 1000000u;
            __atomic_add_fetch(&g_nvn_feed.fences, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_nvn_feed.gap_ticks, gap, __ATOMIC_RELAXED);
            uint32_t bin = ms < 1 ? 0 : ms < 3 ? 1 : ms < 6 ? 2 : ms < 10 ? 3 : ms < 20 ? 4 : 5;
            __atomic_add_fetch(&g_nvn_feed.bins[bin], 1, __ATOMIC_RELAXED);
        }
    }
    /* gpu_sync_ahead: whether a shown frame of the present gate queues it
       (nvn_dk.c sync_poll). */
    __atomic_store_n(&g_nvn.syncs[s->slot - 1].ahead, pgate_frame() == 1 ? 1u : 0u,
                     __ATOMIC_RELEASE);
    ft_ev(FT_FENCE, (uint32_t)s->slot, (pgate_frame() == 1) | (uint32_t)q->slot << 8);
    NvnCall c = {.op = NC_QUEUE_FENCE, .a = {q->slot, s->slot}};
    if (!post(&c, NULL, 0, 1)) {
        rpc(&c);
    }
}

static bool nvnQueueWaitSync(NvnQueue *q, const NvnSync *s)
{
    if (!queue_ok(q) || !sync_slot(s)) {
        return false;
    }
    ft_ev(FT_QWAIT, (uint32_t)s->slot, (uint32_t)q->slot);
    NvnCall c = {.op = NC_QUEUE_WAIT, .a = {q->slot, s->slot}};
    if (!post(&c, NULL, 0, 2)) {
        rpc(&c);
    }
    return true;
}

/* --- syncs ---------------------------------------------------------------------- */

static bool nvnSyncInitialize(NvnSync *s, void *d)
{
    (void)d;
    FIRST("nvnSyncInitialize");
    uint32_t slot = take_slot(&g_nvn.syncs[0].used, sizeof(NvnSyncHost), NVN_MAX_SYNCS);
    if (!slot) {
        ONCE("NVN: more than %u syncs", NVN_MAX_SYNCS);
        return false;
    }
    NvnSyncHost *h = &g_nvn.syncs[slot - 1];
    h->state = 0;
    h->present_at = 0;
    o2n_memset(&h->fence, 0, sizeof(h->fence));
    __atomic_store_n(&h->wsem, NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&h->psem, NULL, __ATOMIC_RELAXED); /* none from the slot's last user */
    __atomic_store_n(&h->cmd_fenced, 0u, __ATOMIC_RELEASE);
    s->magic = NVN_SYNC_MAGIC;
    s->slot = slot;
    s->reserved = 0;
    return true;
}

static void nvnSyncFinalize(NvnSync *s)
{
    uint32_t slot = sync_slot(s);
    if (slot) {
        /* The slot may go to another sync. */
        uint32_t want = slot;
        __atomic_compare_exchange_n(&g_nvn_fa_slot, &want, 0u, false, __ATOMIC_RELAXED,
                                    __ATOMIC_RELAXED);
        want = slot;
        __atomic_compare_exchange_n(&g_feed_slot, &want, 0u, false, __ATOMIC_RELAXED,
                                    __ATOMIC_RELAXED);
    }
    /* Queued fences and waits may still name the slot: it is freed in its
       turn, so a sync made meanwhile gets another. */
    NvnCall c = {.op = NC_SYNC_FINI, .a = {slot}};
    if (slot && !post(&c, NULL, 0, 4)) {
        __atomic_store_n(&g_nvn.syncs[slot - 1].used, 0, __ATOMIC_RELEASE);
    }
    s->magic = 0;
}

/* A frame bench runs (g_nvn_sync_hold): no sync wait ends now, unless the
   graphics service has given up. */
static bool sync_held(void)
{
    return __atomic_load_n(&g_nvn_sync_hold, __ATOMIC_SEQ_CST) && !o2n_gfx_stuck();
}

/* A moment of that, which does not count as time waited since *t0. */
static void sync_held_sleep(uint64_t *t0)
{
    const uint64_t from = armGetSystemTick();
    svcSleepThread(1000000);
    *t0 += armGetSystemTick() - from;
}

/* A sync wait spins this long, then looks at the fence every SYNC_LOOK_NS. */
#define SYNC_SPIN_NS 20000ull
#define SYNC_LOOK_NS 100000ull

/* The fence of present n in slots (NvnFrameFence): 1 passed (or none to wait
   for), 0 not yet (*at: when it was published), -1 not published yet, or
   another present's by now. */
static int frame_fence_passed(const NvnFrameFence *slots, uint32_t n, uint64_t *at)
{
    const NvnFrameFence *s = &slots[n % NVN_FW_SLOTS];
    for (int t = 0; t < 8; t++) {
        uint32_t q = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
        if (q & 1u) {
            continue;
        }
        uint32_t p = __atomic_load_n(&s->present, __ATOMIC_RELAXED);
        volatile uint32_t *sem = __atomic_load_n(&s->sem, __ATOMIC_RELAXED);
        uint32_t val = __atomic_load_n(&s->val, __ATOMIC_RELAXED);
        uint64_t when = __atomic_load_n(&s->at, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&s->seq, __ATOMIC_RELAXED) != q) {
            continue;
        }
        if (p != n) {
            return -1;
        }
        *at = when;
        return !sem || (int32_t)(*sem - val) >= 0 ? 1 : 0;
    }
    return -1;
}

/* A display that has not let go of an image in this long since its present
   ran is not waited for any longer (counted). */
#define RELEASE_LIMIT_NS (1000ull * 1000000ull)

/* gpu_present_wait = display: whether present n, which has run, still waits
   for the display to let go of its swapchain image (g_nvn_rel). */
static bool release_waits(uint32_t n)
{
    uint64_t at = 0;
    if (!__atomic_load_n(&g_nvn_present_display, __ATOMIC_RELAXED) ||
        frame_fence_passed(g_nvn_rel, n, &at) != 0) {
        return false;
    }
    if (armTicksToNs(armGetSystemTick() - at) < RELEASE_LIMIT_NS) {
        return true;
    }
    static uint32_t lost; /* the present given up last */
    if (__atomic_exchange_n(&lost, n, __ATOMIC_RELAXED) != n) {
        __atomic_add_fetch(&g_nvn_release_lost, 1, __ATOMIC_RELAXED);
    }
    return false;
}

/* nvnSyncWait on a window texture's sync (state 3, gpu_present_wait = game
   or display): it is signalled once present present_at has run; with
   display, once the display has let go of that present's swapchain image too
   (g_nvn_rel, published before the present counts as run; none for a
   present that left it out). The game thread waits here, as the console's
   driver waits for the display, without a service call (the mailbox stays
   free for other threads). The wait counts as one for the display. -1: the
   sync was fenced meanwhile; the usual wait applies. */
static int present_sync_wait(NvnSyncHost *h, uint64_t timeout)
{
    NvnPost *p = &g_nvn_post;
    uint32_t at = __atomic_load_n(&h->present_at, __ATOMIC_RELAXED);
    uint64_t t0 = armGetSystemTick(), slept = 0;
    uint64_t ran = 0; /* when the present was seen to have run, its image not free yet */
    int32_t boosted = -1;
    int r;
    for (;;) {
        uint32_t run = __atomic_load_n(&p->presents_run, __ATOMIC_ACQUIRE);
        bool done = (int32_t)(run - at) >= 0;
        if (done && release_waits(at)) {
            if (!ran) {
                ran = armGetSystemTick();
            }
            done = false;
        }
        if (done) {
            /* Signalled from now on, unless a fence of the sync came meanwhile. */
            uint32_t three = 3;
            __atomic_compare_exchange_n(&h->state, &three, 2u, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED);
            r = slept ? NVN_SYNC_CONDITION_SATISFIED : NVN_SYNC_ALREADY_SIGNALED;
            break;
        }
        if (__atomic_load_n(&h->state, __ATOMIC_ACQUIRE) != 3) {
            r = -1;
            break;
        }
        if (o2n_gfx_stuck()) {
            r = NVN_SYNC_FAILED;
            break;
        }
        if (timeout && sync_held()) {
            slept++;
            sync_held_sleep(&t0);
            continue;
        }
        uint64_t waited = armTicksToNs(armGetSystemTick() - t0);
        if (waited >= timeout) {
            r = NVN_SYNC_TIMEOUT_EXPIRED;
            break;
        }
        uint64_t left = timeout - waited;
        slept++;
        if (ran) {
            if (boosted < 0) {
                boosted = o2n_gfx_boost();
            }
            svcSleepThread((s64)(left < SYNC_LOOK_NS ? left : SYNC_LOOK_NS));
            continue;
        }
        o2n_gfx_kick();
        svcWaitForAddress(&p->presents_run, ArbitrationType_WaitIfEqual, (s32)run,
                          (s64)(left < 100000000ull ? left : 100000000ull));
    }
    o2n_gfx_unboost(boosted);
    if (ran) {
        __atomic_add_fetch(&g_nvn_release_waits, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_nvn_release_ticks, armGetSystemTick() - ran, __ATOMIC_RELAXED);
    }
    if (slept) {
        uint64_t dt = armGetSystemTick() - t0;
        __atomic_fetch_add(&g_nvn_wait_ticks[0], dt, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_nvn_acquire_wait_ticks, dt, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_nvn_acquire_waits, 1, __ATOMIC_RELAXED);
    }
    return r;
}

/* The GPU semaphore of the fence the service thread signalled last for
   sync h (NvnSyncHost.wsem), read whole; false: none. */
static bool sync_sem(NvnSyncHost *h, volatile uint32_t **sem, uint32_t *val)
{
    for (int i = 0; i < 8; i++) {
        uint32_t s1 = __atomic_load_n(&h->wseq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) {
            continue;
        }
        volatile uint32_t *p = __atomic_load_n(&h->wsem, __ATOMIC_RELAXED);
        uint32_t v = __atomic_load_n(&h->wval, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&h->wseq, __ATOMIC_RELAXED) == s1) {
            *sem = p;
            *val = v;
            return p != NULL;
        }
    }
    return false;
}

/* The pair of sync h's fence before its last one (NvnSyncHost psem);
   false: none, from another queue (pq), or its last fence is not the last
   one published on its queue (wpub). */
static bool sync_prev_sem(NvnSyncHost *h, volatile uint32_t **sem, uint32_t *val, bool *later)
{
    *later = false;
    for (int i = 0; i < 8; i++) {
        uint32_t s1 = __atomic_load_n(&h->wseq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) {
            continue;
        }
        volatile uint32_t *p = __atomic_load_n(&h->psem, __ATOMIC_RELAXED);
        uint32_t v = __atomic_load_n(&h->pval, __ATOMIC_RELAXED);
        uint32_t pub = __atomic_load_n(&h->wpub, __ATOMIC_RELAXED);
        uint32_t wq = __atomic_load_n(&h->wq, __ATOMIC_RELAXED);
        uint32_t pq = __atomic_load_n(&h->pq, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&h->wseq, __ATOMIC_RELAXED) == s1) {
            *sem = p;
            *val = v;
            bool last = wq < NVN_MAX_QUEUES && pq == wq &&
                        pub == __atomic_load_n(&g_nvn_sync_pub[wq], __ATOMIC_ACQUIRE);
            *later = p != NULL && !last;
            return p != NULL && last;
        }
    }
    return false;
}

/* nvnSyncWait on a sync fenced on a queue: the game thread waits itself, as
   the console's driver waits in the calling thread, without a service
   call. A fence of the sync still queued (posted, not run) is waited for
   first (the service thread wakes the thread when it has run it); then the
   fence's GPU semaphore (NvnSyncHost.wsem) is looked at, after a short spin
   every SYNC_LOOK_NS, one priority step up (o2n_gfx_boost). A wait on the
   service thread would hold the mailbox, and the replay of later work and
   every other thread's service call would wait with it. Once the sync has
   passed, the service thread converts the GPU timestamps before the game
   reads them, as for NC_SYNC_POLL (o2n_nvn_ts_serve). *waited: the thread
   waited. -1: a sync this does not cover (a fence in a command buffer,
   none yet, a window texture's): the service call applies. */
static int sync_wait_here(NvnSyncHost *h, uint64_t timeout, bool *waited)
{
    uint64_t t0 = armGetSystemTick();
    int32_t boosted = -1;
    int r;
    /* gpu_frame_ahead: the frame sync's wait, on the thread that waits for
       window textures, is answered once the service thread has run its
       fence (the frame's work is with the GPU) and the GPU has passed the
       fence before it (the frame before): the game builds its next frame
       while the GPU draws this one, never more than one frame ahead. */
    const uint32_t me_slot = (uint32_t)(h - g_nvn.syncs) + 1u;
    const bool fa = __atomic_load_n(&g_nvn_fa_on, __ATOMIC_RELAXED) &&
                    me_slot == __atomic_load_n(&g_nvn_fa_slot, __ATOMIC_RELAXED) &&
                    tls_self() == __atomic_load_n(&g_nvn_feed.win_tls, __ATOMIC_RELAXED);
    bool early = false, prev_waited = false;
    volatile uint32_t *early_sem = NULL;
    uint32_t early_val = 0;
    for (;;) {
        if (sync_held()) {
            if (!timeout) {
                r = NVN_SYNC_TIMEOUT_EXPIRED;
                break;
            }
            *waited = true;
            sync_held_sleep(&t0);
            continue;
        }
        if (__atomic_load_n(&h->cmd_fenced, __ATOMIC_ACQUIRE)) {
            r = -1;
            break;
        }
        uint32_t done = __atomic_load_n(&h->done, __ATOMIC_ACQUIRE);
        bool queued = (int32_t)(__atomic_load_n(&h->posted, __ATOMIC_ACQUIRE) - done) > 0;
        if (!queued) {
            volatile uint32_t *sem = NULL;
            uint32_t val = 0;
            if (__atomic_load_n(&h->state, __ATOMIC_ACQUIRE) != 1 || !sync_sem(h, &sem, &val)) {
                r = -1;
                break;
            }
            if ((int32_t)(*sem - val) >= 0) {
                /* Passed: the hold once more, as the service thread sets it
                   and then looks whether the fence has passed (fb_run). */
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                if (sync_held()) {
                    continue;
                }
                r = *waited ? NVN_SYNC_CONDITION_SATISFIED : NVN_SYNC_ALREADY_SIGNALED;
                break;
            }
            if (fa) {
                volatile uint32_t *ps = NULL;
                uint32_t pv = 0;
                bool later = false;
                if (sync_prev_sem(h, &ps, &pv, &later) && (int32_t)(*ps - pv) >= 0) {
                    early = true;
                    early_sem = sem;
                    early_val = val;
                    r = *waited ? NVN_SYNC_CONDITION_SATISFIED : NVN_SYNC_ALREADY_SIGNALED;
                    break;
                } else if (ps && !prev_waited) {
                    prev_waited = true;
                    __atomic_add_fetch(later ? &g_nvn_fa_later : &g_nvn_fa_prev_waits, 1,
                                       __ATOMIC_RELAXED);
                }
            }
        }
        if (o2n_gfx_stuck()) {
            r = NVN_SYNC_FAILED;
            break;
        }
        uint64_t spent = armTicksToNs(armGetSystemTick() - t0);
        if (spent >= timeout) {
            r = NVN_SYNC_TIMEOUT_EXPIRED;
            break;
        }
        uint64_t left = timeout - spent;
        *waited = true;
        if (!queued && spent < SYNC_SPIN_NS) {
            __asm__ volatile("yield");
            continue;
        }
        if (boosted < 0) {
            boosted = o2n_gfx_boost();
        }
        if (queued) {
            o2n_gfx_kick();
            svcWaitForAddress(&h->done, ArbitrationType_WaitIfEqual, (s32)done,
                              (s64)(left < 100000000ull ? left : 100000000ull));
        } else {
            svcSleepThread((s64)(left < SYNC_LOOK_NS ? left : SYNC_LOOK_NS));
        }
    }
    o2n_gfx_unboost(boosted);
    if (*waited) {
        __atomic_fetch_add(&g_nvn_wait_ticks[0], armGetSystemTick() - t0, __ATOMIC_RELAXED);
    }
    if (early) {
        /* Service calls that could touch that work wait for it first
           (nvn_dk.c frame_ahead_settle); the game's reports of the frame
           (timestamps) come one frame later. */
        uint32_t q = __atomic_load_n(&g_nvn_fa_seq, __ATOMIC_RELAXED);
        __atomic_store_n(&g_nvn_fa_seq, q + 1u, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&g_nvn_fa_sem, early_sem, __ATOMIC_RELAXED);
        __atomic_store_n(&g_nvn_fa_val, early_val, __ATOMIC_RELAXED);
        __atomic_store_n(&g_nvn_fa_seq, q + 2u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_nvn_fa_pending, me_slot, __ATOMIC_RELEASE);
        __atomic_add_fetch(&g_nvn_fa_answers, 1, __ATOMIC_RELAXED);
        o2n_gfx_kick();
        return r;
    }
    if ((r == NVN_SYNC_ALREADY_SIGNALED || r == NVN_SYNC_CONDITION_SATISFIED) &&
        o2n_nvn_ts_mode() == O2N_TS_NS) {
        uint32_t want = __atomic_add_fetch(&g_nvn_ts_want, 1u, __ATOMIC_ACQ_REL);
        o2n_gfx_kick();
        for (;;) {
            uint32_t d = __atomic_load_n(&g_nvn_ts_done, __ATOMIC_ACQUIRE);
            if ((int32_t)(d - want) >= 0 || o2n_gfx_stuck()) {
                break;
            }
            svcWaitForAddress(&g_nvn_ts_done, ArbitrationType_WaitIfEqual, (s32)d, 100000000ll);
        }
    }
    return r;
}

static int sync_wait(const NvnSync *s, uint64_t timeout)
{
    uint32_t slot = sync_slot(s);
    if (!slot) {
        return NVN_SYNC_FAILED;
    }
    if (__atomic_load_n(&g_nvn.syncs[slot - 1].state, __ATOMIC_ACQUIRE) == 3) {
        int pr = present_sync_wait(&g_nvn.syncs[slot - 1], timeout);
        if (pr >= 0) {
            return pr;
        }
    }
    uint64_t t0 = armGetSystemTick();
    bool waited = false;
    /* gpu_sync_ahead: the present gate's thread in a frame that is not shown
       (nvn_dk.c sync_poll), waiting for a fence a shown frame queued; the
       service call decides whether the GPU must have passed it. */
    uint64_t ahead = pgate_frame() == 2;
    int hr = -1;
    if (!ahead || !__atomic_load_n(&g_nvn.syncs[slot - 1].ahead, __ATOMIC_ACQUIRE)) {
        hr = sync_wait_here(&g_nvn.syncs[slot - 1], timeout, &waited);
    }
    if (hr >= 0) {
        return hr;
    }
    if (waited) {
        /* The sync changed while this thread waited for it: the rest of the
           time goes to the service call. */
        uint64_t w = armTicksToNs(armGetSystemTick() - t0);
        timeout = w < timeout ? timeout - w : 0;
        t0 = armGetSystemTick();
    }
    /* Slices of a few ms: the mailbox is free for other threads between
       them, and the thread that would signal this sync may need it. The
       time waited is measured: with queued work the service thread can
       answer a slice early (o2n_nvn_serve_early). */
    bool first = true;
    for (;;) {
        while (timeout && sync_held()) {
            sync_held_sleep(&t0);
        }
        uint64_t spent = first ? 0 : armTicksToNs(armGetSystemTick() - t0);
        if (!first && spent >= timeout) {
            return NVN_SYNC_TIMEOUT_EXPIRED;
        }
        uint64_t slice = timeout - spent < NVN_WAIT_SLICE_NS ? timeout - spent : NVN_WAIT_SLICE_NS;
        NvnCall c = {.op = NC_SYNC_POLL, .a = {slot, first ? 0 : slice, ahead}};
        uint32_t r = rpc(&c);
        if (r == NVN_SYNC_ALREADY_SIGNALED) {
            return first && !waited ? NVN_SYNC_ALREADY_SIGNALED : NVN_SYNC_CONDITION_SATISFIED;
        }
        if (r != NVN_SYNC_TIMEOUT_EXPIRED) {
            return NVN_SYNC_FAILED;
        }
        if (first && !timeout) {
            return NVN_SYNC_TIMEOUT_EXPIRED;
        }
        first = false;
    }
}

static int nvnSyncWait(const NvnSync *s, uint64_t timeout)
{
    uint32_t slot = sync_slot(s);
    if (slot) {
        const NvnSyncHost *h = &g_nvn.syncs[slot - 1];
        uint32_t queued = __atomic_load_n(&h->posted, __ATOMIC_ACQUIRE) -
                          __atomic_load_n(&h->done, __ATOMIC_ACQUIRE);
        uint64_t ms = timeout / 1000000u;
        ft_ev(FT_WAIT, slot,
              (pgate_frame() == 2 ? 1u : 0u) |
                  (__atomic_load_n(&h->ahead, __ATOMIC_ACQUIRE) ? 2u : 0u) |
                  (queued > 0xffu ? 0xffu : queued) << 8 |
                  (uint32_t)(ms > 0xffffu ? 0xffffu : ms) << 16);
    }
    /* The state before the wait: a window texture's sync (2 or 3) turns
       from 3 to 2 once its present has run. */
    uint32_t st0 = slot ? __atomic_load_n(&g_nvn.syncs[slot - 1].state, __ATOMIC_ACQUIRE) : 0;
    uint64_t t0 = armGetSystemTick();
    int r = sync_wait(s, timeout);
    uint64_t t1 = armGetSystemTick();
    uint64_t us = armTicksToNs(t1 - t0) / 1000u;
    /* Not a poll or a wait that ran out: the frame figures (g_fr). */
    const bool over = r == NVN_SYNC_ALREADY_SIGNALED || r == NVN_SYNC_CONDITION_SATISFIED;
    if (st0 >= 2) {
        /* The frame hand-off (NvnFeedStat): a wait for a window texture. */
        uint64_t me = tls_self();
        if (__atomic_exchange_n(&g_nvn_feed.win_tls, me, __ATOMIC_RELAXED) != me) {
            uint64_t tid = 0;
            svcGetThreadId(&tid, CUR_THREAD_HANDLE);
            __atomic_store_n(&g_nvn_feed.win_tid, tid, __ATOMIC_RELAXED);
        }
        uint64_t ms = armTicksToNs(t1 - t0) / 1000000u;
        uint32_t bin = ms < 1 ? 0 : ms < 3 ? 1 : ms < 6 ? 2 : ms < 10 ? 3 : ms < 20 ? 4 : 5;
        __atomic_add_fetch(&g_nvn_feed.win_bins[bin], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_nvn_feed.win_ticks, t1 - t0, __ATOMIC_RELAXED);
        if (over && !g_fr.window) {
            frame_time_window(t0);
        }
    } else if (st0 == 1) {
        if (over && g_fr.window &&
            tls_self() == __atomic_load_n(&g_nvn_feed.win_tls, __ATOMIC_RELAXED)) {
            frame_time_fence(t1);
        }
        /* The frame hand-off (NvnFeedStat): a wait for a fence. */
        __atomic_add_fetch(&g_sw_ticks[slot - 1], t1 - t0, __ATOMIC_RELAXED);
        if (slot == __atomic_load_n(&g_feed_slot, __ATOMIC_RELAXED)) {
            uint64_t me = tls_self();
            if (__atomic_exchange_n(&g_nvn_feed.wait_tls, me, __ATOMIC_RELAXED) != me) {
                uint64_t tid = 0;
                svcGetThreadId(&tid, CUR_THREAD_HANDLE);
                __atomic_store_n(&g_nvn_feed.wait_tid, tid, __ATOMIC_RELAXED);
            }
            __atomic_store_n(&g_feed_ret, t1, __ATOMIC_RELEASE);
            __atomic_add_fetch(&g_nvn_feed.waits, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_nvn_feed.wait_ticks, t1 - t0, __ATOMIC_RELAXED);
        }
    }
    ft_ev(FT_WAITED, (uint32_t)r, us > 0xffffffffu ? 0xffffffffu : (uint32_t)us);
    return r;
}

/* --- memory pools and buffers ----------------------------------------------------- */

static void nvnMemoryPoolBuilderSetDefaults(NvnPoolBuilder *b)
{
    FIRST("nvnMemoryPoolBuilderSetDefaults");
    void *dev = b->dev; /* games set the device before the defaults */
    o2n_memset(b, 0, sizeof(*b));
    b->dev = dev;
    /* The driver's default (Switch 1 and Switch 2 drivers alike) */
    b->flags = NVN_POOL_CPU_NO_ACCESS | NVN_POOL_GPU_CACHED;
}

static void nvnMemoryPoolBuilderSetDevice(NvnPoolBuilder *b, void *d)
{
    b->dev = d;
}

static void nvnMemoryPoolBuilderSetFlags(NvnPoolBuilder *b, int f)
{
    b->flags = (uint32_t)f;
}

static void nvnMemoryPoolBuilderSetStorage(NvnPoolBuilder *b, void *m, size_t n)
{
    b->mem = m;
    b->size = n;
}

/* The game just made pool h, or finalizes it: a watched pool under the same
   memory is mixed (nvn_priv.h NvnWatched). The fence pairs with the one in
   nvn_dk.c pool_watch: either this sees the entry, or the replay's walk
   after it sees h. */
static void pool_over(const NvnPoolHost *h)
{
    const uint64_t lo = (uint64_t)(uintptr_t)h->cpu, hi = lo + h->size;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (uint32_t i = 0; i < NVN_WATCHED && lo; i++) {
        const NvnWatched *w = &g_nvn.watched[i];
        const uint32_t slot = __atomic_load_n(&w->slot, __ATOMIC_ACQUIRE);
        NvnPoolHost *p = slot ? &g_nvn.pools[slot - 1] : NULL;
        if (p && p != h && p->serial == w->serial && w->lo < hi && w->hi > lo) {
            nvn_pool_mixed(p);
        }
    }
}

static bool nvnMemoryPoolInitialize(NvnPool *p, const NvnPoolBuilder *b)
{
    FIRST("nvnMemoryPoolInitialize");
    o2n_memset(p, 0, sizeof(*p));
    uint32_t slot = take_slot(&g_nvn.pools[0].used, sizeof(NvnPoolHost), NVN_MAX_POOLS);
    if (!slot) {
        O2N_ERR("NVN: more than %u memory pools", NVN_MAX_POOLS);
        return false;
    }
    for (uint32_t top = __atomic_load_n(&g_nvn.pools_top, __ATOMIC_RELAXED);
         slot > top && !__atomic_compare_exchange_n(&g_nvn.pools_top, &top, slot, true,
                                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED);) {
    }
    NvnPoolHost *h = &g_nvn.pools[slot - 1];
    h->flags = b->flags;
    h->cpu = b->mem;
    h->size = b->size;
    h->mb = 0;
    h->gpu = 0;
    h->warned = false;
    h->cmdmem = false;
    h->mixed = false;
    h->sf_shader_kib = 0;
    h->vp = NULL;
    h->alias = 0;
    h->alias_off = 0;
    h->gb_bytes = 0;
    h->cut_lo = h->cut_hi = 0;
    h->vpend = 0;
    h->vraw = 0;
    h->lr = (uint64_t)(uintptr_t)__builtin_return_address(0);
    h->vwin[0] = h->vwin[1] = h->vbig = 0;
    h->serial++;
    __atomic_store_n(&h->state, 0, __ATOMIC_RELEASE);
    p->magic = NVN_POOL_MAGIC;
    p->flags = b->flags;
    p->mem = b->mem;
    p->size = b->size;
    p->slot = slot;
    cpu_span_note(slot, (b->flags & NVN_POOL_VIRTUAL) ? NULL : b->mem, b->size);
    O2N_INFO("NVN: memory pool %u: 0x%lx bytes at 0x%lx, flags 0x%x%s", slot,
             (unsigned long)b->size, (unsigned long)(uintptr_t)b->mem, b->flags,
             (b->flags & NVN_POOL_VIRTUAL) ? " (virtual: its GPU range comes at first use)" : "");
    if (!(b->flags & NVN_POOL_VIRTUAL)) {
        o2n_nvn_drop_check(slot, b->flags, b->mem, b->size);
    }
    /* A large pool the CPU may not touch, for render targets or behind
       virtual pools: what the game never wrote goes back to the system
       until the GPU uses it (o2n/giveback.h; the service thread decides). */
    if ((b->flags & NVN_POOL_CPU_NO_ACCESS) &&
        (b->flags & (NVN_POOL_COMPRESSIBLE | NVN_POOL_PHYSICAL)) &&
        !(b->flags & (NVN_POOL_VIRTUAL | NVN_POOL_SHADER_CODE)) && b->mem &&
        b->size >= (4u << 20)) {
        NvnCall g = {.op = NC_POOL_BLOCK, .a = {slot, 2}};
        rpc(&g);
    }
    pool_over(h);
    return true;
}

static void nvnMemoryPoolFinalize(NvnPool *p)
{
    FIRST("nvnMemoryPoolFinalize");
    NvnPoolHost *h = pool_host(p);
    if (!h) {
        return;
    }
    pool_over(h);
    /* Also with mapped virtual pool pages anywhere: this pool's may be among
       them, and they must be unmapped before the game frees its memory. The
       service thread also puts converted textures back in the Switch 2's
       order (o2n_nvn_nocpu_pool_gone, which ends their pending pages) and
       notes the data the pool leaves (o2n_nvn_fin_drop_wanted). */
    if (__atomic_load_n(&h->state, __ATOMIC_ACQUIRE) == 1 ||
        __atomic_load_n(&h->win, __ATOMIC_ACQUIRE) || h->alias ||
        __atomic_load_n(&g_nvn_vp_runs, __ATOMIC_RELAXED) ||
        __atomic_load_n(&h->gb_bytes, __ATOMIC_ACQUIRE) ||
        o2n_nvn_fin_drop_wanted(h->flags, h->cpu, h->size) || nocpu_pool_has(p->slot, h->serial)) {
        NvnCall f = {.op = NC_POOL_BLOCK, .a = {p->slot, 1}}; /* a[1] = 1: destroy */
        rpc(&f);
    }
    /* Pending pages the service thread did not end (no call): no sweep reads
       the pool's pages once the game may free its memory. */
    nocpu_pend_pool_gone(p->slot);
    o2n_free_keep_note(&g_o2n_free_keep, (uint64_t)(uintptr_t)h->cpu, h->size);
    __atomic_store_n(&h->used, 0, __ATOMIC_RELEASE);
    p->magic = 0;
}

static void *nvnMemoryPoolMap(const NvnPool *p)
{
    return p ? p->mem : 0;
}

static void nvnMemoryPoolFlushMappedRange(const NvnPool *p, int64_t off, size_t n)
{
    pkg_flush(p, off, n);
    raw_flush(p, off, n);
    cache_flush(p, off, n);
}

static void nvnMemoryPoolInvalidateMappedRange(const NvnPool *p, int64_t off, size_t n)
{
    cache_flush(p, off, n);
    readback_note(p, off, n, (uint64_t)(uintptr_t)__builtin_return_address(0));
}

static uint64_t nvnMemoryPoolGetBufferAddress(const NvnPool *p)
{
    uint64_t a = pool_gpu(p);
    NvnPoolHost *h = a ? pool_host(p) : NULL;
    nvn_pool_mixed(h);
    if (h && (h->flags & NVN_POOL_VIRTUAL)) {
        /* Any address in a virtual pool may follow: every run is mapped,
           now and from now on. */
        (void)slot_range_addr(p->slot, 0, h->size, false);
    }
    if (!a && p && p->magic != NVN_POOL_MAGIC) {
        /* A game engine may ask this of a pool object it has not
           initialized yet, and initialize it when the answer is 0. */
        static uint32_t probes;
        if (__atomic_fetch_add(&probes, 1, __ATOMIC_RELAXED) < 2) {
            O2N_INFO("NVN: nvnMemoryPoolGetBufferAddress of a pool not initialized yet: 0 (called "
                     "from 0x%lx)",
                     (unsigned long)(uintptr_t)__builtin_return_address(0));
        }
    } else if (!a) {
        static uint32_t told;
        if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 4) {
            O2N_ERR("NVN: nvnMemoryPoolGetBufferAddress: pool %u (flags 0x%x) has no GPU address; "
                    "called from 0x%lx",
                    p ? p->slot : 0, p ? p->flags : 0,
                    (unsigned long)(uintptr_t)__builtin_return_address(0));
        }
    }
    return a;
}

static int nvnMemoryPoolGetFlags(const NvnPool *p)
{
    return p ? (int)p->flags : 0;
}

static void nvnBufferBuilderSetDefaults(NvnBufBuilder *b)
{
    void *dev = b->dev; /* games set the device before the defaults */
    o2n_memset(b, 0, sizeof(*b));
    b->dev = dev;
}

static void nvnBufferBuilderSetDevice(NvnBufBuilder *b, void *d)
{
    b->dev = d;
}

static void nvnBufferBuilderSetStorage(NvnBufBuilder *b, const NvnPool *p, int64_t off, size_t n)
{
    b->pool = p;
    b->off = off;
    b->size = n;
}

static bool nvnBufferInitialize(NvnBuf *buf, const NvnBufBuilder *b)
{
    FIRST("nvnBufferInitialize");
    o2n_memset(buf, 0, sizeof(*buf));
    buf->magic = NVN_BUF_MAGIC;
    buf->dev = b->dev;
    buf->pool = b->pool;
    buf->off = b->off;
    buf->size = b->size;
    nvn_pool_mixed(pool_host(b->pool));
    NvnCensus *k = nvn_census(b->pool);
    __atomic_fetch_add(&k->buf, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&k->buf_bytes, (uint64_t)b->size, __ATOMIC_RELAXED);
    uint64_t end = (uint64_t)b->off + (uint64_t)b->size;
    uint64_t high = __atomic_load_n(&k->buf_high, __ATOMIC_RELAXED);
    while (b->off >= 0 && end > high &&
           !__atomic_compare_exchange_n(&k->buf_high, &high, end, true, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED)) {
    }
    return true;
}

static void nvnBufferFinalize(NvnBuf *buf)
{
    if (buf->magic == NVN_BUF_MAGIC) {
        NvnCensus *k = nvn_census(buf->pool);
        __atomic_fetch_add(&k->buf_freed, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&k->buf_freed_bytes, (uint64_t)buf->size, __ATOMIC_RELAXED);
    }
    buf->magic = 0;
}

/* A buffer whose pool is not an initialized pool: none set, finalized, or
   an object that is no pool. The Switch 2 driver adds the offset to that
   pool's GPU address; an address of 0 would make the GPU read at 0 and fail
   its channel, and the game's GPU error handler then stops the game. The
   buffer reads the shared stand-in block instead (nvn_dk.c standin_gpu). */
static uint64_t buf_without_pool(const NvnBuf *buf, uint64_t ra)
{
    /* Its offset goes along: an engine whose heap got no memory still
       places its buffers at their offsets in it (standin_gpu). */
    uint64_t off = buf->off > 0 ? (uint64_t)buf->off : 0;
    NvnCall c = {.op = NC_RANGE, .a = {0, off, buf->size, 0, NVN_RANGE_STANDIN}};
    rpc(&c);
    static uint32_t told;
    uint32_t n = __atomic_add_fetch(&told, 1, __ATOMIC_RELAXED);
    if (n <= 4 || !(n & (n - 1))) {
        O2N_ERR("NVN: nvnBufferGetAddress %u of a buffer with no initialized pool (pool %p, offset "
                "0x%lx, 0x%lx bytes), called from 0x%lx",
                n, (const void *)buf->pool, (unsigned long)buf->off, (unsigned long)buf->size,
                (unsigned long)ra);
    }
    return c.a[3];
}

static uint64_t nvnBufferGetAddress(const NvnBuf *buf)
{
    if (!pool_host(buf->pool)) {
        return buf_without_pool(buf, (uint64_t)(uintptr_t)__builtin_return_address(0));
    }
    /* Off and size as they are now: engines retarget buffers in place. */
    uint64_t a = range_addr(buf->pool, buf->off, buf->size, true);
    if (!a) {
        ONCE("NVN: nvnBufferGetAddress: no GPU memory for a buffer (pool %u, offset 0x%lx, size "
             "0x%lx)",
             buf->pool ? buf->pool->slot : 0, (unsigned long)buf->off,
             (unsigned long)buf->size);
    }
    return a;
}

static const NvnPool *nvnBufferGetMemoryPool(const NvnBuf *buf)
{
    return buf->pool;
}

static size_t nvnBufferGetSize(const NvnBuf *buf)
{
    return (size_t)buf->size;
}

static void *nvnBufferMap(const NvnBuf *buf)
{
    return buf->pool ? buf->pool->mem + buf->off : 0;
}

static void nvnBufferFlushMappedRange(const NvnBuf *buf, int64_t off, size_t n)
{
    ft_count(FT_FLUSH);
    cache_flush(buf->pool, buf->off + off, n);
}

static void nvnBufferInvalidateMappedRange(const NvnBuf *buf, int64_t off, size_t n)
{
    cache_flush(buf->pool, buf->off + off, n);
}

/* --- textures ------------------------------------------------------------------------ */

static void nvnTextureBuilderSetDefaults(NvnTexBuilder *b)
{
    FIRST("nvnTextureBuilderSetDefaults");
    void *dev = b->dev; /* games set the device before the defaults */
    o2n_memset(b, 0, sizeof(*b));
    b->dev = dev;
    b->target = NVN_TARGET_2D;
    b->width = b->height = b->depth = 1;
    b->levels = 1;
}

static void nvnTextureBuilderSetDevice(NvnTexBuilder *b, void *d)
{
    b->dev = d;
}

static void nvnTextureBuilderSetFlags(NvnTexBuilder *b, int f)
{
    b->flags = (uint32_t)f;
}

static void nvnTextureBuilderSetTarget(NvnTexBuilder *b, int t)
{
    b->target = (uint32_t)t;
}

static void nvnTextureBuilderSetFormat(NvnTexBuilder *b, int f)
{
    b->format = (uint32_t)f;
}

static void nvnTextureBuilderSetWidth(NvnTexBuilder *b, int v)
{
    b->width = v;
}

static void nvnTextureBuilderSetHeight(NvnTexBuilder *b, int v)
{
    b->height = v;
}

static void nvnTextureBuilderSetDepth(NvnTexBuilder *b, int v)
{
    b->depth = v;
}

static void nvnTextureBuilderSetSize1D(NvnTexBuilder *b, int w)
{
    b->width = w;
    b->height = 1;
    b->depth = 1;
}

static void nvnTextureBuilderSetSize2D(NvnTexBuilder *b, int w, int h)
{
    b->width = w;
    b->height = h;
    b->depth = 1;
}

static void nvnTextureBuilderSetSize3D(NvnTexBuilder *b, int w, int h, int d)
{
    b->width = w;
    b->height = h;
    b->depth = d;
}

static void nvnTextureBuilderSetLevels(NvnTexBuilder *b, int v)
{
    b->levels = v;
}

static void nvnTextureBuilderSetSamples(NvnTexBuilder *b, int s)
{
    b->samples = s;
}

static void nvnTextureBuilderSetStride(NvnTexBuilder *b, int64_t s)
{
    b->stride = s;
}

static void nvnTextureBuilderSetStorage(NvnTexBuilder *b, const NvnPool *p, int64_t off)
{
    b->pool = p;
    b->off = off;
}

static void nvnTextureBuilderSetPackagedTextureLayout(NvnTexBuilder *b, const uint8_t *l)
{
    FIRST("nvnTextureBuilderSetPackagedTextureLayout");
    if (l) {
        o2n_memcpy(b->layout, l, 8);
        b->has_layout = 1;
    } else {
        b->has_layout = 0;
    }
}

static int nvnTextureBuilderGetWidth(const NvnTexBuilder *b)
{
    return b->width;
}

static int nvnTextureBuilderGetHeight(const NvnTexBuilder *b)
{
    return b->height;
}

static void tex_from_builder(NvnTex *t, const NvnTexBuilder *b)
{
    o2n_memset(t, 0, sizeof(*t));
    t->flags = b->flags;
    t->target = b->target;
    t->format = b->format;
    t->width = b->width;
    t->height = b->height;
    t->depth = b->depth;
    t->levels = b->levels;
    t->samples = b->samples;
    t->pool = b->pool;
    t->off = b->off;
    t->stride = b->stride;
    t->has_layout = b->has_layout;
    t->layout[0] = b->layout[0];
    t->layout[1] = b->layout[1];
    o2n_memcpy(t->swizzle, b->swizzle, 4);
    t->has_swizzle = b->has_swizzle;
    t->dsmode = b->dsmode;
}

static bool builder_layout(const NvnTexBuilder *b, DkImageLayout *l)
{
    ensure_device();
    NvnTex t;
    tex_from_builder(&t, b);
    return o2n_nvn_layout(&t, l);
}

static size_t nvnTextureBuilderGetStorageSize(const NvnTexBuilder *b)
{
    DkImageLayout l;
    if (!builder_layout(b, &l)) {
        return 4096; /* never 0: games allocate this from their own heaps */
    }
    return (size_t)dkImageLayoutGetSize(&l);
}

static size_t nvnTextureBuilderGetStorageAlignment(const NvnTexBuilder *b)
{
    DkImageLayout l;
    if (!builder_layout(b, &l)) {
        return 4096;
    }
    uint32_t a = dkImageLayoutGetAlignment(&l);
    return a < 512 ? 512 : a;
}

/* --- texture size (texture_size) --------------------------------------------
 *
 * The player's Texture size setting: a texture whose longest side is larger
 * is drawn from its first mip level that fits (or its last), and the memory
 * of the levels above it is given back with their data. The image the GPU
 * gets is the chain from that level on (o2n_nvn_layout_cut), at its place
 * in the storage; views and copies count levels from there
 * (o2n_nvn_view), a copy or target use of a level left out is skipped
 * (nvn_dk.c target_view), and nothing reads those bytes, so the conversion
 * from the Switch 2's tiling leaves them (nocpu_convert). The game still
 * sees the whole chain: its storage size, address and level count.
 *
 * Only for what the game loads as asset data and nothing writes: 2D textures
 * with more than one level, one sample, packaged or block compressed, in a
 * pool that is not virtual, physical or compressible, and not render targets,
 * linear, display, video or (uncompressed) shader images; and only where that
 * memory can be given back with its data (o2n_nvn_may_drop: lazy memory, or
 * the game's own with own-memory reclaims), else nothing is gained; and once
 * the boot self-test passed (nvn_selftest.c cut_test, g_nvn_cut_test). In a
 * pool the CPU may touch (a game may keep all its textures in such pools,
 * which are also shader code pools), only a texture whose data is already in
 * its storage at nvnTextureInitialize (the first bytes from the cut on are
 * mapped and not all zero): that data is converted from there on at init
 * (raw_init), and a texture the game fills later keeps its full size, since
 * what it writes would map the given-back memory again. That case needs its
 * own self-test pass (g_nvn_cut_cpu_test). Shader code pools give textures
 * partial blocks from the cut on (nvn_dk.c tex_init), as other pools. The
 * chain's sizes must add up: the levels left out (the chain cut long) plus
 * the image from the cut on make the whole chain, at a 512-byte boundary, in
 * deko3d's plain block-linear kind. The sampler's minimum and maximum level
 * of detail then count from the cut too. Game threads. */
static uint32_t g_tex_size;
uint8_t g_nvn_cut_test, g_nvn_cut_cpu_test;

void o2n_nvn_set_texture_size(uint32_t size)
{
    g_tex_size = size;
}

uint32_t o2n_nvn_texture_size(void)
{
    return g_tex_size;
}

/* The longest side a w x h texture keeps (0: no limit). A texture 4:1 or
   longer (sky strips, gradients) is limited on its shortest side instead,
   its longest side at most 512, what 512 keeps: at 256 or 128 a 1024x128
   cloud strip would be 128x16, blocky across the sky. At 512 and above
   nothing changes. */
static uint32_t tex_limit(uint32_t w, uint32_t h)
{
    uint32_t lim = g_tex_size;
    uint32_t side = w > h ? w : h, shortest = w < h ? w : h;
    if (lim && lim < 512 && side / shortest >= 4) {
        uint64_t l = (uint64_t)lim * (side / shortest);
        lim = l > 512 ? 512 : (uint32_t)l;
    }
    return lim;
}

static uint32_t tex_cut(const NvnTex *t, const DkImageLayout *full, uint64_t *skip)
{
    *skip = 0;
    const NvnPool *p = t->pool;
    const O2nNvnFormat *f = o2n_nvn_format(t->format);
    uint32_t w = (uint32_t)(t->width > 0 ? t->width : 1);
    uint32_t h = (uint32_t)(t->height > 0 ? t->height : 1);
    uint32_t side = w > h ? w : h;
    uint32_t lim = tex_limit(w, h);
    if (lim == 512 && w == 2048 && h == 2048 && t->format == 0x4e &&
        t->levels == 12 && !t->flags && t->pool && t->pool->slot == 4)
        lim = 2048;
    if (!lim || side <= lim || t->target != NVN_TARGET_2D || t->levels < 2 ||
        t->samples > 1 || !f || !f->image || !p || !p->mem || t->off < 0) {
        return 0;
    }
    bool compressed = f->image >= DkImageFormat_RGB_BC1 &&
                      f->image <= DkImageFormat_RGBA_ASTC_12x12_sRGB;
    bool depth = f->image >= DkImageFormat_S8 && f->image <= DkImageFormat_ZF32_X24S8;
    if (depth || (!t->has_layout && !compressed) ||
        (t->flags & (NVN_TEX_LINEAR | NVN_TEX_LINEAR_RENDER_TARGET | NVN_TEX_COMPRESSIBLE |
                     NVN_TEX_DISPLAY | NVN_TEX_VIDEO_DECODE)) ||
        ((t->flags & NVN_TEX_IMAGE) && !compressed) ||
        ((t->flags & NVN_TEX_MINIMAL_LAYOUT) && !t->has_layout) ||
        (p->flags & (NVN_POOL_VIRTUAL | NVN_POOL_PHYSICAL | NVN_POOL_COMPRESSIBLE))) {
        return 0;
    }
    bool cpu = !(p->flags & NVN_POOL_CPU_NO_ACCESS);
    uint8_t test = __atomic_load_n(&g_nvn_cut_test, __ATOMIC_ACQUIRE);
    if (test != 3 && (test != 1 || (cpu && __atomic_load_n(&g_nvn_cut_cpu_test,
                                                           __ATOMIC_ACQUIRE) != 1) ||
                      !o2n_nvn_may_drop((uint64_t)(uintptr_t)(p->mem + t->off)))) {
        return 0;
    }
    uint32_t k = 0;
    while ((side >> k) > lim && k + 1 < (uint32_t)t->levels) {
        k++;
    }
    NvnTex head = *t;
    head.levels = (int32_t)k;
    DkImageLayout lh, lc;
    NvnTex cut = *t;
    cut.cut = (uint8_t)k;
    if (!o2n_nvn_layout(&head, &lh) || !o2n_nvn_layout_cut(&cut, &lc)) {
        return 0;
    }
    uint64_t lead = dkImageLayoutGetSize(&lh), all = dkImageLayoutGetSize(full);
    if (dkImageLayoutGetAlignment(full) != 512 || dkImageLayoutGetAlignment(&lc) != 512 ||
        (lead & 511) || lead + dkImageLayoutGetSize(&lc) != all) {
        ONCE("NVN: a %ux%u texture (format 0x%x, %d levels) keeps its full size: its levels "
             "from %u on are not laid out as a chain of their own (0x%lx + 0x%lx of 0x%lx "
             "bytes)",
             w, h, t->format, t->levels, k, (unsigned long)lead,
             (unsigned long)dkImageLayoutGetSize(&lc), (unsigned long)all);
        return 0;
    }
    if (cpu) {
        const uint8_t *kp = p->mem + t->off + lead;
        uint64_t kn = all - lead < PKG_SAMPLE ? all - lead : PKG_SAMPLE;
        if (!page_mapped(kp) || !page_mapped(kp + kn - 1) || !pkg_sig(kp, kn)) {
            return 0; /* filled later: what the game writes would map it again */
        }
    }
    *skip = lead;
    return k;
}

/* The game's return addresses above this entry's own (its frame records:
   the x29 chain), up to n; 0 where the chain leaves the stack. fp: the
   entry's __builtin_frame_address(0). The census names a texture's maker
   with them (the first ones are often wrappers shared by all). Records are
   read only inside the mapping that holds fp (the stack). */
static void game_callers(const void *fp, uint64_t *out, uint32_t n)
{
    MemoryInfo mi;
    u32 pi;
    if (!fp || R_FAILED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)fp))) {
        return;
    }
    const uint64_t end = mi.addr + mi.size;
    const uint64_t *prev = fp, *f = (const uint64_t *)(uintptr_t)prev[0];
    for (uint32_t i = 0; i < n; i++) {
        uintptr_t a = (uintptr_t)f, b = (uintptr_t)prev;
        if (!f || (a & 15) || a <= b || a - b > 0x40000 || a + 16 > end) {
            return;
        }
        out[i] = f[1];
        prev = f;
        f = (const uint64_t *)(uintptr_t)f[0];
    }
}

static bool nvnTextureInitialize(NvnTex *t, const NvnTexBuilder *b)
{
    FIRST("nvnTextureInitialize");
    ensure_device();
    NvnTex rec;
    tex_from_builder(&rec, b);
    /* The game made a texture in this object before (finalized or not, the
       old fields are still there) with the same memory and format, and this
       one is smaller: a scene target lowered in place. Its first size goes
       along, for the scene upscaler (nvn_dk.c scene_stretch). */
    rec.full_w = rec.full_h = 0;
    if ((t->magic == NVN_TEX_MAGIC || t->magic == 0) && t->slot && rec.pool &&
        t->pool == rec.pool && t->off == rec.off && t->format == rec.format &&
        t->target == rec.target && rec.width > 0 && rec.height > 0) {
        uint32_t ow = t->full_w ? t->full_w : (uint32_t)t->width;
        uint32_t oh = t->full_h ? t->full_h : (uint32_t)t->height;
        uint32_t nw = (uint32_t)rec.width, nh = (uint32_t)rec.height;
        if (nw <= ow && nh <= oh && (nw < ow || nh < oh) && ow <= 0xFFFFu && oh <= 0xFFFFu) {
            rec.full_w = (uint16_t)ow;
            rec.full_h = (uint16_t)oh;
        }
    }
    uint32_t pend = 0;
    uint64_t skip = 0; /* bytes of the levels left out (tex_cut) */
    bool live = rec.pool && rec.pool->magic == NVN_POOL_MAGIC;
    bool nocpu = live && (rec.pool->flags & NVN_POOL_CPU_NO_ACCESS);
    /* A pool the CPU may touch: the layout only for a texture tex_cut may
       take (larger than texture_size, with more than one level). */
    bool large = g_tex_size && rec.levels > 1 &&
                 ((uint32_t)rec.width > g_tex_size || (uint32_t)rec.height > g_tex_size);
    if (nocpu || (live && large)) {
        DkImageLayout l;
        if (o2n_nvn_layout(&rec, &l)) {
            rec.cut = (uint8_t)tex_cut(&rec, &l, &skip);
            if (nocpu) {
                pend = nocpu_convert(&rec, skip, dkImageLayoutGetSize(&l));
            }
        }
    }
    uint64_t up[NVN_TEX_CALLERS] = {0};
    game_callers(__builtin_frame_address(0), up, NVN_TEX_CALLERS);
    NvnCall c = {.op = NC_TEX_INIT,
                 .a = {0, 0, 0, (uint64_t)(uintptr_t)__builtin_return_address(0)},
                 .p = {&rec, up}};
    if (rpc(&c) != 0) {
        nocpu_pend_bind(pend, 0);
        o2n_memset(t, 0, sizeof(*t));
        return false;
    }
    rec.magic = NVN_TEX_MAGIC;
    rec.slot = (uint32_t)c.a[0];
    nocpu_pend_bind(pend, rec.slot);
    rec.storage_size = c.a[1];
    if(rec.target==NVN_TARGET_3D && rec.pool){
        static unsigned samples;
        unsigned n=__atomic_add_fetch(&samples,1,__ATOMIC_RELAXED);
        if(n<=96 || !(n%500))
            O2N_INFO("P316: volume %u slot %u dim %ux%ux%u fmt %x flags %x pool %u cut %u bytes %lu",
            n,rec.slot,rec.width,rec.height,rec.depth,rec.format,rec.flags,rec.pool->slot,(unsigned)rec.cut,(unsigned long)rec.storage_size);
    }

    if (rec.width == 2048 && rec.height == 2048 && rec.format == 0x4e &&
        rec.levels == 12 && !rec.flags && rec.pool && rec.pool->slot == 4)
        O2N_INFO("P316: detail BC7 slot %u cut %u skip %lu storage %lu",
                 rec.slot, (unsigned)rec.cut, (unsigned long)skip, (unsigned long)rec.storage_size);
    if (rec.width==8192 && rec.height==4096 && rec.pool)
        O2N_INFO("P316: giant fmt %x levels %d pool %u layout %u cut %u skip %lu storage %lu",
                 rec.format,rec.levels,rec.pool->slot,(unsigned)rec.has_layout,
                 (unsigned)rec.cut,(unsigned long)skip,(unsigned long)rec.storage_size);
    rec.gpu = c.a[2];
    o2n_memcpy(t, &rec, sizeof(rec));
    /* Converted first, so the watch keeps the converted bytes as its
       reference. */
    if (rec.width>=256 && rec.height>=128 && rec.levels<=2 && rec.pool && !(rec.flags & NVN_TEX_COMPRESSIBLE)) {
        static unsigned samples;
        if (__atomic_fetch_add(&samples,1,__ATOMIC_RELAXED)<350)
            O2N_INFO("P316: UI candidate %u fmt %x dim %dx%d levels %d pool %u flags %x layout %u",rec.slot,rec.format,rec.width,rec.height,rec.levels,rec.pool->slot,rec.flags,(unsigned)rec.has_layout);
    }
    bool watched = pkg_watched(&rec);
    if (raw_add(&rec, watched, skip) && watched) {
        raw_init(&rec, skip);
    }
    if (pkg_watched(&rec)) {
        pkg_init(&rec, skip);
    }
    return true;
}

uint32_t g_nvn_top_freed[NVN_TOP_KINDS], g_nvn_top_gen[NVN_TOP_KINDS];
uint64_t g_nvn_top_freed_bytes[NVN_TOP_KINDS];

static void nvnTextureFinalize(NvnTex *t)
{
    if (t->magic == NVN_TEX_MAGIC) {
        raw_drop(t, false);
        nocpu_pend_tex_gone(t, false);
        NvnCensus *k = nvn_census(t->pool);
        __atomic_fetch_add(&k->tex_freed, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&k->tex_freed_bytes, t->storage_size, __ATOMIC_RELAXED);
        NvnTexHost *h = nvn_tex_host(t->slot);
        if (h && h->top_kind && h->top_kind <= NVN_TOP_KINDS &&
            __atomic_load_n(&g_nvn_top_gen[h->top_kind - 1], __ATOMIC_RELAXED) == h->top_gen) {
            __atomic_fetch_add(&g_nvn_top_freed[h->top_kind - 1], 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_nvn_top_freed_bytes[h->top_kind - 1], h->bytes,
                               __ATOMIC_RELAXED);
        }
        /* Queued submits that draw with it may not have run yet, and the
           game may submit commands it recorded before (on the console the
           commands hold the texture's address): the service thread keeps
           the image for them (nvn_dk.c tex_fini). Only with the service
           thread stuck is the slot freed here. */
        NvnCall c = {.op = NC_TEX_FINI, .a = {t->slot}};
        if (h && !post(&c, NULL, 0, 4) && rpc(&c) != 0) {
            h->ok = 0;
            __atomic_store_n(&h->used, 0, __ATOMIC_RELEASE);
        }
    }
    t->magic = 0;
}

static int nvnTextureGetWidth(const NvnTex *t)
{
    return t->width;
}

static int nvnTextureGetHeight(const NvnTex *t)
{
    return t->height;
}

static int nvnTextureGetFormat(const NvnTex *t)
{
    return (int)t->format;
}

static int nvnTextureGetFlags(const NvnTex *t)
{
    return (int)t->flags;
}

static int nvnTextureGetTarget(const NvnTex *t)
{
    return (int)t->target;
}

static int nvnTextureGetStorageSize(const NvnTex *t)
{
    return (int)t->storage_size;
}

static uint64_t nvnTextureGetTextureAddress(const NvnTex *t)
{
    if (t->magic != NVN_TEX_MAGIC) {
        return 0;
    }
    nvn_pool_mixed(pool_host(t->pool));
    return t->gpu;
}

/* CPU texel access works on linear textures only (rows at the stride). */
static uint8_t *texel_base(const NvnTex *t, const NvnCopyRegion *r, size_t *row, size_t *bytes)
{
    if (!(t->flags & (NVN_TEX_LINEAR | NVN_TEX_LINEAR_RENDER_TARGET)) || !t->pool || !r ||
        t->stride <= 0) {
        return 0;
    }
    size_t bpp = (size_t)t->stride / (size_t)(t->width > 0 ? t->width : 1);
    if (!bpp) {
        return 0;
    }
    *row = (size_t)t->stride;
    *bytes = (size_t)r->width * bpp;
    return t->pool->mem + t->off + (size_t)r->y * (size_t)t->stride + (size_t)r->x * bpp;
}

/* Texel calls by call site and texture (nvn_priv.h NvnTexelSite): which game
   code reads or writes which texture through WriteTexels / ReadTexels, how
   often and for how long. The frame pacing summary lists them. */
NvnTexelSite g_nvn_texel_sites[NVN_TEXEL_SITES];

/* how: 0 a linear texture copied on the CPU, 1 a block-linear one by a GPU
   copy waited for, 2 a block-linear one read on the CPU (bl_cpu_read). */
static void texel_count(const NvnTex *t, const NvnCopyRegion *r, uint64_t lr, bool read,
                        uint32_t how, uint64_t t0)
{
    uint64_t ns = armTicksToNs(armGetSystemTick() - t0);
    uint32_t slot = t && t->magic == NVN_TEX_MAGIC ? t->slot : 0;
    uint32_t key = (uint32_t)read | how << 1;
    NvnTexelSite *e = NULL;
    /* The site's entry; else a free one is claimed. Two threads that miss
       at once can claim two entries for one site (the log then shows it
       twice). */
    for (uint32_t i = 0; i < NVN_TEXEL_SITES && !e; i++) {
        NvnTexelSite *c = &g_nvn_texel_sites[i];
        if (__atomic_load_n(&c->state, __ATOMIC_ACQUIRE) == 2 && c->lr == lr &&
            c->slot == slot && c->kind == key) {
            e = c;
        }
    }
    for (uint32_t i = 0; i < NVN_TEXEL_SITES && !e; i++) {
        NvnTexelSite *c = &g_nvn_texel_sites[i];
        uint32_t want = 0;
        if (__atomic_compare_exchange_n(&c->state, &want, 1, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            c->lr = lr;
            c->slot = slot;
            c->kind = key;
            c->width = t ? (uint32_t)t->width : 0;
            c->height = t ? (uint32_t)t->height : 0;
            c->format = t ? t->format : 0;
            c->calls = c->texels = c->ns = c->calls_all = 0;
            __atomic_store_n(&c->state, 2, __ATOMIC_RELEASE);
            e = c;
        }
    }
    if (!e) {
        __atomic_fetch_add(&g_nvn_texel_sites_full, 1, __ATOMIC_RELAXED);
        return;
    }
    e->rw = r ? (uint32_t)r->width : 0;
    e->rh = r ? (uint32_t)r->height : 0;
    uint64_t b = r && r->width > 0 && r->height > 0 ? (uint64_t)r->width * (uint64_t)r->height : 0;
    __atomic_fetch_add(&e->calls, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&e->texels, b, __ATOMIC_RELAXED);
    __atomic_fetch_add(&e->ns, ns, __ATOMIC_RELAXED);
    __atomic_fetch_add(&e->calls_all, 1, __ATOMIC_RELAXED);
}

uint64_t g_nvn_texel_sites_full;

/* nvnTextureReadTexels on a block-linear texture, read on the CPU. The GPU
   copy (NC_TEXELS) stops the game thread and the service thread for a GPU
   round trip (on its own queue; without that queue it also waits for every
   submit queued before it, on a GPU-bound frame tens of ms). NVN
   reads such a texture on the CPU too, and its storage is the game's pool
   memory (the deko3d blocks lie over it), so the CPU can read it the same
   way, as on the console after the game's own sync wait. Taken for level 0
   of a 2D texture of an uncompressed format, and only once a GPU copy of the
   whole texture gave the same bytes as the CPU read with one block height
   and no other (bl_check): a layout this does not know keeps the GPU copy.
   The check proves the addressing. That the game waits for the GPU before
   it reads, as it must on the console, is not checked: a CPU read sees the
   memory as it is at the call, where the GPU copy saw it after all work
   queued before. */
#define BL_CHECK_MAX (64u << 10) /* the largest texture checked, bytes */
#define BL_TRIES 8               /* checks that could not decide, before giving up */
static uint8_t g_bl_buf[BL_CHECK_MAX];
/* The texture's storage as the service thread copied it right after the GPU
   copy (NC_TEXELS a[3], a[4], out[1]): a texture the game draws every frame
   has changed again by the time the game thread compares. g_bl_busy: one
   check at a time; another read meanwhile is not checked. */
static uint8_t g_bl_raw[BL_CHECK_MAX];
static uint32_t g_bl_busy;
static uint32_t g_bl_cpu, g_bl_gpu; /* textures read on the CPU, kept on the GPU copy */

typedef struct {
    NvnTexHost *h;
    const uint8_t *base;
    uint32_t bpb, wb, rows; /* bytes per texel, level 0's width in bytes, rows */
} BlTex;

/* Whether a read can be a CPU read; else *why says why not. */
static bool bl_tex(const NvnTex *t, const NvnView *v, const NvnCopyRegion *r, BlTex *o,
                   const char **why)
{
    *why = "no texture, pool or region";
    if (!t || t->magic != NVN_TEX_MAGIC || !r || !t->pool || t->pool->magic != NVN_POOL_MAGIC ||
        !t->pool->mem || t->off < 0) {
        return false;
    }
    *why = "its pool has no CPU access";
    if (t->pool->flags & NVN_POOL_CPU_NO_ACCESS) {
        return false;
    }
    *why = "its larger levels are left out (texture_size)";
    if (t->cut) {
        return false;
    }
    *why = "not a 2D texture of one sample";
    if ((t->target != NVN_TARGET_2D && t->target != NVN_TARGET_RECTANGLE) || t->samples > 1 ||
        (t->flags & (NVN_TEX_LINEAR | NVN_TEX_LINEAR_RENDER_TARGET))) {
        return false;
    }
    *why = "a level other than 0";
    if (v && (v->set & NVN_VIEW_LEVELS) && v->base_level != 0) {
        return false;
    }
    const O2nNvnFormat *f = o2n_nvn_format(t->format);
    const O2nNvnFormat *vf = v && (v->set & NVN_VIEW_FORMAT) ? o2n_nvn_format(v->format) : f;
    uint32_t bw = 1, bh = 1, vbw = 1, vbh = 1;
    uint32_t b = f && f->image ? o2n_dk_format_block(f->image, &bw, &bh) : 0;
    uint32_t vb = vf && vf->image ? o2n_dk_format_block(vf->image, &vbw, &vbh) : 0;
    *why = "a block-compressed format, or one whose view has other texel sizes";
    if (!b || b != vb || (b & (b - 1)) || b > 16 || bw != 1 || bh != 1 || vbw != 1 || vbh != 1) {
        return false;
    }
    uint32_t w = (uint32_t)(t->width > 0 ? t->width : 1), h = (uint32_t)(t->height > 0 ? t->height : 1);
    *why = "a region outside layer 0 or the texture";
    if (r->x < 0 || r->y < 0 || r->z != 0 || r->width <= 0 || r->height <= 0 || r->depth != 1 ||
        (uint32_t)r->x + (uint32_t)r->width > w || (uint32_t)r->y + (uint32_t)r->height > h) {
        return false;
    }
    NvnTexHost *th = nvn_tex_host(t->slot);
    *why = "no deko3d image";
    if (!th || !th->ok || th->buffer) {
        return false;
    }
    *o = (BlTex){th, t->pool->mem + t->off, b, w * b, h};
    return true;
}

/* Before a CPU read of a CPU-cached pool: lines cached before the GPU wrote. */
static void bl_cache(const NvnTex *t, const BlTex *b, uint32_t tile_h)
{
    if (t->pool->flags & NVN_POOL_CPU_CACHED) {
        uint64_t n = o2n_bl_size(b->wb, b->rows, tile_h);
        dcache_flush((void *)b->base, n < t->storage_size ? n : t->storage_size);
    }
}

/* True when the read was done on the CPU. */
static bool bl_cpu_read(const NvnTex *t, const NvnView *v, const NvnCopyRegion *r, void *out)
{
    BlTex b;
    const char *why;
    if (!bl_tex(t, v, r, &b, &why)) {
        /* Once per texture, for the first 8: which rule kept the GPU copy. */
        static uint32_t logged;
        NvnTexHost *h = t && t->magic == NVN_TEX_MAGIC ? nvn_tex_host(t->slot) : NULL;
        if (h && !h->bl_why && __atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 8) {
            h->bl_why = 1;
            O2N_INFO("NVN: texture %u (%dx%d, format 0x%x, target %u, %d sample(s)): texel reads "
                     "stay GPU copies: %s (region %d,%d,%d %dx%dx%d)",
                     t->slot, t->width, t->height, t->format, t->target, t->samples, why,
                     r ? r->x : 0, r ? r->y : 0, r ? r->z : 0, r ? r->width : 0,
                     r ? r->height : 0, r ? r->depth : 0);
        }
        return false;
    }
    if (__atomic_load_n(&b.h->bl_state, __ATOMIC_ACQUIRE) != 1) {
        return false;
    }
    bl_cache(t, &b, b.h->bl_tile_h);
    o2n_bl_read(b.base, b.wb, b.h->bl_tile_h, (uint32_t)r->x * b.bpb, (uint32_t)r->y,
                (uint32_t)r->width * b.bpb, (uint32_t)r->height, out);
    return true;
}

/* Bytes of the texture's storage the check needs (0: no check): a read of
   the whole of level 0 of a texture not decided yet. */
static uint64_t bl_check_span(const NvnTex *t, const NvnView *v, const NvnCopyRegion *r, BlTex *b)
{
    const char *why;
    if (!bl_tex(t, v, r, b, &why) || __atomic_load_n(&b->h->bl_state, __ATOMIC_ACQUIRE) != 0 ||
        r->x != 0 || r->y != 0 || (uint32_t)r->width * b->bpb != b->wb ||
        (uint32_t)r->height != b->rows || (uint64_t)b->wb * b->rows > BL_CHECK_MAX) {
        return 0;
    }
    return t->storage_size < BL_CHECK_MAX ? t->storage_size : BL_CHECK_MAX;
}

/* After a GPU copy of the whole of level 0 into `got`, with `raw` the
   storage's first `span` bytes as the GPU left them: the block heights (1 to
   32 GOBs) whose CPU read gives the same bytes. Exactly one (or, one GOB
   wide, any: then they all address alike) makes the texture's later reads
   CPU reads. Bytes all alike, several heights or none matching decide
   nothing; after BL_TRIES such checks the texture keeps the GPU copy. */
static void bl_check(const NvnTex *t, const BlTex *bp, const void *got, const uint8_t *raw,
                     uint64_t span)
{
    BlTex b = *bp;
    uint64_t n = (uint64_t)b.wb * b.rows;
    const uint8_t *g = got;
    bool varied = false;
    for (uint64_t i = 1; i < n && !varied; i++) {
        varied = g[i] != g[0];
    }
    uint32_t match = 0, nmatch = 0, best_th = 0;
    uint64_t best = 0; /* the closest height's equal bytes */
    if (varied) {
        for (uint32_t th = 0; th <= 5; th++) {
            if (o2n_bl_size(b.wb, b.rows, th) > span) {
                continue;
            }
            o2n_bl_read(raw, b.wb, th, 0, 0, b.wb, b.rows, g_bl_buf);
            uint64_t eq = 0;
            for (uint64_t i = 0; i < n; i++) {
                eq += g_bl_buf[i] == g[i];
            }
            if (eq > best) {
                best = eq;
                best_th = th;
            }
            if (eq == n) {
                match |= 1u << th;
                nmatch++;
            }
        }
    }
    uint32_t th = match ? (uint32_t)__builtin_ctz(match) : 0;
    bool one_gob = b.wb <= 64;
    uint8_t state = 0;
    if (varied && nmatch && (nmatch == 1 || one_gob)) {
        state = 1;
    } else if (++b.h->bl_tries >= BL_TRIES) {
        state = 2;
    }
    if (!state) {
        return;
    }
    b.h->bl_tile_h = (uint8_t)th;
    __atomic_store_n(&b.h->bl_state, state, __ATOMIC_RELEASE);
    if (state == 1) {
        uint32_t k = __atomic_add_fetch(&g_bl_cpu, 1, __ATOMIC_RELAXED);
        if (k <= 8) {
            /* Which block height the GPU uses for a level 0 smaller than the
               image's blocks is not known (blocklinear.h); this records it. */
            uint32_t asked = nvn_tile_h(t);
            O2N_INFO("NVN: texture %u (%dx%d, format 0x%x): texel reads on the CPU from now on "
                     "(a GPU copy matched blocks of %u GOB(s)%s; asked for the image: %u, or 1 "
                     "with a minimal layout; halved for its height: %u)",
                     t->slot, t->width, t->height, t->format, 1u << th,
                     one_gob ? ", any height: one GOB wide" : "", 1u << asked,
                     1u << o2n_bl_level_tile_h(asked, b.rows));
        }
    } else {
        uint32_t k = __atomic_add_fetch(&g_bl_gpu, 1, __ATOMIC_RELAXED);
        if (k <= 8) {
            O2N_ERR("NVN: texture %u (%dx%d, format 0x%x): texel reads stay GPU copies: %s "
                    "(the closest, blocks of %u GOB(s), gave %lu of %lu bytes; storage %lu bytes)",
                    t->slot, t->width, t->height, t->format,
                    !varied  ? "its bytes were all alike in the last check"
                    : nmatch ? "several block heights matched in the last check"
                             : "no block height gave the GPU copy's bytes in the last check",
                    1u << best_th, (unsigned long)best, (unsigned long)n,
                    (unsigned long)t->storage_size);
        }
    }
}

static void nvnTextureWriteTexels(const NvnTex *t, const NvnView *v, const NvnCopyRegion *r,
                                  const void *src)
{
    const uint64_t t0 = armGetSystemTick(), lr = (uint64_t)(uintptr_t)__builtin_return_address(0);
    pkg_tex_write(t, "nvnTextureWriteTexels");
    size_t row, bytes;
    uint8_t *dst = texel_base(t, r, &row, &bytes);
    if (!dst) {
        /* Block-linear: tiled by a GPU copy on the service thread. */
        FIRST("nvnTextureWriteTexels on a block-linear texture (GPU copy)");
        NvnCall c = {.op = NC_TEXELS, .a = {0, t->magic == NVN_TEX_MAGIC ? t->slot : 0, 0},
                     .p = {v, r, src}};
        rpc(&c);
        texel_count(t, r, lr, false, 1, t0);
        return;
    }
    nvn_pool_mixed(pool_host(t->pool));
    const uint8_t *s = src;
    for (int y = 0; y < r->height; y++) {
        o2n_memcpy(dst + (size_t)y * row, s + (size_t)y * bytes, bytes);
    }
    texel_count(t, r, lr, false, 0, t0);
}

static void nvnTextureReadTexels(const NvnTex *t, const NvnView *v, const NvnCopyRegion *r,
                                 void *out)
{
    const uint64_t t0 = armGetSystemTick(), lr = (uint64_t)(uintptr_t)__builtin_return_address(0);
    size_t row, bytes;
    uint8_t *src = texel_base(t, r, &row, &bytes);
    if (!src) {
        if (bl_cpu_read(t, v, r, out)) {
            texel_count(t, r, lr, true, 2, t0);
            return;
        }
        FIRST("nvnTextureReadTexels on a block-linear texture (GPU copy)");
        BlTex b;
        uint64_t span = bl_check_span(t, v, r, &b);
        if (span && __atomic_exchange_n(&g_bl_busy, 1, __ATOMIC_ACQUIRE)) {
            span = 0;
        }
        NvnCall c = {.op = NC_TEXELS,
                     .a = {0, t->magic == NVN_TEX_MAGIC ? t->slot : 0, 1,
                           span ? (uint64_t)(uintptr_t)b.base : 0, span},
                     .p = {v, r, NULL},
                     .out = {out, span ? g_bl_raw : NULL}};
        rpc(&c);
        if (span) {
            if (c.result == 0) {
                bl_check(t, &b, out, g_bl_raw, span);
            }
            __atomic_store_n(&g_bl_busy, 0, __ATOMIC_RELEASE);
        }
        texel_count(t, r, lr, true, 1, t0);
        return;
    }
    uint8_t *d = out;
    for (int y = 0; y < r->height; y++) {
        o2n_memcpy(d + (size_t)y * bytes, src + (size_t)y * row, bytes);
    }
    texel_count(t, r, lr, true, 0, t0);
}

static void nvnTextureFlushTexels(const NvnTex *t, const NvnView *v, const NvnCopyRegion *r)
{
    (void)v;
    (void)r;
    cache_flush(t->pool, t->off, (size_t)t->storage_size);
}

static void nvnTextureInvalidateTexels(const NvnTex *t, const NvnView *v, const NvnCopyRegion *r)
{
    (void)v;
    (void)r;
    cache_flush(t->pool, t->off, (size_t)t->storage_size);
}

static void nvnTextureViewSetDefaults(NvnView *v)
{
    o2n_memset(v, 0, sizeof(*v));
}

static void nvnTextureViewSetLevels(NvnView *v, int base, int n)
{
    v->set |= NVN_VIEW_LEVELS;
    v->base_level = (uint8_t)base;
    v->nlevels = (uint8_t)n;
}

static void nvnTextureViewSetLayers(NvnView *v, int min, int n)
{
    v->set |= NVN_VIEW_LAYERS;
    v->min_layer = (uint16_t)min;
    v->nlayers = (uint16_t)n;
}

static void nvnTextureViewSetFormat(NvnView *v, int f)
{
    v->set |= NVN_VIEW_FORMAT;
    v->format = (uint16_t)f;
}

static void nvnTextureViewSetTarget(NvnView *v, int t)
{
    v->set |= NVN_VIEW_TARGET;
    v->target = (uint8_t)t;
}

static void nvnTextureViewSetSwizzle(NvnView *v, int r, int g, int b, int a)
{
    v->set |= NVN_VIEW_SWIZZLE;
    v->swizzle[0] = (uint8_t)r;
    v->swizzle[1] = (uint8_t)g;
    v->swizzle[2] = (uint8_t)b;
    v->swizzle[3] = (uint8_t)a;
}

static void nvnTextureViewSetDepthStencilMode(NvnView *v, int m)
{
    v->set |= NVN_VIEW_DSMODE;
    v->dsmode = (uint8_t)m;
}

/* --- texture and sampler pools ------------------------------------------------------- */

static uint8_t *desc_slot(const NvnDescPool *dp, int id);

/* The driver-reserved descriptors get the placeholders. */
static void fill_reserved(NvnDescPool *dp, const void *desc)
{
    if (!g_nvn_dummy_ok) {
        return;
    }
    int n = dp->n < NVN_RESERVED_DESCRIPTORS ? dp->n : NVN_RESERVED_DESCRIPTORS;
    for (int i = 0; i < n; i++) {
        uint8_t *d = desc_slot(dp, i);
        if (d) {
            o2n_memcpy(d, desc, 32);
        }
    }
    cache_flush(dp->pool, dp->off, (size_t)n * 32);
}

/* The texture pools in use (a game has one or two), for tex_skip. */
static NvnDescPool *g_tex_pools[8];

static bool nvnTexturePoolInitialize(NvnDescPool *tp, const NvnPool *p, int64_t off, int n)
{
    FIRST("nvnTexturePoolInitialize");
    ensure_device();
    tp->pool = p;
    tp->off = off;
    tp->n = n;
    tp->magic = NVN_DPOOL_MAGIC;
    fill_reserved(tp, &g_nvn_dummy_tex);
    for (uint32_t i = 0; i < 8; i++) {
        NvnDescPool *none = NULL;
        if (__atomic_load_n(&g_tex_pools[i], __ATOMIC_ACQUIRE) == tp ||
            __atomic_compare_exchange_n(&g_tex_pools[i], &none, tp, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            break;
        }
    }
    return true;
}

static void nvnTexturePoolFinalize(NvnDescPool *tp)
{
    for (uint32_t i = 0; i < 8; i++) {
        NvnDescPool *own = tp;
        __atomic_compare_exchange_n(&g_tex_pools[i], &own, NULL, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE);
    }
    tp->magic = 0;
}

static const NvnPool *nvnTexturePoolGetMemoryPool(const NvnDescPool *tp)
{
    return tp->pool;
}

static int64_t nvnTexturePoolGetMemoryOffset(const NvnDescPool *tp)
{
    return tp->off;
}

static int nvnTexturePoolGetSize(const NvnDescPool *tp)
{
    return tp->n;
}

static uint8_t *desc_slot(const NvnDescPool *dp, int id)
{
    if (!dp || !dp->pool || id < 0 || id >= dp->n) {
        return 0;
    }
    uint64_t off = (uint64_t)dp->off + (uint64_t)id * 32u;
    if (off + 32 > dp->pool->size) {
        return 0;
    }
    return dp->pool->mem + off;
}

NvnRegEntry g_nvn_reg_tex[NVN_REG_TEX_PAGES * NVN_REG_PAGE];
NvnRegEntry g_nvn_reg_img[NVN_REG_IMG_PAGES * NVN_REG_PAGE];
uint16_t g_nvn_reg_tex_dir[NVN_REG_IDS >> NVN_REG_PAGE_BITS];
uint16_t g_nvn_reg_img_dir[NVN_REG_IDS >> NVN_REG_PAGE_BITS];
static uint32_t g_reg_tex_pages, g_reg_img_pages;

/* The table entry of a texture or image id (nvn_priv.h), its range's page
   taken on the first registration in it; NULL when the pages ran out. */
static NvnRegEntry *reg_entry(bool image, uint32_t id)
{
    if (id >= NVN_REG_IDS) {
        return NULL;
    }
    uint16_t *d = &(image ? g_nvn_reg_img_dir : g_nvn_reg_tex_dir)[id >> NVN_REG_PAGE_BITS];
    uint32_t pg = __atomic_load_n(d, __ATOMIC_ACQUIRE);
    if (!pg) {
        uint32_t *used = image ? &g_reg_img_pages : &g_reg_tex_pages;
        uint32_t pages = image ? NVN_REG_IMG_PAGES : NVN_REG_TEX_PAGES;
        uint32_t n = __atomic_load_n(used, __ATOMIC_RELAXED) < pages
                         ? __atomic_fetch_add(used, 1, __ATOMIC_RELAXED)
                         : pages;
        if (n >= pages) {
            ONCE("NVN: the %s registration table is full (%u ranges of %u ids); "
                 "registrations at id %u and other new ranges are not named in diagnostics",
                 image ? "image" : "texture", pages, NVN_REG_PAGE, id);
            return NULL;
        }
        uint16_t z = 0;
        pg = n + 1;
        if (!__atomic_compare_exchange_n(d, &z, (uint16_t)pg, false, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE)) {
            pg = z; /* another thread took a page for the range first: that one */
        }
    }
    return &(image ? g_nvn_reg_img : g_nvn_reg_tex)[(pg - 1) * NVN_REG_PAGE +
                                                    (id & (NVN_REG_PAGE - 1))];
}

/* A registered view that deko3d would make reach past its texture's
   image (its release build checks nothing of a view; nvn_dk.c view_fits
   does so for targets and copies). For an array image the descriptor
   starts layer-offset layers in and spans the layers asked for, or the
   image's less the offset: an offset at or past the last layer starts past
   the image and wraps the count to thousands, a count past the last layer
   lets the shader's layer index read past it. A level past the image's
   asks for levels it does not have. The GPU then reads past the image
   (a texture unit page fault). The view is kept inside: the last layer or
   level at most, the count cut. Logged (the first 16). */
static void view_keep_inside(uint32_t slot, const NvnView *v, DkImageView *view)
{
    const NvnTexHost *h = nvn_tex_host(slot);
    if (!v || !h || !h->ok) {
        return;
    }
    uint32_t off = view->layerOffset, cnt = view->layerCount, lvl = view->mipLevelOffset;
    bool cut = false;
    bool array = h->target == NVN_TARGET_1D_ARRAY || h->target == NVN_TARGET_2D_ARRAY ||
                 h->target == NVN_TARGET_2D_MULTISAMPLE_ARRAY ||
                 h->target == NVN_TARGET_CUBEMAP_ARRAY;
    if (array && (v->set & NVN_VIEW_LAYERS) && h->layers) {
        if (off >= h->layers) {
            view->layerOffset = (uint16_t)(h->layers - 1);
            view->layerCount = 1;
            cut = true;
        } else if (cnt && off + cnt > h->layers) {
            view->layerCount = (uint16_t)(h->layers - off);
            cut = true;
        }
    }
    if ((v->set & NVN_VIEW_LEVELS) && h->levels && lvl >= h->levels) {
        view->mipLevelOffset = (uint8_t)(h->levels - 1);
        view->mipLevelCount = 1;
        cut = true;
    }
    static uint32_t told;
    if (cut && __atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 16) {
        O2N_ERR("NVN: texture %u (%ux%u format 0x%x, target %u, pool %u, %u layers, %u levels) "
                "registered with a view of layers %u+%u, levels from %u: deko3d would read past "
                "its image; kept inside it",
                slot, h->width, h->height, h->format, h->target, h->pool, h->layers, h->levels, off,
                cnt, lvl);
    }
}

/* The descriptor of a texture's view (o2n_nvn_view's). It starts below
   the first s levels, which got no data (tex_skip). */
static void desc_make(const NvnTex *t, const NvnView *v, DkImageView *view, bool image,
                      uint32_t s, DkImageDescriptor *d)
{
    const NvnTexHost *h = nvn_tex_host(t->slot);
    view_keep_inside(t->slot, v, view);
    if (s && h && s < h->levels && view->mipLevelOffset < s) {
        uint32_t end = view->mipLevelOffset + view->mipLevelCount;
        view->mipLevelCount = (uint8_t)(!view->mipLevelCount ? 0 : end > s ? end - s : 1);
        view->mipLevelOffset = (uint8_t)s;
    }
    dkImageDescriptorInitialize(d, view, image, false);
    if (view->format) {
        /* A view in a format of another block size (BC7 written as
           RGBA32_Uint blocks): deko3d keeps the image's texel size
           (o2n_nvn_tic_view_dims). */
        const O2nNvnFormat *f = o2n_nvn_format(t->format);
        uint32_t w[8];
        o2n_memcpy(w, d, sizeof(w));
        if (f && o2n_nvn_tic_view_dims(w, f->image, (uint32_t)view->format)) {
            o2n_memcpy(d, w, sizeof(w));
            ONCE("NVN: texture %u (format 0x%x) registered as %s in format 0x%x of another block "
                 "size; its size is given in the view's texels",
                 t->slot, t->format, image ? "an image" : "a texture",
                 v && (v->set & NVN_VIEW_FORMAT) ? v->format : 0);
        }
    }
}

/* The game's texture registrations (register_tex) and tex_skip's check of
   what a descriptor slot holds with its rewrite: without it, a texture
   registered at the id between the two would get the old texture's
   descriptor. */
static O2nSpin g_desc_lock = O2N_SPIN_INIT;

/* A texture whose first n levels get no data (t2t_put): it is drawn from
   level n on, as one loaded with fewer levels. Descriptors made from now
   on start there (desc_make); the ones the game registered before are
   written again, each where a pool still holds this texture's at the id
   the table names (the table is by id, whatever the pool). */
static void tex_skip(const NvnTex *t, uint32_t n)
{
    NvnTexHost *h = nvn_tex_host(t->slot);
    n = n > t->cut ? n - t->cut : 0; /* levels texture_size left out hold none anyway */
    uint32_t was = h ? __atomic_load_n(&h->skip, __ATOMIC_ACQUIRE) : 0;
    if (!h || n <= was) {
        return;
    }
    __atomic_store_n(&h->skip, (uint8_t)n, __ATOMIC_RELEASE);
    static uint32_t told;
    if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 4) {
        O2N_INFO("NVN: texture %u (%dx%d format 0x%x, %d levels) is filled from smaller "
                 "block-compressed textures, level for level; each level is put where it "
                 "fits and the texture is drawn from level %u on",
                 t->slot, t->width, t->height, t->format, t->levels, n);
    }
    for (uint32_t i = 0; i < 8; i++) {
        const NvnDescPool *tp = __atomic_load_n(&g_tex_pools[i], __ATOMIC_ACQUIRE);
        for (int id = 0; tp && tp->magic == NVN_DPOOL_MAGIC && id < tp->n; id++) {
            uint32_t pg = (uint32_t)id < NVN_REG_IDS
                              ? __atomic_load_n(&g_nvn_reg_tex_dir[id >> NVN_REG_PAGE_BITS],
                                                __ATOMIC_ACQUIRE)
                              : 0;
            if (!pg) {
                id |= (int)(NVN_REG_PAGE - 1); /* a range with no registration */
                continue;
            }
            const NvnRegEntry *e =
                &g_nvn_reg_tex[(pg - 1) * NVN_REG_PAGE + ((uint32_t)id & (NVN_REG_PAGE - 1))];
            uint8_t *dst = desc_slot(tp, id);
            DkImageView view;
            DkImageDescriptor d;
            if (!dst || __atomic_load_n(&e->slot, __ATOMIC_ACQUIRE) != t->slot) {
                continue;
            }
            o2n_spin_lock(&g_desc_lock);
            bool put = __atomic_load_n(&e->slot, __ATOMIC_ACQUIRE) == t->slot &&
                       o2n_nvn_view(t->slot, &e->view, &view);
            if (put) {
                desc_make(t, &e->view, &view, false, was, &d);
                put = o2n_memcmp(dst, &d, sizeof(d)) == 0 &&
                      o2n_nvn_view(t->slot, &e->view, &view);
            }
            if (put) {
                desc_make(t, &e->view, &view, false, n, &d);
                o2n_memcpy(dst, &d, sizeof(d));
            }
            o2n_spin_unlock(&g_desc_lock);
            if (put) {
                cache_flush(tp->pool, tp->off + (int64_t)id * 32, 32);
            }
        }
    }
}

static void register_tex(const NvnDescPool *tp, int id, const NvnTex *t, const NvnView *v,
                         bool image)
{
    uint8_t *dst = desc_slot(tp, id);
    if (!dst || !t || t->magic != NVN_TEX_MAGIC) {
        ONCE("NVN: texture registration %d outside its pool, or of an uninitialized texture",
             id);
        return;
    }
    DkImageView view;
    if (!o2n_nvn_view(t->slot, v, &view)) {
        ONCE("NVN: texture %u has no image (format 0x%x); it is registered as a 1x1 white "
             "placeholder",
             t->slot, t->format);
        NvnRegEntry *e = reg_entry(image, (uint32_t)id);
        o2n_spin_lock(&g_desc_lock);
        if (g_nvn_dummy_ok) {
            o2n_memcpy(dst, &g_nvn_dummy_tex, 32);
        }
        if (e) {
            __atomic_store_n(&e->slot, 0, __ATOMIC_RELEASE); /* no longer the id's old texture */
        }
        o2n_spin_unlock(&g_desc_lock);
        if (g_nvn_dummy_ok) {
            cache_flush(tp->pool, tp->off + (int64_t)id * 32, 32);
        }
        return;
    }
    DkImageDescriptor d;
    const NvnTexHost *h = nvn_tex_host(t->slot);
    NvnRegEntry *e = reg_entry(image, (uint32_t)id);
    o2n_spin_lock(&g_desc_lock);
    desc_make(t, v, &view, image, h && !image ? __atomic_load_n(&h->skip, __ATOMIC_ACQUIRE) : 0,
              &d);
    o2n_memcpy(dst, &d, sizeof(d));
    if (e) {
        if (v) {
            o2n_memcpy(&e->view, v, sizeof(e->view));
        } else {
            o2n_memset(&e->view, 0, sizeof(e->view));
        }
        __atomic_store_n(&e->slot, t->slot, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
    if (!e || (__atomic_load_n(&g_nvn_image_ids[(id & 0xFFFF) / 32], __ATOMIC_RELAXED) >>
                   ((uint32_t)id % 32) & 1)) {
        nvn_pool_mixed(pool_host(t->pool)); /* an image handle may name it */
    }
    o2n_spin_unlock(&g_desc_lock);
    cache_flush(tp->pool, tp->off + (int64_t)id * 32, 32);
    if (t->has_layout) {
        pkg_register(t->slot);
    }
}

static void nvnTexturePoolRegisterTexture(const NvnDescPool *tp, int id, const NvnTex *t,
                                          const NvnView *v)
{
    FIRST("nvnTexturePoolRegisterTexture");
    register_tex(tp, id, t, v, false);
}

volatile uint32_t g_nvn_first_image;
uint32_t g_nvn_image_ids[(1u << 16) / 32];

static void nvnTexturePoolRegisterImage(const NvnDescPool *tp, int id, const NvnTex *t,
                                        const NvnView *v)
{
    FIRST("nvnTexturePoolRegisterImage");
    if (!g_nvn_first_image) {
        __atomic_store_n(&g_nvn_first_image, 1, __ATOMIC_RELEASE);
        o2n_nvn_rx_first_image();
    }
    const NvnTexHost *h = t && t->magic == NVN_TEX_MAGIC ? nvn_tex_host(t->slot) : NULL;
    if (h && h->pool) {
        nvn_pool_mixed(&g_nvn.pools[h->pool - 1]);
    }
    register_tex(tp, id, t, v, true);
}

static bool nvnSamplerPoolInitialize(NvnDescPool *sp, const NvnPool *p, int64_t off, int n)
{
    FIRST("nvnSamplerPoolInitialize");
    ensure_device();
    sp->pool = p;
    sp->off = off;
    sp->n = n;
    sp->magic = NVN_DPOOL_MAGIC;
    fill_reserved(sp, &g_nvn_dummy_samp);
    return true;
}

static void register_params(const NvnDescPool *sp, int id, const NvnSamplerParams *pp)
{
    uint8_t *dst = desc_slot(sp, id);
    if (!dst) {
        ONCE("NVN: sampler registration %d outside its pool", id);
        return;
    }
    DkSamplerDescriptor d;
    NvnCall c = {.op = NC_SAMPLER_DESC, .p = {pp}, .out = {&d}};
    if (rpc(&c) != 0) {
        return;
    }
    o2n_memcpy(dst, &d, sizeof(d));
    cache_flush(sp->pool, sp->off + (int64_t)id * 32, 32);
}

static void nvnSamplerPoolRegisterSampler(const NvnDescPool *sp, int id, const NvnSampler *s)
{
    FIRST("nvnSamplerPoolRegisterSampler");
    register_params(sp, id, &s->p);
}

static void nvnSamplerPoolRegisterSamplerBuilder(const NvnDescPool *sp, int id,
                                                 const NvnSamplerBuilder *b)
{
    FIRST("nvnSamplerPoolRegisterSamplerBuilder");
    register_params(sp, id, &b->p);
}

/* --- samplers ------------------------------------------------------------------------- */

static void nvnSamplerBuilderSetDevice(NvnSamplerBuilder *b, void *d)
{
    b->dev = d;
}

static void nvnSamplerBuilderSetMinMagFilter(NvnSamplerBuilder *b, int mi, int ma)
{
    b->p.min_filter = (uint8_t)mi;
    b->p.mag_filter = (uint8_t)ma;
}

static void nvnSamplerBuilderSetWrapMode(NvnSamplerBuilder *b, int s, int t, int r)
{
    b->p.wrap_s = (uint8_t)s;
    b->p.wrap_t = (uint8_t)t;
    b->p.wrap_r = (uint8_t)r;
}

static void nvnSamplerBuilderSetLodClamp(NvnSamplerBuilder *b, float lo, float hi)
{
    b->p.lod_min = lo;
    b->p.lod_max = hi;
}

static void nvnSamplerBuilderSetLodBias(NvnSamplerBuilder *b, float v)
{
    b->p.lod_bias = v;
}

static void nvnSamplerBuilderSetCompare(NvnSamplerBuilder *b, int m, int f)
{
    b->p.compare_mode = (uint8_t)m;
    b->p.compare_func = (uint8_t)f;
}

static void nvnSamplerBuilderSetBorderColor(NvnSamplerBuilder *b, const float *c)
{
    for (int i = 0; i < 4; i++) {
        b->p.border[i] = c[i];
    }
}

static void nvnSamplerBuilderSetMaxAnisotropy(NvnSamplerBuilder *b, float v)
{
    b->p.aniso = v;
}

static void nvnSamplerBuilderSetReductionFilter(NvnSamplerBuilder *b, int r)
{
    b->p.reduction = (uint8_t)r;
}

static bool nvnSamplerInitialize(NvnSampler *s, const NvnSamplerBuilder *b)
{
    FIRST("nvnSamplerInitialize");
    s->magic = NVN_SAMPLER_MAGIC;
    s->zero = 0;
    o2n_memcpy(&s->p, &b->p, sizeof(s->p));
    return true;
}

static void nvnSamplerFinalize(NvnSampler *s)
{
    s->magic = 0;
}

/* --- programs ---------------------------------------------------------------------------- */

static bool nvnProgramInitialize(NvnProg *p, void *d)
{
    (void)d;
    FIRST("nvnProgramInitialize");
    o2n_memset(p, 0, sizeof(*p));
    p->magic = NVN_PROG_MAGIC;
    return true;
}

static uint32_t take_prog_slot(void)
{
    o2n_spin_lock(&g_nvn.lock);
    for (uint32_t b = 0; b < NVN_PROG_BLOCKS; b++) {
        NvnProgHost *blk = g_nvn.prog[b];
        if (!blk) {
            o2n_spin_unlock(&g_nvn.lock);
            /* A new block of the table: made on the service thread. */
            NvnCall c = {.op = NC_PROG_BLOCK, .a = {b}};
            rpc(&c);
            o2n_spin_lock(&g_nvn.lock);
            blk = g_nvn.prog[b];
            if (!blk) {
                break;
            }
        }
        for (uint32_t i = 0; i < NVN_PROG_BLOCK; i++) {
            if (!blk[i].used) {
                o2n_memset(&blk[i], 0, sizeof(blk[i]));
                blk[i].used = 1;
                o2n_spin_unlock(&g_nvn.lock);
                return b * NVN_PROG_BLOCK + i + 1;
            }
        }
    }
    o2n_spin_unlock(&g_nvn.lock);
    return 0;
}

/* Shader keys by where the code was and its control header. The code of a
   keyed shader may be given back (NC_SHADER_SEEN: the runtime runs its own
   translated shaders), so setting the same shader again must take the key
   from here instead of hashing what is there now. Only shaders that made it
   into this table are reported as seen. */
#define SHADER_CACHE_BITS 16
#define SHADER_CACHE_PROBES 32
typedef struct {
    uint64_t data, head, key;
    uint64_t cpu;  /* the code's CPU address if it may be given back, else 0 */
    uint64_t same; /* head's hash without the variant ID (shader_key) */
    uint32_t ncode, used;
} ShaderCacheEnt;
static ShaderCacheEnt g_shader_cache[1u << SHADER_CACHE_BITS];
static O2nSpin g_shader_cache_lock = O2N_SPIN_INIT;
static uint32_t g_shader_cache_used, g_shader_cache_full;

void o2n_nvn_shader_cache_stats(uint32_t *used, uint32_t *full)
{
    *used = __atomic_load_n(&g_shader_cache_used, __ATOMIC_RELAXED);
    *full = __atomic_load_n(&g_shader_cache_full, __ATOMIC_RELAXED);
}

static uint64_t fnv1a(const uint8_t *p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ p[i]) * 0x100000001b3ull;
    }
    return h;
}

/* Looks (data, ncode, head) up; inserts key (and cpu, same) if insert and it
   is missing. True if found (*key set) or inserted. insert 2: a shader keyed
   ahead (code_pool_prekey), an entry left as it is if there; such an entry
   is marked until a lookup finds it, which sets *pre (pre may be NULL). */
static bool shader_cache(uint64_t data, uint32_t ncode, uint64_t head, uint64_t *key, int insert,
                         uint64_t cpu, uint64_t same, bool *pre)
{
    uint64_t h = (data ^ head ^ ncode) * 0x9e3779b97f4a7c15ull;
    uint32_t mask = (1u << SHADER_CACHE_BITS) - 1, i = (uint32_t)(h >> 40) & mask;
    bool done = false;
    o2n_spin_lock(&g_shader_cache_lock);
    for (uint32_t n = 0; n < SHADER_CACHE_PROBES && !done; n++, i = (i + 1) & mask) {
        ShaderCacheEnt *e = &g_shader_cache[i];
        if (e->used && e->data == data && e->ncode == ncode && e->head == head) {
            if (insert == 2) {
                *key = e->key;
            } else if (insert) {
                e->used = 1;
                e->key = *key;
                e->cpu = cpu;
                e->same = same;
            } else {
                *key = e->key;
                if (pre && e->used == 2) {
                    e->used = 1;
                    *pre = true;
                }
            }
            done = true;
        } else if (!e->used) {
            if (insert) {
                e->data = data;
                e->ncode = ncode;
                e->head = head;
                e->key = *key;
                e->cpu = cpu;
                e->same = same;
                e->used = insert == 2 ? 2 : 1;
                g_shader_cache_used++;
                done = true;
            }
            break;
        }
    }
    if (insert && !done) {
        g_shader_cache_full++;
    }
    o2n_spin_unlock(&g_shader_cache_lock);
    return done;
}

/* The key of code given back at cpu (an entry that kept its CPU address): a
   pool made again over the same memory names it by a new GPU address, and an
   archive's variants of one shader share its code, their control sections
   differing only in bytes 0x20..0x2f (an ID). Nothing wrote the code since, so
   it is that entry's code: same compares the control without the ID. Scans the
   table, which happens only then. */
static bool shader_cache_by_cpu(uint64_t cpu, uint32_t ncode, uint64_t same, uint64_t *key)
{
    bool found = false;
    o2n_spin_lock(&g_shader_cache_lock);
    for (uint32_t i = 0; i < (1u << SHADER_CACHE_BITS) && !found; i++) {
        const ShaderCacheEnt *e = &g_shader_cache[i];
        if (e->used && e->cpu == cpu && e->ncode == ncode && e->same == same) {
            *key = e->key;
            found = true;
        }
    }
    o2n_spin_unlock(&g_shader_cache_lock);
    return found;
}

/* The first 8 bytes of SHA-256 over head (0x48 bytes) and code. */
static uint64_t key_of(const uint8_t *head, const uint8_t *code, uint32_t ncode)
{
    O2nSha256 h;
    o2n_sha256_init(&h);
    o2n_sha256_update(&h, head, 0x48);
    o2n_sha256_update(&h, code, ncode);
    uint8_t md[32];
    o2n_sha256_final(&h, md);
    uint64_t k = 0;
    for (int i = 0; i < 8; i++) {
        k = k << 8 | md[i];
    }
    return k;
}

/* The key of the shader whose code is at code (ncode bytes, its own constants
   from c1a on) and whose control section is head (ctl_hashes; hh its hash):
   from the placeholder in the code's place (o2n/nvn_pack.h), else hashed. */
static uint64_t code_key(const uint8_t *head, uint64_t hh, const uint8_t *code, uint32_t ncode,
                         uint32_t c1a)
{
    uint64_t k = 0;
    int r = o2n_placeholder_key(code, c1a < ncode ? c1a : ncode, hh, &k);
    if (r > 0) {
        NOTE_ONCE("NVN: the game data has placeholders for its shaders (first: %016lx)",
                  (unsigned long)k);
        return k;
    }
    if (r < 0) {
        ONCE("NVN: a shader's placeholder in the game data does not name it (control section "
             "hash 0x%lx)", (unsigned long)hh);
    }
    return key_of(head, code, ncode);
}

/* The key cache's two hashes of a control section: of its first 0x48 bytes
   (0x30..0x33 as zero, *head the bytes hashed) and of them without the
   variant ID (0x20..0x2f). */
static void ctl_hashes(const uint8_t *ctl, uint8_t head[0x48], uint64_t *hh, uint64_t *same)
{
    uint8_t idless[0x48];
    o2n_memcpy(head, ctl, 0x48);
    o2n_memset(head + 0x30, 0, 4);
    o2n_memcpy(idless, head, sizeof(idless));
    o2n_memset(idless + 0x20, 0, 0x10);
    *hh = fnv1a(head, 0x48);
    *same = fnv1a(idless, sizeof(idless));
}

static uint64_t rd64(const uint8_t *p)
{
    uint64_t v;
    o2n_memcpy(&v, p, 8);
    return v;
}

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    o2n_memcpy(&v, p, 4);
    return v;
}

/* Shader code is given back where keyed code fills a chunk of its pool
   (NC_SHADER_SEEN), but most shaders in a game's files are never set, so most
   code would stay. A code pool may be one BNSH file's code section (section 4
   of its relocation table, the pool's exact size). So at the first shader
   keyed in a pool, its file is looked for before that shader's control
   section: the nearest BNSH header on a mapped, readable 4 KiB page (files
   load 4 KiB aligned). If one of its stage records names that control section,
   every other shader of the file whose code lies in the pool is keyed now and
   handed to the service thread (its constants kept, its code given back).
   Anything else changes nothing. */
#define PREKEY_BACK (16ull << 20)
static uint32_t g_prekey_pools, g_prekey_missed;

/* A pointer field of a BNSH file as an offset into it: stored as one, an
   address once the game relocated the file (nn::util: every field read here
   is in the file's relocation table). ~0 if it points elsewhere. */
static uint64_t bn_off(uint64_t fa, uint64_t fsz, uint64_t v)
{
    return v < fsz ? v : v - fa < fsz ? v - fa : ~0ull;
}

static bool bn_in(uint64_t off, uint64_t n, uint64_t fsz)
{
    return off <= fsz && n <= fsz - off;
}

/* Whether [a, a + n) can be read: readable now (svcQueryMemory), or lazy
   memory not mapped yet (a read maps it). A chunk counted as mapped may
   still not be readable: another pool's memory the CPU may not touch. */
static bool prekey_readable(const O2nCommit *c, uint64_t a, uint64_t n)
{
    uint64_t ch = 1ull << c->shift;
    for (uint64_t p = a & ~0xfffull; p < a + n;) {
        MemoryInfo mi;
        u32 pi;
        if (!o2n_commit_inside(c, p) || R_FAILED(svcQueryMemory(&mi, &pi, p)) ||
            mi.addr + mi.size <= p) {
            return false;
        }
        uint64_t next = mi.addr + mi.size;
        for (uint64_t q = p; !(mi.perm & Perm_R) && q < next && q < a + n;
             q = (q & ~(ch - 1)) + ch) {
            if (o2n_commit_mapped(c, q)) {
                return false;
            }
        }
        p = next;
    }
    return true;
}

/* The BNSH file holding the control section at ctl: its start and size,
   NULL if none (see above). *hdr: the header found, valid or not. */
static const uint8_t *prekey_file(const O2nCommit *c, uint64_t ctl, uint64_t *fsz,
                                  uint64_t *hdr)
{
    uint64_t rlo = 0, rhi = 0;
    bool rok = false;
    for (uint64_t b = ctl & ~0xfffull; ctl - b <= PREKEY_BACK && o2n_commit_inside(c, b);
         b -= 0x1000) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)b;
        if (!o2n_commit_mapped(c, b)) {
            continue;
        }
        if (b < rlo || b >= rhi) {
            MemoryInfo mi;
            u32 pi;
            if (R_FAILED(svcQueryMemory(&mi, &pi, b))) {
                return NULL;
            }
            rlo = mi.addr;
            rhi = mi.addr + mi.size;
            rok = mi.perm & Perm_R;
        }
        if (rok && !memcmp(p, "BNSH\0\0\0\0", 8) && !memcmp(p + 0x60, "grsc", 4)) {
            *hdr = b;
            *fsz = rd32(p + 0x1c);
            return *fsz > ctl + 0x48 - b && *fsz < (1ull << 31) && prekey_readable(c, b, *fsz)
                       ? p
                       : NULL;
        }
    }
    return NULL;
}

static void code_pool_prekey(uint64_t cpu, const uint8_t *ctl)
{
    NvnPoolHost *h = NULL;
    uint32_t slot = 0;
    for (uint32_t i = 0, ptop = nvn_pools_top(); i < ptop && !h; i++) {
        NvnPoolHost *p = &g_nvn.pools[i];
        uint64_t lo = (uint64_t)(uintptr_t)p->cpu;
        if (p->used && lo && (p->flags & NVN_POOL_SHADER_CODE) &&
            __atomic_load_n(&p->state, __ATOMIC_ACQUIRE) == 1 && cpu - lo < p->size) {
            h = p;
            slot = i + 1;
        }
    }
    if (!h || __atomic_exchange_n(&h->prekeyed, 1, __ATOMIC_ACQ_REL)) {
        return;
    }
    const O2nCommit *c = &g_o2n_commit;
    uint64_t cta = (uint64_t)(uintptr_t)ctl, hdr = 0;
    uint64_t lo = (uint64_t)(uintptr_t)h->cpu, fsz = 0;
    const uint8_t *f = prekey_file(c, cta, &fsz, &hdr);
    uint64_t fa = (uint64_t)(uintptr_t)f;
    uint32_t nvar = f ? rd32(f + 0x7c) : 0;
    uint64_t pvar = f ? bn_off(fa, fsz, rd64(f + 0x80)) : 0;
    const char *why = !hdr  ? "no BNSH header before its first shader's control section"
                      : !f ? "the BNSH header before its first shader's control section does "
                             "not cover it"
                           : NULL;
    if (f && (nvar > (1u << 20) || !bn_in(pvar, 0x40ull * nvar, fsz))) {
        why = "its BNSH file's variation table is not valid";
        f = NULL;
    }
    /* Two passes: the stage record of this shader (nothing is given back
       without it), then the keys, handed over in batches (no heap on game
       threads). A code pointer in the pool is the code (the file's code
       section placed there, in place or not); one into the file is a copy,
       found in the pool where this shader's code lies (delta) and keyed only
       where the pool holds the same bytes. */
    NvnPrekey v[64];
    uint32_t n = 0, keyed = 0, skipped = 0, recs = 0;
    uint64_t gave = 0, delta = 0;
    bool mine = false;
    for (int pass = 0; f && pass < 2 && (pass == 0 || mine); pass++) {
        for (uint32_t i = 0; i < nvar; i++) {
            uint64_t prog = bn_off(fa, fsz, rd64(f + pvar + 0x40ull * i + 0x10));
            for (uint32_t st = 0; prog && bn_in(prog, 0x38, fsz) && st < 6; st++) {
                uint64_t sc = bn_off(fa, fsz, rd64(f + prog + 8 + 8 * st));
                if (!sc || !bn_in(sc, 0x20, fsz)) {
                    continue;
                }
                uint64_t pctl = bn_off(fa, fsz, rd64(f + sc + 8)), raw = rd64(f + sc + 0x10);
                uint64_t co = bn_off(fa, fsz, raw);
                uint64_t ca = raw - lo < h->size ? raw : co != ~0ull ? fa + co : 0;
                uint32_t ncode = rd32(f + sc + 0x18);
                bool in_file = ca && bn_in(ca - fa, ncode, fsz);
                const uint8_t *sctl = f + pctl;
                if (!bn_in(pctl, 0x48, fsz) || !ncode || !ca ||
                    !(in_file || bn_in(ca - lo, ncode, h->size)) ||
                    rd32(sctl) != 0x98761234u || rd32(sctl + 4) != 0xc9 ||
                    rd32(sctl + 0x44) != ncode) {
                    skipped += pass;
                    continue;
                }
                if (pass == 0) {
                    recs++;
                    if (sctl == ctl && !mine) {
                        mine = true;
                        delta = cpu - ca;
                    }
                    continue;
                }
                uint64_t scpu = ca + delta;
                const uint8_t *code = (const uint8_t *)(uintptr_t)scpu;
                if (!bn_in(scpu - lo, ncode, h->size) || (delta && !in_file)) {
                    skipped++;
                    continue;
                }
                uint8_t head[0x48];
                uint64_t hh, same, k, data = h->gpu + (scpu - lo);
                ctl_hashes(sctl, head, &hh, &same);
                if (shader_cache(data, ncode, hh, &k, 0, 0, 0, NULL)) {
                    continue; /* keyed already (by the game, or another stage record) */
                }
                if (o2n_nvn_code_gone(scpu, ncode)) {
                    /* A variant of a shader keyed and given back (shader_key). */
                    if (!shader_cache_by_cpu(scpu, ncode, same, &k)) {
                        skipped++;
                        continue;
                    }
                } else if (delta && o2n_memcmp(code, (const void *)(uintptr_t)ca, ncode)) {
                    skipped++; /* not the file's code: left alone */
                    continue;
                } else {
                    k = code_key(head, hh, code, ncode, rd32(sctl + 0x40));
                }
                if (!shader_cache(data, ncode, hh, &k, 2, scpu, same, NULL)) {
                    skipped++; /* the table is full: its code stays */
                    continue;
                }
                uint32_t c1a = rd32(sctl + 0x40);
                v[n++] = (NvnPrekey){scpu, ncode, c1a < ncode ? c1a : ncode, k};
                keyed++;
                if (n == sizeof(v) / sizeof(v[0])) {
                    NvnCall call = {.op = NC_SHADER_POOL, .a = {n, slot}, .p = {v}};
                    rpc(&call);
                    gave += call.a[2];
                    n = 0;
                }
            }
        }
    }
    if (n) {
        NvnCall call = {.op = NC_SHADER_POOL, .a = {n, slot}, .p = {v}};
        rpc(&call);
        gave += call.a[2];
    }
    uint32_t told = mine ? __atomic_fetch_add(&g_prekey_pools, 1, __ATOMIC_RELAXED)
                         : __atomic_fetch_add(&g_prekey_missed, 1, __ATOMIC_RELAXED);
    if (told < 8 || (told & (told - 1)) == 0) {
        if (mine) {
            O2N_INFO("NVN: shader code pool %u (%lu KiB): %u shaders of its BNSH file (%s) "
                     "keyed ahead (%u not), %lu KiB of code given back (%u pools so far)",
                     slot, (unsigned long)(h->size >> 10), keyed,
                     delta ? "a copy of its code" : "its code section", skipped,
                     (unsigned long)(gave >> 10), told + 1);
        } else {
            /* Where things were, for the next try: the control section,
               the header and the pool. */
            O2N_INFO("NVN: shader code pool %u (%lu KiB at 0x%lx): %s (control section at "
                     "0x%lx, %s lazy memory; header at 0x%lx; %u stage records; %u pools so "
                     "far); its code is given back only as shaders are set",
                     slot, (unsigned long)(h->size >> 10), (unsigned long)lo,
                     why ? why : "no stage record of its BNSH file names its first shader",
                     (unsigned long)cta, o2n_commit_inside(c, cta) ? "in" : "outside",
                     (unsigned long)hdr, recs, told + 1);
        }
    }
}

/* The shader key: SHA-256 of the control section's first 0x48 bytes (bytes
   0x30..0x33 as zero) and the code area (its length at control +0x44).
   *c1, *c1n: the CPU address and size of the shader's own constants (the
   c1 segment, code area offsets at control +0x40..+0x44), 0 if none. */
static bool shader_key(const NvnShaderData *sd, uint64_t *key, uint64_t *c1, uint32_t *c1n)
{
    *c1 = 0;
    *c1n = 0;
    const uint8_t *ctl = sd->control;
    if (!ctl) {
        return false;
    }
    uint32_t magic, ver, ncode;
    o2n_memcpy(&magic, ctl, 4);
    o2n_memcpy(&ver, ctl + 4, 4);
    o2n_memcpy(&ncode, ctl + 0x44, 4);
    if (magic != 0x98761234u || ver != 0xc9) {
        ONCE("NVN: a shader control section is not NVN2's (magic 0x%x, version 0x%x)", magic,
             ver);
        return false;
    }
    const uint8_t *code = ncode && ncode < (1u << 24) ? o2n_nvn_gpu_to_cpu(sd->data, ncode) : 0;
    if (!code) {
        return false;
    }
    uint32_t c1a;
    o2n_memcpy(&c1a, ctl + 0x40, 4);
    c1a = c1a < ncode ? c1a : ncode;
    if (c1a < ncode) {
        *c1 = (uint64_t)(uintptr_t)(code + c1a);
        *c1n = ncode - c1a;
    }
    uint8_t head[0x48];
    uint64_t hh, same;
    ctl_hashes(ctl, head, &hh, &same);
    bool pre = false;
    if (shader_cache(sd->data, ncode, hh, key, 0, 0, 0, &pre)) {
        if (pre) {
            /* Keyed ahead (code_pool_prekey), set for the first time: the
               prefetch NC_SHADER_SEEN would have asked for (constants kept
               already, code given back already). */
            NvnCall c = {.op = NC_SHADER_SEEN, .a = {0, 0, 0, *key, 0}};
            rpc(&c);
        }
        return true;
    }
    uint64_t cpu = (uint64_t)(uintptr_t)code;
    if (o2n_nvn_code_gone(cpu, ncode)) {
        /* Keyed before and given back since (shader_seen), now under another
           GPU address: its entry kept the CPU address. */
        if (shader_cache_by_cpu(cpu, ncode, same, key)) {
            (void)shader_cache(sd->data, ncode, hh, key, 1, cpu, same, NULL);
            return true;
        }
        static uint32_t gone_logged;
        if (__atomic_fetch_add(&gone_logged, 1, __ATOMIC_RELAXED) < 8) {
            O2N_ERR("NVN: shader code at 0x%lx (0x%x bytes) was given back after it was keyed and "
                    "no key is kept for it: this shader is left unkeyed",
                    (unsigned long)cpu, ncode);
        }
        return false;
    }
    uint64_t k = code_key(head, hh, code, ncode, c1a);
    *key = k;
    bool may_go = o2n_nvn_may_drop(cpu);
    if (shader_cache(sd->data, ncode, hh, key, 1, may_go ? cpu : 0, same, NULL)) {
        /* The service thread keeps the shader's own constants (the code
           pages may be given back after this) and gives back the code if
           its entry kept the CPU address (a[4]). */
        NvnCall c = {.op = NC_SHADER_SEEN,
                     .a = {(uint64_t)(uintptr_t)code, ncode, c1a, k, may_go}};
        rpc(&c);
        if (may_go) {
            code_pool_prekey(cpu, ctl);
        }
    }
    return true;
}

static void free_prog(NvnProg *p)
{
    if (p->slot) {
        NvnCall c = {.op = NC_PROG_FREE, .a = {p->slot, 0}};
        rpc(&c);
        p->slot = 0;
    }
}

static bool nvnProgramSetShaders(NvnProg *p, int n, const NvnShaderData *sd)
{
    FIRST("nvnProgramSetShaders");
    if (n < 0 || n > NVN_STAGES) {
        O2N_ERR("NVN: nvnProgramSetShaders with %d stages", n);
        return false;
    }
    free_prog(p);
    uint32_t slot = take_prog_slot();
    if (!slot) {
        ONCE("NVN: program table full");
        return false;
    }
    NvnProgHost *h = nvn_prog_host(slot);
    h->n = (uint32_t)n;
    for (int i = 0; i < n; i++) {
        h->keyed[i] = shader_key(&sd[i], &h->key[i], &h->c1[i], &h->c1n[i]);
        if (!h->keyed[i]) {
            /* Its draws are skipped: the first 8 and every power of two
               after, with the code address (a made-up shader code pool
               address names its pool). */
            static uint32_t unkeyed;
            uint32_t k = __atomic_add_fetch(&unkeyed, 1, __ATOMIC_RELAXED);
            if (k <= 8 || (k & (k - 1)) == 0) {
                uint64_t a = sd[i].data;
                bool named = a - NVN_SHADER_POOL_LO < NVN_SHADER_POOL_HI - NVN_SHADER_POOL_LO;
                O2N_ERR("NVN: shader %d of program %u could not be keyed (%u so far): code "
                        "address 0x%lx (%s %lu), control %s; its draws are skipped",
                        i, slot, k, (unsigned long)a,
                        named ? "made up, shader code pool" : "not made up; pools in use",
                        named ? (unsigned long)((a - (1ull << 40)) >> 32)
                              : (unsigned long)nvn_pools_top(),
                        sd[i].control ? "given" : "missing");
            }
        }
    }
    __atomic_add_fetch(&g_nvn.programs, 1, __ATOMIC_RELAXED);
    p->magic = NVN_PROG_MAGIC;
    p->slot = slot;
    p->nstage = (uint32_t)n;
    if (g_nvn.programs <= 4) {
        O2N_INFO("NVN: program %u: %d stage(s), first key %016lx", slot, n,
                 n && h->keyed[0] ? (unsigned long)h->key[0] : 0ul);
    }
    return true;
}

static void nvnProgramFinalize(NvnProg *p)
{
    free_prog(p);
    p->magic = 0;
}

/* --- windows ------------------------------------------------------------------------------ */

static void nvnWindowBuilderSetDefaults(NvnWinBuilder *b)
{
    FIRST("nvnWindowBuilderSetDefaults");
    void *dev = b->dev; /* games set the device before the defaults */
    o2n_memset(b, 0, sizeof(*b));
    b->dev = dev;
    b->interval = 1;
}

static void nvnWindowBuilderSetDevice(NvnWinBuilder *b, void *d)
{
    b->dev = d;
}

static void nvnWindowBuilderSetNativeWindow(NvnWinBuilder *b, void *w)
{
    b->native = w;
}

static void nvnWindowBuilderSetPresentInterval(NvnWinBuilder *b, int v)
{
    b->interval = v;
}

static void nvnWindowBuilderSetTextures(NvnWinBuilder *b, int n, const NvnTex *const *t)
{
    if (n > NVN_WINDOW_TEXTURES) {
        O2N_ERR("NVN: a window of %d textures; the first %d are used", n, NVN_WINDOW_TEXTURES);
        n = NVN_WINDOW_TEXTURES;
    }
    b->ntex = n;
    for (int i = 0; i < n; i++) {
        b->tex[i] = t[i];
    }
}

static bool nvnWindowInitialize(NvnWin *w, const NvnWinBuilder *b)
{
    FIRST("nvnWindowInitialize");
    o2n_memset(w, 0, sizeof(*w));
    ensure_device();
    uint32_t slot = take_slot(&g_nvn.wins[0].used, sizeof(NvnWinHost), NVN_MAX_WINDOWS);
    if (!slot) {
        O2N_ERR("NVN: more than %u windows", NVN_MAX_WINDOWS);
        return false;
    }
    NvnWinHost *h = &g_nvn.wins[slot - 1];
    h->ntex = b->ntex;
    h->next = 0;
    for (int i = 0; i < NVN_WINDOW_TEXTURES; i++) {
        __atomic_store_n(&h->present_seq[i], 0u, __ATOMIC_RELEASE);
    }
    o2n_memset(h->crop, 0, sizeof(h->crop)); /* none set: the whole texture */
    h->interval = b->interval;
    for (int i = 0; i < b->ntex; i++) {
        h->tex[i] = b->tex[i] && b->tex[i]->magic == NVN_TEX_MAGIC ? b->tex[i]->slot : 0;
    }
    NvnCall c = {.op = NC_WIN_INIT, .a = {slot}, .p = {b->native}};
    if (rpc(&c) != 0) {
        h->used = 0;
        return false;
    }
    w->magic = NVN_WIN_MAGIC;
    w->slot = slot;
    w->ntex = b->ntex;
    w->interval = b->interval;
    w->native = b->native;
    w->nactive = b->nactive > 0 && b->nactive <= b->ntex ? b->nactive : b->ntex;
    return true;
}

static void nvnWindowFinalize(NvnWin *w)
{
    FIRST("nvnWindowFinalize");
    if (w->magic != NVN_WIN_MAGIC) {
        return;
    }
    NvnCall c = {.op = NC_WIN_FINI, .a = {w->slot}};
    rpc(&c);
    w->magic = 0;
}

/* gpu_present_wait = game: the present whose run frees texture i of window
   h for the game, or 0 when it is free now. The console's window gives a
   texture back once the display shows the frame after it; here that is the
   run of the present after the texture's last present (a present runs once
   the display has a swapchain image free, so a game ahead of the display
   waits for it, and one the GPU holds back does not). At least the present
   the next one would wait for in present_room, so the game waits here and
   not inside its frame. With display, the present queued last: the game
   goes on with its next frame once this one is on its way to the display,
   not one frame earlier; but not after a present that should get frames
   made (o2n_fg_makes), whose pictures take images too. Only presents
   already queued count, so the wait always ends. *need: the present that
   copies the texture last, or the one returned (NvnPostEntry.need). */
static uint32_t acquire_wait_at(const NvnWinHost *h, int i, uint32_t *need)
{
    NvnPost *p = &g_nvn_post;
    *need = 0;
    if (!g_nvn_present_game || i < 0 || i >= NVN_WINDOW_TEXTURES ||
        !__atomic_load_n(&p->on, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    uint32_t posted = __atomic_load_n(&p->presents_posted, __ATOMIC_ACQUIRE);
    const bool disp = __atomic_load_n(&g_nvn_present_display, __ATOMIC_RELAXED) &&
                      !__atomic_load_n(&p->presents_made, __ATOMIC_RELAXED);
    uint32_t at = disp ? posted : posted - (NVN_POST_PRESENTS_AHEAD - 1u);
    uint32_t last = __atomic_load_n(&h->present_seq[i], __ATOMIC_ACQUIRE);
    if (last && (int32_t)(last + 1u - at) > 0) {
        at = last + 1u;
    }
    if ((int32_t)(at - posted) > 0) {
        at = posted;
    }
    uint32_t run = __atomic_load_n(&p->presents_run, __ATOMIC_ACQUIRE);
    *need = disp ? last : at;
    return (int32_t)(run - at) >= 0 && !release_waits(at) ? 0 : at;
}

/* The game's window textures are free at once: the replay copies a presented
   texture to the swapchain in queue order, before later commands can write
   it. The sync is marked signalled; with gpu_present_wait = game or display,
   signalled once the present that frees the texture has run (acquire_wait_at):
   the game waits for the display where it would on the console (a game may pick
   its frame rate by its time between those waits). A present may then wait for a
   swapchain image while later work runs (nvn_dk.c, pending presents); queue
   and command buffer waits on the sync wait for that present (NC_QUEUE_WAIT,
   nvnCommandBufferWaitSync). */
static int nvnWindowAcquireTexture(NvnWin *w, NvnSync *s, int *idx)
{
    if (w->magic != NVN_WIN_MAGIC || !idx) {
        return NVN_WINDOW_ACQUIRE_ERROR;
    }
    NvnWinHost *h = &g_nvn.wins[w->slot - 1];
    /* The first nactive textures rotate (nvnWindowSetNumActiveTextures). */
    int n = w->nactive > 0 && w->nactive < h->ntex ? w->nactive : h->ntex;
    int i = h->next < n ? h->next : 0;
    h->next = n ? (i + 1) % n : 0;
    *idx = i;
    uint32_t ss = sync_slot(s);
    ft_ev(FT_ACQUIRE, ss, 0);
    if (ss) {
        NvnSyncHost *sh = &g_nvn.syncs[ss - 1];
        uint32_t need, at = acquire_wait_at(h, i, &need);
        if (at) {
            __atomic_store_n(&sh->present_at, at, __ATOMIC_RELAXED);
            __atomic_store_n(&sh->state, 3, __ATOMIC_RELEASE);
            __atomic_store_n(&g_acq_need, need, __ATOMIC_RELEASE);
            __atomic_store_n(&g_acq_tls, tls_self(), __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&sh->state, 2, __ATOMIC_RELEASE);
        }
    }
    return NVN_WINDOW_ACQUIRE_SUCCESS;
}

static int nvnWindowGetPresentInterval(const NvnWin *w)
{
    return w->interval;
}

static void nvnWindowSetPresentInterval(NvnWin *w, int v)
{
    if (v != w->interval && w->interval > 0) {
        /* The frames before a change (NvnFeedStat's frame figures), newest
           first: the one that just ended, then those counted. */
        static uint32_t told;
        if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 48) {
            char line[160];
            size_t len = 0;
            line[0] = 0;
            const uint32_t n = g_fr.n < FR_LAST ? g_fr.n : FR_LAST;
            const bool ended = !g_fr.window && g_fr.was;
            for (uint32_t i = 0; i < n + ended && i < FR_LAST && len < sizeof(line); i++) {
                const uint64_t *l = g_fr.last[(g_fr.n - 1u - i + ended) % FR_LAST];
                const uint64_t a = (ended && !i ? g_fr.cpu : l[0]) / 100000u;
                const uint64_t b = (ended && !i ? g_fr.gpu : l[1]) / 100000u;
                len += (size_t)o2n_snprintf(line + len, sizeof(line) - len, " %lu.%lu/%lu.%lu",
                                            (unsigned long)(a / 10), (unsigned long)(a % 10),
                                            (unsigned long)(b / 10), (unsigned long)(b % 10));
            }
            O2N_INFO("NVN: the game set its present interval to %d (was %d); its last frames, "
                     "newest first, ms of its CPU part / to the GPU's end:%s",
                     v, w->interval, line[0] ? line : " none");
        }
    }
    w->interval = v;
    if (w->magic == NVN_WIN_MAGIC) {
        g_nvn.wins[w->slot - 1].interval = v;
    }
}

static void nvnWindowSetCrop(NvnWin *w, int x, int y, int ww, int hh)
{
    /* The first few, with the caller: where a title's picture size comes
       from (a render size patch starts there). */
    static uint32_t told;
    if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 4) {
        O2N_INFO("NVN: nvnWindowSetCrop(%d, %d, %dx%d) called from 0x%lx", x, y, ww, hh,
                 (unsigned long)(uintptr_t)__builtin_return_address(0));
    }
    w->crop[0] = x;
    w->crop[1] = y;
    w->crop[2] = ww;
    w->crop[3] = hh;
    if (w->magic == NVN_WIN_MAGIC) {
        NvnWinHost *h = &g_nvn.wins[w->slot - 1];
        h->crop[0] = x;
        h->crop[1] = y;
        h->crop[2] = ww;
        h->crop[3] = hh;
    }
}

/* --- the present gate (o2n/pgate.h) ----------------------------------------
 *
 * The game's present_gate instruction runs once at each frame's start on the
 * thread that presents. o2n_nvn_present_gate picks whether that frame is
 * shown, from k (frames per shown frame), which the service thread sets from
 * the shown frames' timing (nvn_dk.c). Submits that thread makes during a
 * frame that is not shown carry NVN_SUBMIT_UNSHOWN: their replay leaves out
 * the drawing (nvn_dk.c unshown_drops). */
uint32_t g_pg_k = 1;          /* frames per shown frame (service thread writes) */
uint32_t g_pg_kmax = O2N_PGATE_KMAX; /* the most the game's skip mode takes (boot) */
static bool g_pg_on;          /* game.ini has a present gate (boot) */
static uint32_t g_pg_seen;    /* a gated frame began since the last present */
static uint64_t g_pg_thread;  /* the gate's thread (its TLS pointer); 0: no frame yet */
static uint32_t g_pg_skip;    /* the gate's thread is in a frame that is not shown */
static uint32_t g_pg_group;   /* frames the next present ends */
static uint64_t g_pg_show_t0; /* the gate's thread's CPU ticks when its shown frame began; 0: none */
static O2nPgateFrames g_pg_frames; /* the gate's thread */
uint64_t g_pg_keep[O2N_PGATE_KEEP_MAX]; /* present_gate_keep (boot) */
uint32_t g_pg_nkeep;

static uint64_t tls_self(void)
{
    uint64_t t;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(t));
    return t;
}

void o2n_nvn_pgate_setup(uint32_t fps_limit, uint32_t k_max, const uint64_t *keep, uint32_t n)
{
    g_pg_on = true;
    g_pg_nkeep = n < O2N_PGATE_KEEP_MAX ? n : O2N_PGATE_KEEP_MAX;
    for (uint32_t i = 0; i < g_pg_nkeep; i++) {
        g_pg_keep[i] = keep[i];
    }
    g_pg_kmax = o2n_pgate_k_max(k_max);
    __atomic_store_n(&g_pg_k, o2n_pgate_k_min(fps_limit, g_pg_kmax), __ATOMIC_RELEASE);
}

bool nvn_pgate_on(void)
{
    return g_pg_on;
}

void nvn_pgate_cycle(uint64_t *waited, uint64_t *forced)
{
    *waited = __atomic_load_n(&g_pg_frames.waited, __ATOMIC_RELAXED);
    *forced = __atomic_load_n(&g_pg_frames.forced, __ATOMIC_RELAXED);
}

uint32_t nvn_pgate_group(void)
{
    /* Taken once: a present with no gated frame since the last one (a
       loading screen, a menu that does not run the gate) ends no group. */
    return g_pg_on ? __atomic_exchange_n(&g_pg_group, 0u, __ATOMIC_ACQ_REL) : 0;
}

static bool steps_shows_next(void);

void o2n_nvn_present_gate(uint64_t *reg)
{
    uint64_t me = tls_self();
    uint64_t was = __atomic_load_n(&g_pg_thread, __ATOMIC_ACQUIRE);
    if (was != me) {
        __atomic_store_n(&g_pg_thread, me, __ATOMIC_RELEASE);
        static uint32_t lines;
        if (lines++ < 4) {
            O2N_INFO("NVN: present gate: frame %lu begins on %s thread (k %u)",
                     (unsigned long)g_pg_frames.frames + 1, was ? "another" : "its",
                     __atomic_load_n(&g_pg_k, __ATOMIC_RELAXED));
        }
    }
    /* The register holds the game's own choice (o2n/pgate.h). */
    bool show;
    const bool steps = steps_shows_next();
    if (steps) {
        /* The frame before took several steps (frame steps). Such frames are
           all shown, so this one is, whatever k, and it ends no group: it is
           the next frame of several steps, or (the game left its play) a
           shown frame of one step, which the fps limit's wait paces. */
        o2n_pgate_restart(&g_pg_frames);
        show = true;
    } else {
        __atomic_store_n(&g_pg_seen, 1u, __ATOMIC_RELEASE);
        show = o2n_pgate_frame(&g_pg_frames, __atomic_load_n(&g_pg_k, __ATOMIC_ACQUIRE),
                               (*reg & 0xFFu) != 0);
        if (show) {
            __atomic_store_n(&g_pg_group, g_pg_frames.last_group, __ATOMIC_RELEASE);
        }
    }
    *reg = (*reg & ~0xFFull) | (show ? 1u : 0u);
    if (show) {
        /* The shown frame's own CPU time runs from here to its present
           (gfx.h present_show_cpu). */
        uint64_t t = 0;
        g_pg_show_t0 = R_SUCCEEDED(svcGetInfo(&t, InfoType_ThreadTickCount, CUR_THREAD_HANDLE,
                                              UINT64_MAX))
                           ? t
                           : 0;
    }
    __atomic_store_n(&g_pg_skip, show ? 0u : 1u, __ATOMIC_RELEASE);
    ft_gate(show, steps);
}

/* --- frame steps (o2n/pgate.h) -----------------------------------------------
 *
 * The game's frame_steps instruction runs once at the start of each frame in
 * which the profile's code runs the game's step several times, on the
 * thread that presents. o2n_nvn_frame_steps gives the steps, from the time
 * since the frame before began. The present that ends such a frame is held
 * for the refreshes fps_limit asks for and gets no fps_limit sleep
 * (nvnQueuePresentTexture).
 *
 * Beside a present gate (a game may have the gate in its menus and steps
 * in play), the gate shows the frame that begins after a frame of several
 * steps (o2n_nvn_present_gate), so every such frame is shown. A frame the
 * gate began as not shown stays the gate's: its submits so far were left
 * out, so the game must not show it. The hook gives 0 for it, the profile's
 * code runs one step, and the gate is asked again.
 *
 * The time counts only from one such frame to the next: after a frame the
 * profile's code called one of one step (O2N_STEPS_ASK_ONE), or when the
 * game presented more than once since the hook's last hit, frames of
 * another kind lay between (the gate's, a menu's), each with its own step,
 * and the frame starts again at the least. */
static bool g_fs_on;        /* game.ini has a frame_steps line (boot) */
static O2nSteps g_fs;       /* the hook's thread; the frame pacing report reads its counts */
static uint64_t g_fs_last;  /* the system tick at the last such frame's start; 0: none yet */
static uint32_t g_fs_frame; /* the steps of the frame the next present ends; 0: not such a frame */
static uint32_t g_fs_cur;   /* the steps of the frame in progress; 0: not such a frame */
static uint32_t g_fs_next;  /* the present gate shows the frame that begins next */
static uint32_t g_fs_presents; /* presents since the hook's last hit */

/* Frames of one step by where the profile's code says they come from (the
   low half of O2N_STEPS_ASK_ONE, such as the frame tick's caller, an
   offset in nro0; 0: not said), and frames that could take several steps
   but the gate began as not shown. The hook's thread adds; the frame pacing
   report takes the counts. A place first seen when every slot is taken
   counts as other. */
#define FS_WHERE 16u
static uint32_t g_fs_where[FS_WHERE], g_fs_where_n[FS_WHERE];
static uint32_t g_fs_where_none, g_fs_where_other, g_fs_skipped;

static void steps_where_note(uint32_t where)
{
    if (!where) {
        __atomic_fetch_add(&g_fs_where_none, 1u, __ATOMIC_RELAXED);
        return;
    }
    for (uint32_t i = 0; i < FS_WHERE; i++) {
        uint32_t w = __atomic_load_n(&g_fs_where[i], __ATOMIC_ACQUIRE);
        if (!w) { /* only this thread fills a slot */
            __atomic_store_n(&g_fs_where[i], where, __ATOMIC_RELEASE);
            w = where;
        }
        if (w == where) {
            __atomic_fetch_add(&g_fs_where_n[i], 1u, __ATOMIC_RELAXED);
            return;
        }
    }
    __atomic_fetch_add(&g_fs_where_other, 1u, __ATOMIC_RELAXED);
}

uint32_t nvn_steps_where_take(uint32_t *where, uint32_t *n, uint32_t max, uint32_t *none,
                              uint32_t *other, uint32_t *skipped)
{
    uint32_t got = 0;
    for (uint32_t i = 0; i < FS_WHERE; i++) {
        uint32_t w = __atomic_load_n(&g_fs_where[i], __ATOMIC_ACQUIRE);
        uint32_t c = w ? __atomic_exchange_n(&g_fs_where_n[i], 0u, __ATOMIC_RELAXED) : 0;
        if (c && got < max) {
            where[got] = w;
            n[got++] = c;
        }
    }
    *none = __atomic_exchange_n(&g_fs_where_none, 0u, __ATOMIC_RELAXED);
    *other = __atomic_exchange_n(&g_fs_where_other, 0u, __ATOMIC_RELAXED);
    *skipped = __atomic_exchange_n(&g_fs_skipped, 0u, __ATOMIC_RELAXED);
    return got;
}

/* The present gate's side: true once after each frame of several steps. */
static bool steps_shows_next(void)
{
    return g_fs_on && __atomic_exchange_n(&g_fs_next, 0u, __ATOMIC_ACQ_REL) != 0;
}

void o2n_nvn_frame_steps_setup(uint32_t fps_limit, uint32_t k_max)
{
    o2n_steps_init(&g_fs, fps_limit, k_max);
    g_fs_on = true;
}

void o2n_nvn_frame_steps(uint64_t *reg)
{
    const uint64_t ask = *reg >> 32;
    if (ask == O2N_STEPS_ASK_NOW) { /* any thread */
        *reg = __atomic_load_n(&g_fs_cur, __ATOMIC_ACQUIRE);
        return;
    }
    if (!g_fs_on) {
        *reg = 1;
        return;
    }
    uint32_t presents = __atomic_exchange_n(&g_fs_presents, 0u, __ATOMIC_ACQ_REL);
    if (ask == O2N_STEPS_ASK_ONE || __atomic_load_n(&g_pg_skip, __ATOMIC_ACQUIRE)) {
        if (ask == O2N_STEPS_ASK_ONE) {
            steps_where_note((uint32_t)*reg);
        } else {
            __atomic_fetch_add(&g_fs_skipped, 1u, __ATOMIC_RELAXED);
        }
        *reg = 0;
        __atomic_store_n(&g_fs_cur, 0u, __ATOMIC_RELEASE);
        g_fs_last = 0; /* the next frame of several steps starts at the least */
        return;
    }
    uint64_t now = armGetSystemTick();
    uint64_t took_us = 0;
    if (g_fs_last && presents <= 1) {
        took_us = armTicksToNs(now - g_fs_last) / 1000u;
        took_us = took_us ? took_us : 1; /* 0 means the first frame */
    }
    g_fs_last = now ? now : 1;
    uint32_t k = o2n_steps_next(&g_fs, took_us);
    ft_ev(FT_STEPS, k, took_us < UINT32_MAX ? (uint32_t)took_us : UINT32_MAX);
    *reg = k;
    __atomic_store_n(&g_fs_frame, k, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fs_cur, k, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fs_next, 1u, __ATOMIC_RELEASE);
    /* Held by the present interval: no fps_limit sleep (present_limit). */
    __atomic_store_n(&g_pg_seen, 1u, __ATOMIC_RELEASE);
}

bool nvn_steps_on(void)
{
    return g_fs_on;
}

void nvn_steps_counts(uint64_t by_k[O2N_PGATE_KMAX + 1], uint64_t *gaps, uint32_t *k_min,
                      uint32_t *k_max)
{
    for (uint32_t i = 0; i <= O2N_PGATE_KMAX; i++) {
        by_k[i] = __atomic_load_n(&g_fs.by_k[i], __ATOMIC_RELAXED);
    }
    *gaps = __atomic_load_n(&g_fs.gaps, __ATOMIC_RELAXED);
    *k_min = g_fs.k_min;
    *k_max = g_fs.k_max;
}

/* The steps of the frame this present ends (0: not a frame of several
   steps). Taken once, as the gate's group is. */
static uint32_t steps_take(void)
{
    return g_fs_on ? __atomic_exchange_n(&g_fs_frame, 0u, __ATOMIC_ACQ_REL) : 0;
}

/* --- the scene GPU time (game.ini scene_gpu_time) ----------------------------
 *
 * The game's dynamic-resolution controller reads a frame's GPU time from a
 * register; with dynamic resolution the hook gives it the runtime's own
 * figure, which the service thread sets for each shown frame it timed
 * (nvn_dk.c sgt_note): with the present gate the game's timestamps of a
 * frame that is not shown hold only its copies and compute, and the
 * controller would see a heavy and a light frame by turns.
 *
 * The figure comes some presents late (the frame pacing reads a frame's
 * timestamps FP_LAG presents on). A controller that acts after a few frames
 * over its budget would act again on the same old frames, down to its floor.
 * With the line's hold, the hook keeps the controller's count as the line
 * describes it (over: one down, from 0 at most; under: one up; else 0) and,
 * when the count says the controller acts, gives the hold figure (inside the
 * controller's dead band) until the frames presented after that are timed.
 * A hold for under-budget frames waits for the first one for over-budget
 * frames: until the controller has made the scene smaller, it has nothing to
 * grow back to, and what it does at full size with spare time is its own.
 * One thread runs the controller (the game's frame thread). */
#define SGT_REFRESH_NS 16666667ull
uint64_t g_sgt_ns;    /* the figure (service thread writes; 0: none yet) */
uint64_t g_sgt_of;    /* the present it timed (service thread) */
uint64_t g_sgt_now;   /* presents so far: the next present's number (service thread) */
uint32_t g_sgt_fps;   /* the fps limit aimed for (boot; 0: off) */
uint32_t g_sgt_aim = 100; /* scene_aim (boot) */
uint64_t g_sgt_reads, g_sgt_holds[2]; /* hook hits that got a figure; holds (over, under) */
static uint64_t g_sgt_over, g_sgt_under, g_sgt_hold; /* boot: figures in ns, 0: no hold */
static uint32_t g_sgt_over_n, g_sgt_under_n;         /* boot */
static uint64_t g_sgt_hold_to;                       /* frame thread */
static O2nSgtCount g_sgt_count;                      /* frame thread */

void o2n_nvn_scene_gpu_time_setup(uint32_t fps_limit, uint32_t aim, const O2nSceneGpuHold *hold)
{
    g_sgt_aim = aim >= 50 && aim <= 100 ? aim : 100;
    if (hold && hold->over_n && hold->under_n) {
        g_sgt_over = SGT_REFRESH_NS * hold->over / 1000u;
        g_sgt_under = SGT_REFRESH_NS * hold->under / 1000u;
        g_sgt_hold = SGT_REFRESH_NS * hold->hold / 1000u;
        g_sgt_over_n = hold->over_n;
        g_sgt_under_n = hold->under_n;
    }
    __atomic_store_n(&g_sgt_fps, fps_limit, __ATOMIC_RELEASE);
}

void o2n_nvn_scene_gpu_time(uint64_t *reg)
{
    if (!__atomic_load_n(&g_sgt_fps, __ATOMIC_ACQUIRE)) {
        return;
    }
    uint64_t of = __atomic_load_n(&g_sgt_of, __ATOMIC_ACQUIRE);
    uint64_t ns = __atomic_load_n(&g_sgt_ns, __ATOMIC_ACQUIRE);
    if (!ns) {
        return;
    }
    __atomic_add_fetch(&g_sgt_reads, 1, __ATOMIC_RELAXED);
    if (!g_sgt_hold) {
        *reg = ns;
        return;
    }
    if (of < g_sgt_hold_to) {
        ns = g_sgt_hold;
    }
    *reg = ns;
    int side = o2n_sgt_step(&g_sgt_count, ns, g_sgt_over, g_sgt_under, g_sgt_over_n,
                            g_sgt_under_n);
    if (side < 0) {
        return;
    }
    /* Until a frame presented after the next present is timed: the frame
       now being made may still have the old size. */
    g_sgt_hold_to = __atomic_load_n(&g_sgt_now, __ATOMIC_ACQUIRE) + 1;
    __atomic_add_fetch(&g_sgt_holds[side], 1, __ATOMIC_RELAXED);
}

/* --- the live scene size (game.ini scene_size live.lo/live.hi) ---------------
 *
 * For a game without a resolution controller of its own, the runtime picks
 * the scene size (o2n/livesize.h) and the profile's code reads it from
 * g_live_word: the width in its low 32 bits, the height in the high, one
 * aligned 64-bit word, so a read never sees half of a change. It starts at
 * the render size; with dynamic resolution the presenting game thread moves
 * it at each present from the scene GPU time figure, which the service
 * thread sets for each shown frame it timed (nvn_dk.c sgt_note). A change
 * made at a present is for the frames made after it: the present of the
 * first of them comes after those posted and not yet run (at most
 * NVN_POST_PRESENTS_AHEAD) and this one, and figures of earlier presents
 * are of the old size. */
uint64_t g_live_word __attribute__((aligned(8)));
uint32_t g_live_on; /* dynamic: the controller moves the size (boot) */
uint64_t g_live_moves[2]; /* steps down and up so far */
static O2nLiveSize g_live;

uint64_t o2n_nvn_live_addr(void)
{
    return (uint64_t)(uintptr_t)&g_live_word;
}

void o2n_nvn_live_setup(uint32_t rw, uint32_t rh, uint32_t fw, uint32_t fh, uint32_t sw,
                        uint32_t sh, bool dynamic)
{
    o2n_live_init(&g_live, rw, rh, dynamic ? fw : rw, dynamic ? fh : rh, sw, sh);
    __atomic_store_n(&g_live_word, o2n_live_size(&g_live), __ATOMIC_RELEASE);
    __atomic_store_n(&g_live_on, g_live.steps ? 1u : 0u, __ATOMIC_RELEASE);
}

/* The presenting game thread, at each present. */
static void live_step(void)
{
    if (!__atomic_load_n(&g_live_on, __ATOMIC_ACQUIRE)) {
        return;
    }
    uint64_t of = __atomic_load_n(&g_sgt_of, __ATOMIC_ACQUIRE);
    uint64_t ns = __atomic_load_n(&g_sgt_ns, __ATOMIC_ACQUIRE);
    uint64_t now = __atomic_load_n(&g_sgt_now, __ATOMIC_ACQUIRE);
    uint32_t at = g_live.at;
    if (!o2n_live_note(&g_live, ns, SGT_REFRESH_NS, of, now + NVN_POST_PRESENTS_AHEAD + 2u)) {
        return;
    }
    uint64_t sz = o2n_live_size(&g_live);
    __atomic_store_n(&g_live_word, sz, __ATOMIC_RELEASE);
    bool down = g_live.at > at;
    uint64_t n = __atomic_add_fetch(&g_live_moves[down ? 0 : 1], 1, __ATOMIC_RELAXED);
    if (n <= 8 || (n & (n - 1)) == 0) {
        O2N_INFO("NVN: live scene size: %ux%u (step %s %u: a frame read as %lu.%lu ms of a "
                 "60 Hz refresh)",
                 (unsigned)(sz & 0xFFFFFFFFu), (unsigned)(sz >> 32), down ? "down" : "up",
                 (unsigned)n, (unsigned long)(ns / 1000000), (unsigned long)(ns / 100000 % 10));
    }
}

/* The flags of a submit from this thread now. */
static uint64_t pgate_submit_flags(void)
{
    if (!g_pg_on || !__atomic_load_n(&g_pg_skip, __ATOMIC_ACQUIRE) ||
        tls_self() != __atomic_load_n(&g_pg_thread, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    return NVN_SUBMIT_UNSHOWN;
}

/* The frame this thread is in, for gpu_sync_ahead: 1 the present gate's
   thread in a frame that is shown (or before its first gated frame), 2 in
   one that is not shown, 0 another thread or no gate. */
static uint32_t pgate_frame(void)
{
    if (!g_pg_on || tls_self() != __atomic_load_n(&g_pg_thread, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    return __atomic_load_n(&g_pg_skip, __ATOMIC_ACQUIRE) ? 2 : 1;
}

/* --- frame trace (diagnostics) -----------------------------------------------------
 *
 * With diagnostics on: the game's queue and sync calls in order, with
 * their times, over three pairs of the present gate's frames, logged
 * FT_ROUNDS times in a run, and over six frames of several steps
 * (frame_steps), FT_SROUNDS times. In a game with neither, over
 * FT_PRESENTS frames from one present to another, FT_PROUNDS times, with
 * a letter for each calling thread. It shows where the game's sync waits
 * sit between its fences, its recordings and its submits, so what a wait
 * protects (gpu_sync_ahead answers some early). Recordings begun and
 * ended and mapped ranges flushed are counted between those calls. The
 * service thread adds when its replay of each submit ended and when each
 * present's swapchain image came, with how long each took: a present
 * that waits for an image holds back the submits queued behind it; and
 * when each queue got a fence or a wait. When the lists of the round ran
 * on the GPU comes some presents later (nvn_dk.c tl_present). */
typedef struct {
    uint64_t tick, tls;
    uint64_t first, last;       /* the counted calls before it: their first and last tick */
    uint32_t cnt[FT_COUNTED][2]; /* by kind: other threads, the gate's thread */
    uint32_t a, b, kind;
} FtEv;
#define FT_EVENTS 512u
#define FT_ROUNDS 4u
#define FT_SROUNDS 2u
#define FT_GATES 7u /* the gate calls of a round: three pairs of frames and the next */
/* The gate's frames a round begins after; the frames of several steps a
   round of theirs begins after. */
static const uint32_t k_ft_at[FT_ROUNDS] = {3000, 5000, 8000, 12000};
static const uint32_t k_ft_steps_at[FT_SROUNDS] = {1500, 4000};
#define FT_PROUNDS 5u
#define FT_PRESENTS 4u
/* The presents the rounds of a game without the gate begin at. */
static const uint32_t k_ft_presents_at[FT_PROUNDS] = {1800, 2700, 3600, 4500, 6000};
static FtEv g_ft_ev[FT_EVENTS];
static uint32_t g_ft_n, g_ft_on, g_ft_round, g_ft_gates;
static uint32_t g_ft_sround, g_ft_steps; /* rounds of frames of several steps; such frames */
static bool g_ft_kind_steps;             /* the round in progress is of such frames */
static bool g_ft_kind_presents;          /* ... is one of a game without the gate */
static uint32_t g_ft_begun;              /* rounds begun, of every kind */
static uint64_t g_ft_t0;                 /* when the last one did */
static uint32_t g_ft_cnt[FT_COUNTED][2];
static uint64_t g_ft_first, g_ft_last;

static void ft_count(uint32_t kind)
{
    if (!__atomic_load_n(&g_ft_on, __ATOMIC_ACQUIRE)) {
        return;
    }
    uint64_t t = armGetSystemTick();
    uint64_t none = 0;
    __atomic_compare_exchange_n(&g_ft_first, &none, t, false, __ATOMIC_ACQ_REL,
                                __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_ft_last, t, __ATOMIC_RELEASE);
    bool gate = tls_self() == __atomic_load_n(&g_pg_thread, __ATOMIC_ACQUIRE);
    __atomic_add_fetch(&g_ft_cnt[kind][gate], 1, __ATOMIC_RELAXED);
}

static void ft_ev(uint32_t kind, uint32_t a, uint32_t b)
{
    if (!__atomic_load_n(&g_ft_on, __ATOMIC_ACQUIRE)) {
        return;
    }
    uint32_t i = __atomic_fetch_add(&g_ft_n, 1, __ATOMIC_ACQ_REL);
    if (i >= FT_EVENTS) {
        return;
    }
    FtEv *e = &g_ft_ev[i];
    e->tick = armGetSystemTick();
    e->tls = tls_self();
    e->first = __atomic_exchange_n(&g_ft_first, 0, __ATOMIC_ACQ_REL);
    e->last = __atomic_load_n(&g_ft_last, __ATOMIC_ACQUIRE);
    for (uint32_t k = 0; k < FT_COUNTED; k++) {
        e->cnt[k][0] = __atomic_exchange_n(&g_ft_cnt[k][0], 0, __ATOMIC_ACQ_REL);
        e->cnt[k][1] = __atomic_exchange_n(&g_ft_cnt[k][1], 0, __ATOMIC_ACQ_REL);
    }
    e->a = a;
    e->b = b;
    e->kind = kind;
}

static void ft_print(void)
{
    uint32_t n = g_ft_n < FT_EVENTS ? g_ft_n : FT_EVENTS;
    if (!n) {
        return;
    }
    uint64_t gate = __atomic_load_n(&g_pg_thread, __ATOMIC_ACQUIRE);
    uint64_t t0 = g_ft_t0;
    O2N_INFO("frame trace %u: %u calls from %s %u on%s (times from its start; "
             "calls of other threads are marked)",
             g_ft_begun, n,
             g_ft_kind_presents ? "present"
             : g_ft_kind_steps  ? "the frame of several steps"
                                : "the gate's frame",
             g_ft_ev[0].b, n == FT_EVENTS ? "; the table was full" : "");
    /* Without the gate each game thread gets a letter, in the order of
       their first calls: the one that presents is A. */
    uint64_t tls[26];
    uint32_t ntls = 0;
    char letter[] = " (thread A)";
/* (A call counted on another thread can come just before the first one.) */
#define FT_US(t) ((unsigned long)((t) > t0 ? armTicksToNs((t) - t0) / 1000u : 0))
#define FT_MS(t) FT_US(t) / 1000u, FT_US(t) % 1000u
    static const char *const k_res[4] = {"already signalled", "signalled", "timed out",
                                         "failed"};
    for (uint32_t i = 0; i < n; i++) {
        const FtEv *e = &g_ft_ev[i];
        const uint32_t (*c)[2] = e->cnt;
        if (c[0][0] | c[0][1] | c[1][0] | c[1][1] | c[2][0] | c[2][1]) {
            O2N_INFO("frame trace:   +%lu.%03lu to +%lu.%03lu ms: recordings begun %u (%u on the "
                     "gate's thread), ended %u (%u); mapped ranges flushed %u (%u)",
                     FT_MS(e->first ? e->first : e->last), FT_MS(e->last),
                     c[FT_REC_BEGIN][0] + c[FT_REC_BEGIN][1], c[FT_REC_BEGIN][1],
                     c[FT_REC_END][0] + c[FT_REC_END][1], c[FT_REC_END][1],
                     c[FT_FLUSH][0] + c[FT_FLUSH][1], c[FT_FLUSH][1]);
        }
        const char *who = e->tls == gate ? "" : " (another thread)";
        if (g_ft_kind_presents && !(e->kind >= FT_SV_ACQUIRE && e->kind < FT_KINDS)) {
            uint32_t k = 0;
            while (k < ntls && tls[k] != e->tls) {
                k++;
            }
            if (k == ntls && ntls < O2N_ARRAY_SIZE(tls)) {
                tls[ntls++] = e->tls;
            }
            letter[sizeof(letter) - 3] = k < O2N_ARRAY_SIZE(tls) ? (char)('A' + k) : '?';
            who = letter;
        }
        switch (e->kind) {
        case FT_GATE:
            if (g_ft_kind_steps) {
                O2N_INFO("frame trace: +%lu.%03lu ms gate: frame %u of several steps begins%s",
                         FT_MS(e->tick), e->b, who);
            } else {
                O2N_INFO("frame trace: +%lu.%03lu ms gate: frame %u %s%s", FT_MS(e->tick), e->b,
                         e->a ? "is shown" : "is not shown", who);
            }
            break;
        case FT_STEPS:
            O2N_INFO("frame trace: +%lu.%03lu ms frame steps: %u step(s), %u.%03u ms after the "
                     "last such frame began%s",
                     FT_MS(e->tick), e->a, e->b / 1000u, e->b % 1000u, who);
            break;
        case FT_SV_ACQUIRE:
            O2N_INFO("frame trace: +%lu.%03lu ms service thread: a present's swapchain image "
                     "(%u) came after %u.%03u ms",
                     FT_MS(e->tick), e->b, e->a / 1000u, e->a % 1000u);
            break;
        case FT_SV_REPLAY:
            O2N_INFO("frame trace: +%lu.%03lu ms service thread: replay of a submit of %u "
                     "list(s) ended after %u.%03u ms",
                     FT_MS(e->tick), e->a, e->b / 1000u, e->b % 1000u);
            break;
        case FT_SV_CPU:
            O2N_INFO("frame trace: +%lu.%03lu ms service thread: that replay ran %u.%03u ms on "
                     "the CPU and waited %u.%03u ms for command memory",
                     FT_MS(e->tick), e->a / 1000u, e->a % 1000u, e->b / 1000u, e->b % 1000u);
            break;
        case FT_SV_GPU:
            O2N_INFO("frame trace: +%lu.%03lu ms service thread: that replay handed work to the "
                     "GPU %u time(s) in %u.%03u ms and made %u GPU block(s) in %u.%03u ms",
                     FT_MS(e->tick), e->a >> 24, (e->a & 0xFFFFFFu) / 1000u,
                     (e->a & 0xFFFFFFu) % 1000u, e->b >> 24, (e->b & 0xFFFFFFu) / 1000u,
                     (e->b & 0xFFFFFFu) % 1000u);
            break;
        case FT_SV_LOAD:
            O2N_INFO("frame trace: +%lu.%03lu ms service thread: that replay loaded %u "
                     "shader(s) in %u.%03u ms (%u.%03u ms of it reading the shader pack)",
                     FT_MS(e->tick), e->a >> 24, (e->a & 0xFFFFFFu) / 1000u,
                     (e->a & 0xFFFFFFu) % 1000u, e->b / 1000u, e->b % 1000u);
            break;
        case FT_SV_FRAME:
            O2N_INFO("frame trace: +%lu.%03lu ms service thread: the frame presented %u.%03u ms "
                     "before this kept the GPU busy %u.%03u ms",
                     FT_MS(e->tick), e->b / 1000u, e->b % 1000u, e->a / 1000u, e->a % 1000u);
            break;
        case FT_SV_FENCE:
            O2N_INFO("frame trace: +%lu.%03lu ms service thread: queue %u gets the fence of "
                     "sync %u",
                     FT_MS(e->tick), e->b, e->a);
            break;
        case FT_SV_QWAIT:
            O2N_INFO("frame trace: +%lu.%03lu ms service thread: queue %u gets a wait for sync %u",
                     FT_MS(e->tick), e->b, e->a);
            break;
        case FT_FENCE:
            O2N_INFO("frame trace: +%lu.%03lu ms fence for sync %u on queue %u%s%s",
                     FT_MS(e->tick), e->a, e->b >> 8, e->b & 1 ? " (in a shown frame)" : "", who);
            break;
        case FT_WAIT:
            O2N_INFO("frame trace: +%lu.%03lu ms wait for sync %u, up to %u ms: its last fence "
                     "came from a %s, %u of its fences queued and not run%s%s",
                     FT_MS(e->tick), e->a, e->b >> 16,
                     e->b & 2 ? "shown frame" : "frame not shown or another thread",
                     e->b >> 8 & 0xff, e->b & 1 ? "; a wait of a frame not shown" : "", who);
            break;
        case FT_WAITED:
            O2N_INFO("frame trace: +%lu.%03lu ms the wait ends: %s after %u.%03u ms%s",
                     FT_MS(e->tick), k_res[e->a & 3], e->b / 1000u, e->b % 1000u, who);
            break;
        case FT_QWAIT:
            O2N_INFO("frame trace: +%lu.%03lu ms queue %u waits for sync %u%s", FT_MS(e->tick),
                     e->b, e->a, who);
            break;
        case FT_SUBMIT:
            O2N_INFO("frame trace: +%lu.%03lu ms submit of %u list(s) on queue %u%s%s",
                     FT_MS(e->tick), e->a & 0xFFFFFFu, e->a >> 24,
                     e->b & NVN_SUBMIT_UNSHOWN ? ", frame not shown" : "", who);
            break;
        case FT_ACQUIRE:
            O2N_INFO("frame trace: +%lu.%03lu ms window texture acquired (sync %u)%s",
                     FT_MS(e->tick), e->a, who);
            break;
        case FT_PRESENT:
            O2N_INFO("frame trace: +%lu.%03lu ms present%s", FT_MS(e->tick), who);
            break;
        default:
            O2N_INFO("frame trace: +%lu.%03lu ms queue finish%s", FT_MS(e->tick), who);
            break;
        }
    }
#undef FT_MS
#undef FT_US
}

static void ft_begin(void)
{
    g_ft_n = 0;
    g_ft_gates = 0;
    g_ft_begun++;
    g_ft_t0 = armGetSystemTick();
    __atomic_store_n(&g_ft_on, 1u, __ATOMIC_RELEASE);
}

/* Each present of a game without the gate and without frames of several
   steps: begins and ends its rounds. */
static void ft_present(void)
{
    static uint32_t presents;
    if (!g_o2n_gfx.diagnostics || g_pg_on || g_fs_on) {
        return;
    }
    presents++;
    if (!g_ft_on) {
        if (g_ft_round >= FT_PROUNDS || presents < k_ft_presents_at[g_ft_round]) {
            return;
        }
        g_ft_kind_presents = true;
        o2n_sched_begin(presents);
        ft_begin();
        ft_ev(FT_PRESENT, 0, presents);
        return;
    }
    ft_ev(FT_PRESENT, 0, presents);
    if (++g_ft_gates < FT_PRESENTS) {
        return;
    }
    o2n_sched_end();
    __atomic_store_n(&g_ft_on, 0u, __ATOMIC_RELEASE);
    ft_print();
    g_ft_round++;
}

/* The gate's hook, each frame: begins a round at a frame that is not shown
   (so the pairs line up), or at a frame that follows one of several steps
   (steps: such frames are all shown), and ends it FT_GATES gate calls on. */
static void ft_gate(bool show, bool steps)
{
    if (!g_o2n_gfx.diagnostics) {
        return;
    }
    if (steps) {
        g_ft_steps++;
    }
    if (!g_ft_on) {
        const bool gate_round = g_ft_round < FT_ROUNDS && !show &&
                                g_pg_frames.frames >= k_ft_at[g_ft_round];
        const bool steps_round = g_ft_sround < FT_SROUNDS && steps &&
                                 g_ft_steps >= k_ft_steps_at[g_ft_sround];
        if (!gate_round && !steps_round) {
            return;
        }
        g_ft_kind_steps = !gate_round;
        ft_begin();
    }
    ft_ev(FT_GATE, show, g_ft_kind_steps ? g_ft_steps : (uint32_t)g_pg_frames.frames);
    if (++g_ft_gates < FT_GATES) {
        return;
    }
    __atomic_store_n(&g_ft_on, 0u, __ATOMIC_RELEASE);
    ft_print();
    if (g_ft_kind_steps) {
        g_ft_sround++;
    } else {
        g_ft_round++;
    }
}

void nvn_ft_service(uint32_t what, uint32_t a, uint32_t b)
{
    static const uint8_t kind[] = {
        [NVN_FT_SV_ACQUIRE] = FT_SV_ACQUIRE, [NVN_FT_SV_REPLAY] = FT_SV_REPLAY,
        [NVN_FT_SV_CPU] = FT_SV_CPU,         [NVN_FT_SV_GPU] = FT_SV_GPU,
        [NVN_FT_SV_LOAD] = FT_SV_LOAD,       [NVN_FT_SV_FRAME] = FT_SV_FRAME,
        [NVN_FT_SV_FENCE] = FT_SV_FENCE,     [NVN_FT_SV_QWAIT] = FT_SV_QWAIT,
    };
    if (what && what < sizeof(kind)) {
        ft_ev(kind[what], a, b);
    }
}

bool nvn_ft_active(void)
{
    return __atomic_load_n(&g_ft_on, __ATOMIC_ACQUIRE) != 0;
}

uint32_t nvn_ft_start(uint64_t *tick)
{
    *tick = g_ft_t0;
    return g_ft_begun;
}

/* The fps_limit setting: the presenting game thread waits for its slot in
   a fixed schedule before the present goes to the service thread, so the
   service thread, which every game thread shares, never waits for it. A
   present that ends gated frames needs no wait: the gate's k is the limit
   there (60 / fps_limit refreshes a shown frame, which the present
   interval holds: nvn_dk.c present_frame). The same for a present that ends
   a frame of several steps (frame_steps). Presents with no such frame since
   the last (loading screens, menus that do not run the gate) get the plain
   limit. With gpu_present_wait = game and a present interval that already
   holds the game to the limit or below (60 refreshes a second), the game
   waits for its window texture instead: a wait here would count in the
   game's own frame time, which a game may read to pick its frame rate. */
static void present_limit(int32_t interval)
{
    static O2nFpsLimit lim;
    uint32_t fps = g_o2n_gfx.fps_limit;
    if (!fps || ((g_pg_on || g_fs_on) && __atomic_exchange_n(&g_pg_seen, 0u, __ATOMIC_ACQ_REL))) {
        return;
    }
    if (g_nvn_present_game && interval > 0 && (uint64_t)interval * fps >= 60u &&
        __atomic_load_n(&g_nvn_post.on, __ATOMIC_ACQUIRE)) {
        return;
    }
    if (!lim.interval) {
        lim.interval = armGetSystemTickFreq() / fps;
        O2N_INFO("NVN: frames limited to %u a second (fps_limit)", fps);
    }
    uint64_t wait = o2n_fps_limit_wait(&lim, armGetSystemTick());
    if (wait) {
        svcSleepThread((int64_t)armTicksToNs(wait));
        __atomic_add_fetch(&g_o2n_gfx.limit_ticks, wait, __ATOMIC_RELAXED);
    }
}

/* game.ini present_pacing = on (set at boot; o2n_nvn_set_present_pacing).
   After a game present is queued, the presenting thread sleeps, so that the
   game's next frame begins, and reads its input, later: when the service
   thread's present waits for a swapchain image, the frame was done that much
   before the display could take it. o2n_pace_step (o2n/fpsblock.h) moves the
   sleep from the image waits it sees (up to two presents later) and from
   presents late for their refresh (more than a quarter of a frame after the
   one before: fps_limit, or 60 a second); a present more than two frames
   after the last starts its window of waits again, and is not late. With the
   present gate it sleeps after the present that ends a group (frames not
   shown do not present). The sleep counts as fps_limit sleep: it is not the
   frame's work (dynamic resolution, the frame pacing report). */
static bool g_pace_on;

void o2n_nvn_set_present_pacing(bool on)
{
    g_pace_on = on;
}

bool o2n_nvn_present_pacing(void)
{
    return g_pace_on;
}

static void present_pace(void)
{
    if (!g_pace_on) {
        return;
    }
    static uint32_t seen;
    static uint64_t last;
    static O2nPace pace;
    uint32_t fps = g_o2n_gfx.fps_limit ? g_o2n_gfx.fps_limit : 60u;
    uint32_t period_us = 1000000u / fps;
    uint64_t now = armGetSystemTick();
    uint64_t gap_us = last ? armTicksToNs(now - last) / 1000u : 0;
    last = now;
    bool late = false;
    if (gap_us > 2u * (uint64_t)period_us) {
        o2n_pace_restart(&pace);
    } else if (gap_us > (uint64_t)period_us + period_us / 4u) {
        late = true;
    }
    uint32_t seq = __atomic_load_n(&g_o2n_gfx.acq_seq, __ATOMIC_ACQUIRE);
    bool has_wait = seq != seen;
    uint64_t w_us = 0;
    if (has_wait) {
        seen = seq;
        w_us = armTicksToNs(__atomic_load_n(&g_o2n_gfx.acq_wait, __ATOMIC_RELAXED)) / 1000u;
    }
    uint32_t d_us = o2n_pace_step(&pace, has_wait, w_us, late, period_us);
    __atomic_store_n(&g_o2n_gfx.pace_now_us, d_us, __ATOMIC_RELAXED);
    __atomic_store_n(&g_o2n_gfx.pace_backoffs, pace.backoffs, __ATOMIC_RELAXED);
    if (!d_us) {
        return;
    }
    uint64_t t0 = armGetSystemTick();
    svcSleepThread((int64_t)d_us * 1000);
    uint64_t slept = armGetSystemTick() - t0;
    __atomic_add_fetch(&g_o2n_gfx.pace_ticks, slept, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_o2n_gfx.pace_presents, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_o2n_gfx.limit_ticks, slept, __ATOMIC_RELAXED);
}

/* --- gpu_frame_wait (nvn_priv.h NvnFrameFence) ------------------------------- */

uint32_t g_nvn_fw_mode;
NvnFrameFence g_nvn_fw[NVN_FW_SLOTS];
NvnFrameWaitStats g_nvn_fw_st;

void o2n_nvn_set_frame_wait(uint32_t mode)
{
    __atomic_store_n(&g_nvn_fw_mode, mode <= 2 ? mode : 0u, __ATOMIC_RELEASE);
}

/* A fence that does not pass in this long is given up on (counted). */
#define FW_LIMIT_NS (100ull * 1000000ull)

/* After present n was queued: the GPU must have finished the work before
   present n - 1 (gpu_frame_wait on), or that it had not is counted (count). */
static void frame_wait(uint32_t n)
{
    uint64_t at;
    const uint32_t mode = __atomic_load_n(&g_nvn_fw_mode, __ATOMIC_ACQUIRE);
    if (!mode || n < 2) {
        return;
    }
    __atomic_add_fetch(&g_nvn_fw_st.presents, 1, __ATOMIC_RELAXED);
    int r = frame_fence_passed(g_nvn_fw, n - 1, &at);
    if (r == 1) {
        return;
    }
    __atomic_add_fetch(&g_nvn_fw_st.not_done, 1, __ATOMIC_RELAXED);
    if (r < 0) {
        __atomic_add_fetch(&g_nvn_fw_st.not_replayed, 1, __ATOMIC_RELAXED);
    }
    if (mode != 2) {
        return;
    }
    const uint64_t t0 = armGetSystemTick();
    for (;;) {
        uint64_t spent = armTicksToNs(armGetSystemTick() - t0);
        if (spent >= FW_LIMIT_NS || o2n_gfx_stuck()) {
            __atomic_add_fetch(&g_nvn_fw_st.gave_up, 1, __ATOMIC_RELAXED);
            break;
        }
        if (r < 0) {
            o2n_gfx_kick();
        }
        if (spent >= SYNC_SPIN_NS) {
            svcSleepThread((int64_t)SYNC_LOOK_NS);
        }
        r = frame_fence_passed(g_nvn_fw, n - 1, &at);
        if (r == 1) {
            break;
        }
    }
    const uint64_t dt = armGetSystemTick() - t0;
    __atomic_add_fetch(&g_nvn_fw_st.wait_ticks, dt, __ATOMIC_RELAXED);
    if (dt > __atomic_load_n(&g_nvn_fw_st.wait_max, __ATOMIC_RELAXED)) {
        __atomic_store_n(&g_nvn_fw_st.wait_max, dt, __ATOMIC_RELAXED);
    }
    /* Counted as a wait for the display (the frame pacing report). */
    __atomic_fetch_add(&g_nvn_wait_ticks[0], dt, __ATOMIC_RELAXED);
}

static void nvnQueuePresentTexture(NvnQueue *q, NvnWin *w, int idx)
{
    FIRST("nvnQueuePresentTexture");
    if (!queue_ok(q) || w->magic != NVN_WIN_MAGIC) {
        return;
    }
    if (g_pg_on || g_fs_on) {
        ft_ev(FT_PRESENT, 0, 0);
    } else {
        ft_present();
    }
    w->presents++;
    /* Which thread presents, for the freeze samples (stall.c); checked
       again every 256 presents in case another thread takes over. */
    if ((w->presents & 255) == 1) {
        uint64_t tid = 0;
        if (svcGetThreadId(&tid, CUR_THREAD_HANDLE) == 0) {
            __atomic_store_n(&g_o2n_gfx.present_tid, tid, __ATOMIC_RELAXED);
        }
    }
    /* The gate times this thread's SVCs (the frame pacing report). */
    __atomic_store_n(&g_o2n_frame_tls, tls_self(), __ATOMIC_RELAXED);
    /* The presenting thread's own CPU time from one present to the next
       (the frame pacing report): close to the time between presents, that
       thread is what limits the frame rate; its waits and the fps_limit
       sleep do not count. */
    static uint64_t last_cpu, last_tid;
    uint64_t cpu = 0, tid = 0;
    if (R_SUCCEEDED(svcGetInfo(&cpu, InfoType_ThreadTickCount, CUR_THREAD_HANDLE, UINT64_MAX)) &&
        R_SUCCEEDED(svcGetThreadId(&tid, CUR_THREAD_HANDLE))) {
        if (tid == last_tid && cpu >= last_cpu) {
            __atomic_add_fetch(&g_o2n_gfx.present_cpu, cpu - last_cpu, __ATOMIC_RELAXED);
        }
        if (g_pg_on && g_pg_show_t0 && tls_self() == __atomic_load_n(&g_pg_thread, __ATOMIC_ACQUIRE)) {
            if (cpu >= g_pg_show_t0) {
                __atomic_add_fetch(&g_o2n_gfx.present_show_cpu, cpu - g_pg_show_t0,
                                   __ATOMIC_RELAXED);
            }
            g_pg_show_t0 = 0;
        }
        last_cpu = cpu;
        last_tid = tid;
    }
    const NvnWinHost *wh = &g_nvn.wins[w->slot - 1];
    int32_t interval = wh->interval;
    present_limit(interval);
    live_step();
    if (g_pg_on && tls_self() == __atomic_load_n(&g_pg_thread, __ATOMIC_ACQUIRE)) {
        /* A present ends the frame: a frame the gate did not show never
           presents, so this only guards against a game that does. */
        __atomic_store_n(&g_pg_skip, 0u, __ATOMIC_RELEASE);
    }
    /* The gate group this present ends is taken now: queued, the present
       may run after the gate has begun the next frame. So are the window's
       crop and present interval (as the console takes them at the present):
       a[2] holds the interval above the texture index, a[4] and a[5] the
       crop (x, y and width, height). A frame of several steps (frame_steps)
       is held for the refreshes fps_limit asks for, whatever a gate said
       before it; its steps go along for the frame pacing report. */
    uint64_t hold = nvn_pgate_group();
    uint32_t steps = steps_take();
    if (g_fs_on) {
        __atomic_add_fetch(&g_fs_presents, 1u, __ATOMIC_RELAXED);
    }
    if (steps) {
        hold = NVN_PRESENT_PACK(g_fs.k_min, steps);
    }
    NvnCall c = {.op = NC_PRESENT,
                 .a = {q->slot, w->slot, (uint32_t)idx | (uint64_t)(uint32_t)interval << 32,
                       hold,
                       (uint32_t)wh->crop[0] | (uint64_t)(uint32_t)wh->crop[1] << 32,
                       (uint32_t)wh->crop[2] | (uint64_t)(uint32_t)wh->crop[3] << 32}};
    present_room();
    static uint32_t fw_n; /* presents queued, counted as the service thread counts them */
    const uint32_t fn = ++fw_n;
    if (!post(&c, NULL, 0, 3)) {
        rpc(&c);
    }
    frame_wait(fn);
    present_pace();
}

/* --- command buffers ------------------------------------------------------------------------ */

#define CB(c) ((O2nNvnCmd *)(c))

static bool nvnCommandBufferInitialize(O2nNvnCmd *c, void *d)
{
    FIRST("nvnCommandBufferInitialize");
    o2n_nvn_cmd_init(c, d);
    return true;
}

static void nvnCommandBufferFinalize(O2nNvnCmd *c)
{
    if (c->drops) {
        O2N_ERR("NVN: a command buffer dropped %u record(s) for lack of memory", c->drops);
    }
    o2n_nvn_cmd_fini(c);
}

static void nvnCommandBufferSetMemoryCallback(O2nNvnCmd *c, O2nNvnMemCb cb)
{
    o2n_nvn_cmd_set_callback(c, cb);
}

static void nvnCommandBufferSetMemoryCallbackData(O2nNvnCmd *c, void *d)
{
    o2n_nvn_cmd_set_callback_data(c, d);
}

static void nvnCommandBufferAddCommandMemory(O2nNvnCmd *c, const NvnPool *p, int64_t off,
                                             size_t n)
{
    if (p && off >= 0 && (uint64_t)off < p->size && (uint64_t)off + n > p->size) {
        /* A chunk that runs past the pool's end: a game engine may round
           every chunk up to 0x200 bytes, the pool's last one too (0x1c0
           bytes at 0x1e40 of 0x2000 added as 0x200), and the Switch 2
           driver does not check. The part inside the pool is used; refused
           whole, the command buffer would drop records. */
        static uint32_t clipped;
        if (__atomic_fetch_add(&clipped, 1, __ATOMIC_RELAXED) < 4) {
            O2N_INFO("NVN: command memory runs past its pool (pool %u of 0x%lx bytes, offset "
                     "0x%lx, size 0x%lx): the 0x%lx bytes inside it are used",
                     p->slot, (unsigned long)p->size, (unsigned long)off, (unsigned long)n,
                     (unsigned long)(p->size - (uint64_t)off));
        }
        n = (size_t)(p->size - (uint64_t)off);
    }
    if (!p || off < 0 || (uint64_t)off + n > p->size) {
        static uint32_t told;
        if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 4) {
            O2N_ERR("NVN: command memory outside its pool (pool %u of 0x%lx bytes, %s; offset "
                    "0x%lx, size 0x%lx); called from 0x%lx",
                    p ? p->slot : 0, (unsigned long)(p ? p->size : 0),
                    !p ? "null" : p->magic == NVN_POOL_MAGIC ? "initialized" : "not initialized",
                    (unsigned long)off, (unsigned long)n,
                    (unsigned long)(uintptr_t)__builtin_return_address(0));
        }
        return;
    }
    NvnPoolHost *h = pool_host(p);
    if (h && !__atomic_load_n(&h->cmdmem, __ATOMIC_RELAXED)) {
        __atomic_store_n(&h->cmdmem, true, __ATOMIC_RELAXED);
    }
    o2n_nvn_cmd_add_command(c, p->mem + off, n);
}

static void nvnCommandBufferAddControlMemory(O2nNvnCmd *c, void *m, size_t n)
{
    o2n_nvn_cmd_add_control(c, m, n);
}

static void nvnCommandBufferBeginRecording(O2nNvnCmd *c)
{
    ft_count(FT_REC_BEGIN);
    o2n_nvn_cmd_begin(c);
}

static uint64_t nvnCommandBufferEndRecording(O2nNvnCmd *c)
{
    ft_count(FT_REC_END);
    uint64_t h = o2n_nvn_cmd_end(c);
    if (!h) {
        ONCE("NVN: a recording ended with no control memory for its end; handle 0");
    }
    return h;
}

static size_t nvnCommandBufferGetCommandMemoryUsed(const O2nNvnCmd *c)
{
    return (size_t)c->cmd_used;
}

static size_t nvnCommandBufferGetControlMemoryUsed(const O2nNvnCmd *c)
{
    return (size_t)c->ctl_used;
}

static void nvnCommandBufferSetRecordingMode(O2nNvnCmd *c, int mode)
{
    (void)c;
    /* The recorder here has one record format, so the mode is ignored. What
       the modes change on the Switch 2 is not known; the mode the game asks
       for is logged once. */
    NOTE_ONCE("NVN: command buffer recording mode %d requested; ignored (the recorder has one "
              "mode)",
              mode);
}

/* NVN2: which pipeline the next draws use. The Switch 2 driver writes the
   mode into a 3D class method (0xe26, then 0 into 0xe3e). Games pass 0 for
   programs without a mesh stage, 1 with task and mesh stages and 2 with a
   mesh stage only, after each program bind. 0 is the vertex pipeline, the
   only one the Switch 1 GPU has: nothing to do. The others need mesh shaders,
   which the Switch 1 GPU lacks: said once (the draws of such programs are
   left out by DrawMeshTasks). */
static void nvnCommandBufferSetGeometryProcessingMode(O2nNvnCmd *c, int mode)
{
    (void)c;
    if (mode != 0) {
        static bool once;
        if (!__atomic_exchange_n(&once, true, __ATOMIC_RELAXED)) {
            O2N_ERR("NVN: geometry processing mode %d (a mesh shader pipeline): no mesh "
                    "shaders on the Switch 1 GPU; the vertex pipeline stays",
                    mode);
        }
    }
}

static void nvnCommandBufferSetCopyRowStride(O2nNvnCmd *c, int64_t s)
{
    c->copy_row = s;
}

static void nvnCommandBufferSetCopyImageStride(O2nNvnCmd *c, int64_t s)
{
    c->copy_image = s;
}

#define PUT(c, op, T) ((T *)o2n_nvn_cmd_put(CB(c), op, sizeof(T)))

static void target(RecTarget *t, const NvnTex *tex, const NvnView *v)
{
    t->tex = tex && tex->magic == NVN_TEX_MAGIC ? tex->slot : 0;
    t->reserved = 0;
    if (v) {
        o2n_memcpy(&t->view, v, sizeof(t->view));
    } else {
        o2n_memset(&t->view, 0, sizeof(t->view));
    }
}

static void nvnCommandBufferSetRenderTargets(O2nNvnCmd *c, int n, const NvnTex *const *ct,
                                             const NvnView *const *cv, const NvnTex *dt,
                                             const NvnView *dv)
{
    if (n < 0 || n > 8) {
        n = n < 0 ? 0 : 8;
    }
    RecRenderTargets *r = PUT(c, OP_RENDER_TARGETS, RecRenderTargets);
    if (!r) {
        return;
    }
    r->ncolor = (uint32_t)n;
    r->reserved = 0;
    raw_drop(dt, true);
    for (int i = 0; i < n && ct; i++) {
        raw_drop(ct[i], true);
    }
    target(&r->depth, dt, dv);
    for (int i = 0; i < 8; i++) {
        target(&r->color[i], i < n && ct ? ct[i] : 0, i < n && cv ? cv[i] : 0);
    }
}

static void put_floats(O2nNvnCmd *c, uint32_t op, int first, int n, const float *v, int per)
{
    if (n <= 0 || first < 0 || first + n > 16 || !v) {
        return;
    }
    RecFloats *r = o2n_nvn_cmd_put(c, op, 8 + (uint32_t)(n * per) * 4);
    if (!r) {
        return;
    }
    r->first = (uint32_t)first;
    r->n = (uint32_t)n;
    o2n_memcpy(r->v, v, (size_t)(n * per) * 4);
}

/* With diagnostics on, the first 16 viewport sizes at least 320 wide and
   near 16:9 (a scene, not a shadow map or a cube face): where
   the game set each (lr, then its callers from fp; raw addresses, as game
   threads may not name modules: subtract the log's "mapped main at"), to
   find the code that picks a scene size. */
static void viewport_seen(const float *v, uint64_t lr, const void *fp)
{
    static uint32_t seen[16], nseen;
    uint32_t key = (uint32_t)v[2] << 16 | ((uint32_t)v[3] & 0xffff);
    uint32_t n = __atomic_load_n(&nseen, __ATOMIC_RELAXED);
    float d = v[2] * 9.0f - v[3] * 16.0f;
    if (!g_o2n_gfx.diagnostics || v[2] < 320.0f || n >= 16 || d * d > v[2] * v[2] * 2.0f) {
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        if (seen[i] == key) {
            return;
        }
    }
    uint32_t i = __atomic_fetch_add(&nseen, 1, __ATOMIC_RELAXED);
    if (i >= 16) {
        return;
    }
    seen[i] = key;
    uint64_t up[NVN_TEX_CALLERS] = {0};
    game_callers(fp, up, NVN_TEX_CALLERS);
    O2N_INFO("NVN: viewport %ux%u at %u,%u first set from 0x%lx < 0x%lx < 0x%lx < 0x%lx < "
             "0x%lx (raw addresses)",
             (unsigned)v[2], (unsigned)v[3], (unsigned)v[0], (unsigned)v[1], (unsigned long)lr,
             (unsigned long)up[0], (unsigned long)up[1], (unsigned long)up[2],
             (unsigned long)up[3]);
}

static void nvnCommandBufferSetViewports(O2nNvnCmd *c, int first, int n, const float *v)
{
    if (first == 0 && n > 0) {
        viewport_seen(v, (uint64_t)(uintptr_t)__builtin_return_address(0),
                      __builtin_frame_address(0));
    }
    put_floats(c, OP_VIEWPORTS, first, n, v, 4);
}

static void nvnCommandBufferSetViewport(O2nNvnCmd *c, int x, int y, int w, int h)
{
    float v[4] = {(float)x, (float)y, (float)w, (float)h};
    viewport_seen(v, (uint64_t)(uintptr_t)__builtin_return_address(0),
                  __builtin_frame_address(0));
    put_floats(c, OP_VIEWPORTS, 0, 1, v, 4);
}

static void nvnCommandBufferSetDepthRanges(O2nNvnCmd *c, int first, int n, const float *r)
{
    put_floats(c, OP_DEPTH_RANGES, first, n, r, 2);
}

static void nvnCommandBufferSetDepthRange(O2nNvnCmd *c, float n_, float f)
{
    float r[2] = {n_, f};
    put_floats(c, OP_DEPTH_RANGES, 0, 1, r, 2);
}

static void nvnCommandBufferSetScissors(O2nNvnCmd *c, int first, int n, const int *r)
{
    put_floats(c, OP_SCISSORS, first, n, (const float *)r, 4);
}

static void nvnCommandBufferSetScissor(O2nNvnCmd *c, int x, int y, int w, int h)
{
    int r[4] = {x, y, w, h};
    put_floats(c, OP_SCISSORS, 0, 1, (const float *)r, 4);
}

static void nvnCommandBufferClearColor(O2nNvnCmd *c, int index, const float *rgba, int mask)
{
    RecClearColor *r = PUT(c, OP_CLEAR_COLOR, RecClearColor);
    if (!r) {
        return;
    }
    r->index = (uint32_t)index;
    r->mask = (uint32_t)mask;
    o2n_memcpy(r->rgba, rgba, 16);
}

static void nvnCommandBufferClearDepthStencil(O2nNvnCmd *c, float depth, uint32_t dmask,
                                              int stencil, int smask)
{
    RecClearDs *r = PUT(c, OP_CLEAR_DS, RecClearDs);
    if (!r) {
        return;
    }
    r->depth = depth;
    r->depth_mask = dmask;
    r->stencil = (uint32_t)stencil;
    r->stencil_mask = (uint32_t)smask;
}

static void nvnCommandBufferBindProgram(O2nNvnCmd *c, const NvnProg *p, int stages)
{
    RecProgram *r = PUT(c, OP_PROGRAM, RecProgram);
    if (!r) {
        return;
    }
    r->prog = p && p->magic == NVN_PROG_MAGIC ? p->slot : 0;
    r->stages = (uint32_t)stages;
}

static void put_buffer(O2nNvnCmd *c, uint32_t op, int st, int i, uint64_t a, size_t n)
{
    static bool noted[3];
    RecBuffer *r = PUT(c, op, RecBuffer);
    if (!r) {
        return;
    }
    uint32_t k = op == OP_UBO ? 0 : op == OP_SSBO ? 1 : 2;
    static const char *const what[3] = {"uniform buffer bind", "storage buffer bind",
                                        "vertex buffer bind"};
    r->stage = (uint32_t)st;
    r->slot = (uint32_t)i;
    r->addr = game_buf_addr(a, n, what[k], &noted[k]);
    r->size = n;
}

static void nvnCommandBufferBindUniformBuffer(O2nNvnCmd *c, int st, int i, uint64_t a, size_t n)
{
    put_buffer(c, OP_UBO, st, i, a, n);
}

static void nvnCommandBufferBindStorageBuffer(O2nNvnCmd *c, int st, int i, uint64_t a, size_t n)
{
    put_buffer(c, OP_SSBO, st, i, a, n);
}

static void nvnCommandBufferBindVertexBuffer(O2nNvnCmd *c, int i, uint64_t a, size_t n)
{
    put_buffer(c, OP_VBUF, 0, i, a, n);
}

static void put_handle(O2nNvnCmd *c, uint32_t op, int st, int i, uint64_t h)
{
    RecHandle *r = PUT(c, op, RecHandle);
    if (!r) {
        return;
    }
    r->stage = (uint32_t)st;
    r->slot = (uint32_t)i;
    r->handle = h;
}

static void nvnCommandBufferBindTexture(O2nNvnCmd *c, int st, int i, uint64_t h)
{
    put_handle(c, OP_TEXTURE, st, i, h);
}

static void nvnCommandBufferBindImage(O2nNvnCmd *c, int st, int i, uint64_t h)
{
    put_handle(c, OP_IMAGE, st, i, h);
}

static void put_words(O2nNvnCmd *c, uint32_t op, int n, const void *w, uint32_t per)
{
    if (n < 0 || n > 32) {
        return;
    }
    RecWords *r = o2n_nvn_cmd_put(c, op, 8 + (uint32_t)n * per * 4);
    if (!r) {
        return;
    }
    r->n = (uint32_t)n;
    r->reserved = 0;
    if (n) {
        o2n_memcpy(r->words, w, (size_t)n * per * 4);
    }
}

/* NVN2 push constants: (command buffer, block, byte offset, size, data), as
   games call it (an upscaler may push the size of its target and two
   rectangles). The bytes go into block `block` of the graphics stages' or of
   compute's group (RecPush). */
static void *put_defer(O2nNvnCmd *c, uint32_t op, size_t payload, size_t at, size_t n,
                       const void *src);

static void push_const(O2nNvnCmd *c, uint16_t compute, uint64_t block, uint64_t off, uint64_t n,
                       const void *data, bool defer)
{
    uint64_t at = block * O2N_PUSH_BLOCK + off;
    if (!data || !n || block >= O2N_PUSH_GROUP / O2N_PUSH_BLOCK || off >= O2N_PUSH_GROUP ||
        at >= O2N_PUSH_GROUP || n > O2N_PUSH_GROUP - at || ((at | n) & 3)) {
        ONCE("NVN: push constants into block %lu at 0x%lx (0x%lx bytes): outside the 8 blocks "
             "of 0x100 bytes or not in whole words; dropped",
             (unsigned long)block, (unsigned long)off, (unsigned long)n);
        return;
    }
    if (defer) {
        o2n_nvn_cmd_split(c);
    }
    RecPush *r = defer ? put_defer(c, OP_PUSH_CONST, sizeof(RecPush) + n, sizeof(RecPush), n, data)
                       : o2n_nvn_cmd_put(c, OP_PUSH_CONST, sizeof(RecPush) + (uint32_t)n);
    if (r) {
        r->compute = compute;
        r->offset = (uint16_t)at;
        r->size = (uint32_t)n;
        if (!defer) {
            o2n_memcpy(r->data, data, (size_t)n);
        }
    }
}

static void nvnCommandBufferPushGraphicsConstants(O2nNvnCmd *c, uint64_t block, uint64_t off,
                                                  uint64_t n, const void *data)
{
    push_const(c, 0, block, off, n, data, false);
}

static void nvnCommandBufferPushGraphicsConstantsDeferred(O2nNvnCmd *c, uint64_t block,
                                                          uint64_t off, uint64_t n,
                                                          const void *data)
{
    push_const(c, 0, block, off, n, data, true);
}

static void nvnCommandBufferPushComputeConstants(O2nNvnCmd *c, uint64_t block, uint64_t off,
                                                 uint64_t n, const void *data)
{
    push_const(c, 1, block, off, n, data, false);
}

static void nvnCommandBufferPushComputeConstantsDeferred(O2nNvnCmd *c, uint64_t block,
                                                         uint64_t off, uint64_t n,
                                                         const void *data)
{
    push_const(c, 1, block, off, n, data, true);
}

static void nvnCommandBufferBindVertexAttribState(O2nNvnCmd *c, int n,
                                                  const NvnVertexAttribState *s)
{
    put_words(c, OP_VATTRIB, n, s, 1);
}

static void nvnCommandBufferBindVertexStreamState(O2nNvnCmd *c, int n,
                                                  const NvnVertexStreamState *s)
{
    put_words(c, OP_VSTREAM, n, s, 2);
}

static void nvnCommandBufferBindBlendState(O2nNvnCmd *c, const NvnBlendState *s)
{
    put_words(c, OP_BLEND, 1, s, 2);
}

static void nvnCommandBufferBindColorState(O2nNvnCmd *c, const NvnColorState *s)
{
    put_words(c, OP_COLOR, 1, s, 1);
}

static void nvnCommandBufferBindChannelMaskState(O2nNvnCmd *c, const NvnChannelMaskState *s)
{
    put_words(c, OP_CHMASK, 1, s, 1);
}

static void nvnCommandBufferBindDepthStencilState(O2nNvnCmd *c, const NvnDepthStencilState *s)
{
    put_words(c, OP_DEPTH_STENCIL, 1, s, 2);
}

static void nvnCommandBufferBindPolygonState(O2nNvnCmd *c, const NvnPolygonState *s)
{
    put_words(c, OP_POLYGON, 1, s, 1);
}

static void nvnCommandBufferBindMultisampleState(O2nNvnCmd *c, const NvnMultisampleState *s)
{
    put_words(c, OP_MULTISAMPLE, 1, s, 2);
}

static void put_pool(O2nNvnCmd *c, uint32_t op, const NvnDescPool *dp)
{
    if (!dp || dp->magic != NVN_DPOOL_MAGIC) {
        ONCE("NVN: binding an uninitialized texture or sampler pool");
        return;
    }
    /* 32-byte descriptors (texture and sampler alike). */
    uint64_t gpu =
        data_addr(dp->pool, dp->off, (uint64_t)(dp->n > 0 ? dp->n : 1) * 32u, false);
    RecPool *r = PUT(c, op, RecPool);
    if (!r) {
        return;
    }
    r->addr = gpu;
    r->n = (uint32_t)dp->n;
    r->reserved = 0;
}

static void nvnCommandBufferSetTexturePool(O2nNvnCmd *c, const NvnDescPool *p)
{
    put_pool(c, OP_TEX_POOL, p);
}

static void nvnCommandBufferSetSamplerPool(O2nNvnCmd *c, const NvnDescPool *p)
{
    put_pool(c, OP_SAMP_POOL, p);
}

static void put_draw(O2nNvnCmd *c, int pr, int first, int n, int bi, int inst)
{
    RecDraw *r = PUT(c, OP_DRAW, RecDraw);
    if (!r) {
        return;
    }
    r->prim = (uint32_t)pr;
    r->first = (uint32_t)first;
    r->count = (uint32_t)n;
    r->base_instance = (uint32_t)bi;
    r->instances = (uint32_t)inst;
    r->reserved = 0;
}

static void nvnCommandBufferDrawArrays(O2nNvnCmd *c, int pr, int first, int n)
{
    put_draw(c, pr, first, n, 0, 1);
}

static void nvnCommandBufferDrawArraysInstanced(O2nNvnCmd *c, int pr, int first, int n, int bi,
                                                int inst)
{
    put_draw(c, pr, first, n, bi, inst);
}

/* Bytes per index of NVN index type it (unsigned byte, short, int). */
static uint64_t idx_size(int it)
{
    return it == 0 ? 1 : it == 1 ? 2 : 4;
}

/* The index bytes from ib that indexed draws whose arguments lie at the
   game's address ind (nd of them, stride apart: count, instance count,
   first index, ...) read, from the arguments as the CPU sees them now; 1
   when they cannot be read here or name bytes no pool holds whole. The GPU
   may write the arguments later (a culling pass may set the instance
   counts). */
static uint64_t ind_idx_bytes(uint64_t ib, uint64_t ind, int it, uint32_t nd, uint64_t stride)
{
    uint64_t off = 0, hi = 0;
    bool cross;
    if (!cpu_grain_hit(ind) || gpu_given(ind)) {
        return 1; /* a GPU address: its bytes are not at that number on the CPU */
    }
    uint32_t slot = cpu_pool(ind, (nd - 1) * stride + 12, &off, &cross);
    if (!slot || (g_nvn.pools[slot - 1].flags & NVN_POOL_CPU_NO_ACCESS)) {
        return 1;
    }
    for (uint32_t i = 0; i < nd; i++) {
        const volatile uint32_t *w = (const volatile uint32_t *)(uintptr_t)(ind + i * stride);
        uint64_t end = ((uint64_t)w[2] + w[0]) * idx_size(it);
        hi = end > hi ? end : hi;
    }
    if (!hi || !cpu_pool(ib, hi, &off, &cross)) {
        return 1;
    }
    return hi;
}

static void put_draw_idx(O2nNvnCmd *c, int pr, int it, int n, uint64_t ib, int bv, int bi,
                         int inst)
{
    static bool noted;
    RecDrawIdx *r = PUT(c, OP_DRAW_IDX, RecDrawIdx);
    if (!r) {
        return;
    }
    /* Over all the indices the draw reads: the GPU block picked for its
       first byte alone can end before the last index. */
    ib = game_idx_addr(ib, n > 0 ? (uint64_t)n * idx_size(it) : 1,
                       "indexed draw's index buffer", &noted);
    r->prim = (uint32_t)pr;
    r->type = (uint32_t)it;
    r->count = (uint32_t)n;
    r->base_vertex = bv;
    r->base_instance = (uint32_t)bi;
    r->instances = (uint32_t)inst;
    r->ib = ib;
}

static void nvnCommandBufferDrawElements(O2nNvnCmd *c, int pr, int it, int n, uint64_t ib)
{
    put_draw_idx(c, pr, it, n, ib, 0, 0, 1);
}

static void nvnCommandBufferDrawElementsBaseVertex(O2nNvnCmd *c, int pr, int it, int n,
                                                   uint64_t ib, int bv)
{
    put_draw_idx(c, pr, it, n, ib, bv, 0, 1);
}

static void nvnCommandBufferDrawElementsInstanced(O2nNvnCmd *c, int pr, int it, int n,
                                                  uint64_t ib, int bv, int bi, int inst)
{
    put_draw_idx(c, pr, it, n, ib, bv, bi, inst);
}

static bool g_noted_ind, g_noted_ind_ib;

static void nvnCommandBufferDrawArraysIndirect(O2nNvnCmd *c, int pr, uint64_t ind)
{
    RecDrawIndirect *r = PUT(c, OP_DRAW_INDIRECT, RecDrawIndirect);
    if (r) {
        r->prim = (uint32_t)pr;
        r->type = 0;
        r->ib = 0;
        r->indirect = game_buf_addr(ind, 16, "indirect draw's arguments", &g_noted_ind);
    }
}

static void nvnCommandBufferDrawElementsIndirect(O2nNvnCmd *c, int pr, int it, uint64_t ib,
                                                 uint64_t ind)
{
    RecDrawIndirect *r = PUT(c, OP_DRAW_IDX_INDIRECT, RecDrawIndirect);
    if (r) {
        r->prim = (uint32_t)pr;
        r->type = (uint32_t)it;
        r->ib = game_idx_addr(ib, ind_idx_bytes(ib, ind, it, 1, 20),
                              "indirect draw's index buffer", &g_noted_ind_ib);
        r->indirect = game_buf_addr(ind, 20, "indirect draw's arguments", &g_noted_ind);
    }
}

static void nvnCommandBufferDispatchCompute(O2nNvnCmd *c, int x, int y, int z)
{
    RecWords *r = o2n_nvn_cmd_put(c, OP_DISPATCH, 8 + 12);
    if (r) {
        r->n = 3;
        r->words[0] = (uint32_t)x;
        r->words[1] = (uint32_t)y;
        r->words[2] = (uint32_t)z;
    }
}

static void nvnCommandBufferBarrier(O2nNvnCmd *c, int bits)
{
    RecWords *r = o2n_nvn_cmd_put(c, OP_BARRIER, 8 + 4);
    if (r) {
        r->n = 1;
        r->words[0] = (uint32_t)bits;
    }
}

static void nvnCommandBufferFenceSync(O2nNvnCmd *c, NvnSync *s, int cond, int flags)
{
    (void)cond;
    (void)flags;
    uint32_t slot = sync_slot(s);
    RecWords *r = o2n_nvn_cmd_put(c, OP_FENCE, 8 + 4);
    if (r) {
        r->n = 1;
        r->words[0] = slot;
        if (slot) {
            /* A wait on it waits for queued work from now on: the submit
               of this command buffer may be queued (NvnSyncHost). */
            __atomic_store_n(&g_nvn.syncs[slot - 1].cmd_fenced, 1u, __ATOMIC_RELEASE);
            sync_fenced(slot);
        }
    }
}

static void nvnCommandBufferWaitSync(O2nNvnCmd *c, const NvnSync *s)
{
    uint32_t slot = sync_slot(s);
    /* A window texture's sync whose present may still wait for a swapchain
       image (gpu_present_wait = game): the replay cannot run that present in
       the middle of a submit, so the recording thread waits for it here. */
    if (slot && __atomic_load_n(&g_nvn.syncs[slot - 1].state, __ATOMIC_ACQUIRE) == 3) {
        (void)present_sync_wait(&g_nvn.syncs[slot - 1], UINT64_MAX);
    }
    RecWords *r = o2n_nvn_cmd_put(c, OP_WAIT, 8 + 4);
    if (r) {
        r->n = 1;
        r->words[0] = slot;
    }
}

/* The bytes a copy between a buffer and region rg of texture t touches in
   the buffer (o2n_copy_extent): the copy strides, or the region packed. 0
   when the format has no image format. */
static uint64_t t2b_bytes(const NvnTex *t, const NvnCopyRegion *rg, int64_t row, int64_t image)
{
    const O2nNvnFormat *nf = t && t->magic == NVN_TEX_MAGIC ? o2n_nvn_format(t->format) : NULL;
    uint32_t bw = 0, bh = 0;
    uint32_t bpb = nf ? o2n_dk_format_block(nf->image, &bw, &bh) : 0;
    return rg ? o2n_copy_extent(rg->width, rg->height, rg->depth, bw, bh, bpb, row, image) : 0;
}

static void nvnCommandBufferCopyBufferToBuffer(O2nNvnCmd *c, uint64_t src, uint64_t dst, size_t n,
                                               int flags)
{
    static bool noted_src, noted_dst;
    src = game_buf_addr(src, n, "CopyBufferToBuffer source", &noted_src);
    dst = game_buf_addr(dst, n, "CopyBufferToBuffer destination", &noted_dst);
    pkg_copy(dst, n);
    raw_copy(dst, n);
    RecCopyBuf *r = PUT(c, OP_COPY_BUF, RecCopyBuf);
    if (r) {
        r->src = src;
        r->dst = dst;
        r->size = n;
        r->flags = (uint32_t)flags;
        r->reserved = 0;
    }
}

/* True if [a, a + n) is mapped and readable (svcQueryMemory); else *bad is
   the first part that is not. */
static bool cc_readable(uint64_t a, uint64_t n, MemoryInfo *bad)
{
    for (uint64_t p = a; p < a + n;) {
        MemoryInfo mi = {0};
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, p)) || mi.type == MemType_Unmapped ||
            !(mi.perm & Perm_R) || mi.addr + mi.size <= p) {
            *bad = mi;
            return false;
        }
        p = mi.addr + mi.size;
    }
    return true;
}

/* The pool (1-based slot) whose GPU block holds [gpu, gpu + n), *cpu the CPU
   address of gpu; 0 if none does. The GPU block index (lock-free; it keeps
   each block's pool offset) answers for whole-pool and range blocks alike;
   a pool's whole block is looked at when it cannot. *span: the index's
   answer (1 found, 0 none, -1 cannot say), *tag its pool. */
static uint32_t cc_gpu_pool(uint64_t gpu, uint64_t n, uint64_t *cpu, int *span, uint32_t *tag)
{
    O2nSpan sp = {0, 0, 0, 0};
    const int r = o2n_spanset_find_span(&g_nvn_gpu_spans, gpu, &sp);
    *span = r;
    *tag = r == 1 ? sp.tag : 0;
    if (r == 0) {
        return 0;
    }
    if (r == 1 && sp.aux != NVN_SPAN_OFF_NONE && sp.tag && sp.tag <= NVN_MAX_POOLS) {
        const NvnPoolHost *h = &g_nvn.pools[sp.tag - 1];
        const uint64_t off = (uint64_t)sp.aux << 12;
        if (__atomic_load_n(&h->used, __ATOMIC_ACQUIRE) && h->cpu && off <= h->size &&
            sp.hi - sp.lo <= h->size - off && n <= sp.hi - gpu) {
            *cpu = (uint64_t)(uintptr_t)h->cpu + off + (gpu - sp.lo);
            return sp.tag;
        }
        return 0;
    }
    for (uint32_t i = r == 1 && sp.tag ? sp.tag - 1 : 0,
                  top = r == 1 && sp.tag ? sp.tag : nvn_pools_top();
         i < top && i < NVN_MAX_POOLS; i++) {
        const NvnPoolHost *h = &g_nvn.pools[i];
        if (__atomic_load_n(&h->used, __ATOMIC_ACQUIRE) && h->cpu && h->gpu &&
            __atomic_load_n(&h->state, __ATOMIC_ACQUIRE) == 1 && gpu >= h->gpu &&
            gpu - h->gpu + n <= h->size) {
            *cpu = (uint64_t)(uintptr_t)h->cpu + (gpu - h->gpu);
            return i + 1;
        }
    }
    return 0;
}

/* The first few copies left out for each reason, logged. */
static void cc_skip(uint64_t *count, const char *why, uint64_t game, uint64_t src, uint64_t cpu,
                    uint64_t n, uint32_t slot, int span, uint32_t tag, const MemoryInfo *mi)
{
    if (__atomic_fetch_add(count, 1, __ATOMIC_RELAXED) >= 4) {
        return;
    }
    const NvnPoolHost *h = slot ? &g_nvn.pools[slot - 1] : NULL;
    O2N_INFO("NVN: copy check: a copy from 0x%lx (GPU 0x%lx, CPU 0x%lx, 0x%lx bytes) not "
             "checked when recorded: %s",
             (unsigned long)game, (unsigned long)src, (unsigned long)cpu, (unsigned long)n, why);
    O2N_INFO("NVN: copy check:   pool %u, flags 0x%x; GPU block index %d, pool %u; memory at "
             "0x%lx: type 0x%x, perm 0x%x, attr 0x%x",
             slot, h ? h->flags : 0, span, tag, mi ? (unsigned long)mi->addr : 0ul,
             mi ? mi->type : 0, mi ? mi->perm : 0, mi ? mi->attr : 0);
}

/* gpu_copy_check: the hash of a buffer-to-texture copy's source as the game
   left it when it recorded the copy (o2n/gfx.h o2n_nvn_set_copy_check). The
   game names the source by a GPU address (nvnBufferGetAddress gives its
   block's), or by a CPU address in a pool (src: what that resolved to).
   Without a hash the replay looks the source up itself. */
static void copy_check_note(RecCopyB2T *r, uint64_t game, uint64_t src, uint64_t n)
{
    r->check_slot = r->check_serial = 0;
    r->check_cpu = r->check_n = r->check_hash = r->check_k = 0;
    r->check_presents = r->check_pad = 0;
    if (!__atomic_load_n(&g_nvn_copy_check, __ATOMIC_RELAXED) || !n) {
        return;
    }
    uint64_t off = 0, k = n < NVN_COPY_CHECK_MAX ? n : NVN_COPY_CHECK_MAX, cpu = game;
    r->check_k = k;
    r->check_presents = __atomic_load_n(&g_nvn_post.presents_posted, __ATOMIC_ACQUIRE);
    bool cross = false;
    int span = 0;
    uint32_t tag = 0;
    uint32_t slot = cpu_pool(game, k, &off, &cross);
    if (!slot) {
        cpu = 0;
        slot = cc_gpu_pool(src, k, &cpu, &span, &tag);
    }
    MemoryInfo mi;
    if (!slot) {
        cc_skip(&g_nvn_cc.no_pool, "no pool holds it", game, src, 0, k, 0, span, tag, NULL);
        return;
    }
    if (g_nvn.pools[slot - 1].flags & NVN_POOL_CPU_NO_ACCESS) {
        cc_skip(&g_nvn_cc.no_cpu, "its pool has no CPU access", game, src, cpu, k, slot, span,
                tag, NULL);
        return;
    }
    if (!cc_readable(cpu, k, &mi)) {
        cc_skip(&g_nvn_cc.unreadable, "its memory is not readable", game, src, cpu, k, slot,
                span, tag, &mi);
        return;
    }
    r->check_slot = slot;
    r->check_serial = g_nvn.pools[slot - 1].serial;
    r->check_cpu = cpu;
    r->check_n = k;
    r->check_hash = nvn_copy_hash((const uint8_t *)(uintptr_t)cpu, k);
}

static void nvnCommandBufferCopyBufferToTexture(O2nNvnCmd *c, uint64_t src, const NvnTex *t,
                                                const NvnView *v, const NvnCopyRegion *rg,
                                                int flags)
{
    static bool noted;
    const uint64_t game = src, n = t2b_bytes(t, rg, c->copy_row, c->copy_image);
    src = game_buf_addr(game, n, "CopyBufferToTexture source", &noted);
    pkg_tex_write(t, "a GPU buffer-to-texture copy");
    RecCopyB2T *r = PUT(c, OP_COPY_B2T, RecCopyB2T);
    if (!r) {
        return;
    }
    r->src = src;
    r->row = c->copy_row;
    r->image = c->copy_image;
    target(&r->dst, t, v);
    o2n_memcpy(&r->r, rg, sizeof(r->r));
    r->flags = (uint32_t)flags;
    copy_check_note(r, game, src, n);
}

/* A whole level of a block-compressed texture copied into the same level
   of one some levels larger (o2n/levelshift.h): the copy goes to the level
   of the source's size. False: the source has no such level and the copy
   is left out. */
static bool t2t_level(const NvnTex *s, const RecTarget *st, const NvnCopyRegion *sr,
                      const NvnTex *d, RecTarget *dt, NvnCopyRegion *dr)
{
    if (!st->tex || !dt->tex || ((st->view.set | dt->view.set) & NVN_VIEW_FORMAT)) {
        return true;
    }
    uint32_t sbw, sbh, dbw, dbh, n = 0;
    uint32_t sl = (st->view.set & NVN_VIEW_LEVELS) ? st->view.base_level : 0;
    uint32_t dl = (dt->view.set & NVN_VIEW_LEVELS) ? dt->view.base_level : 0;
    o2n_nvn_block_size(s->format, &sbw, &sbh);
    o2n_nvn_block_size(d->format, &dbw, &dbh);
    if (sbw * sbh < 2 || sbw != dbw || sbh != dbh || sl != dl || s->width < 1 || s->height < 1 ||
        d->width < 1 || d->height < 1 || sr->x || sr->y || dr->x || dr->y ||
        sr->depth != dr->depth ||
        (uint32_t)sr->width != o2n_ls_side((uint32_t)s->width, sl) ||
        (uint32_t)sr->height != o2n_ls_side((uint32_t)s->height, sl) ||
        (uint32_t)dr->width != o2n_ls_side((uint32_t)d->width, dl) ||
        (uint32_t)dr->height != o2n_ls_side((uint32_t)d->height, dl)) {
        return true;
    }
    switch (o2n_level_shift((uint32_t)s->width, (uint32_t)s->height,
                            (uint32_t)(s->levels > 0 ? s->levels : 1), (uint32_t)d->width,
                            (uint32_t)d->height, (uint32_t)(d->levels > 0 ? d->levels : 1), sl,
                            &n)) {
    case O2N_LS_ASIS:
        return true;
    case O2N_LS_DROP:
        return false;
    }
    dt->view.set |= NVN_VIEW_LEVELS;
    dt->view.base_level = (uint8_t)(dl + n);
    dt->view.nlevels = 1;
    dr->width = sr->width;
    dr->height = sr->height;
    tex_skip(d, n);
    return true;
}

/* A texture-to-texture copy record; mark: REC_T2T_* (who made it). */
static void t2t_put(O2nNvnCmd *c, const NvnTex *s, const NvnView *sv, const NvnCopyRegion *sr,
                    const NvnTex *d, const NvnView *dv, const NvnCopyRegion *dr, int flags,
                    uint32_t mark)
{
    RecTarget st, dt;
    NvnCopyRegion dreg;
    target(&st, s, sv);
    target(&dt, d, dv);
    o2n_memcpy(&dreg, dr, sizeof(dreg));
    if (mark == REC_T2T_COPY && !t2t_level(s, &st, sr, d, &dt, &dreg)) {
        return;
    }
    pkg_tex_write(d, "a GPU texture-to-texture copy");
    RecCopyT2T *r = PUT(c, OP_COPY_T2T, RecCopyT2T);
    if (!r) {
        return;
    }
    o2n_memcpy(&r->src, &st, sizeof(r->src));
    o2n_memcpy(&r->dst, &dt, sizeof(r->dst));
    o2n_memcpy(&r->sr, sr, sizeof(r->sr));
    o2n_memcpy(&r->dr, &dreg, sizeof(r->dr));
    r->flags = (uint32_t)flags;
    r->mark = mark;
}

static void nvnCommandBufferCopyTextureToTexture(O2nNvnCmd *c, const NvnTex *s,
                                                 const NvnView *sv, const NvnCopyRegion *sr,
                                                 const NvnTex *d, const NvnView *dv,
                                                 const NvnCopyRegion *dr, int flags)
{
    t2t_put(c, s, sv, sr, d, dv, dr, flags, REC_T2T_COPY);
}

static void nvnCommandBufferCopyTextureToBuffer(O2nNvnCmd *c, const NvnTex *t, const NvnView *v,
                                                const NvnCopyRegion *rg, uint64_t dst, int flags)
{
    uint64_t n = t2b_bytes(t, rg, c->copy_row, c->copy_image);
    static bool noted;
    dst = game_buf_addr(dst, n, "CopyTextureToBuffer destination", &noted);
    if (n) {
        pkg_copy(dst, n);
        raw_copy(dst, n);
    }
    RecCopyT2B *r = PUT(c, OP_COPY_T2B, RecCopyT2B);
    if (!r) {
        return;
    }
    target(&r->src, t, v);
    o2n_memcpy(&r->r, rg, sizeof(r->r));
    r->flags = (uint32_t)flags;
    r->reserved = 0;
    r->dst = dst;
    r->row = c->copy_row;
    r->image = c->copy_image;
}

static void put2(O2nNvnCmd *c, uint32_t op, uint32_t a, uint32_t b, uint32_t d)
{
    RecWords *r = o2n_nvn_cmd_put(c, op, 8 + 12);
    if (r) {
        r->n = 3;
        r->words[0] = a;
        r->words[1] = b;
        r->words[2] = d;
    }
}

static void nvnCommandBufferSetPrimitiveRestart(O2nNvnCmd *c, uint32_t en, int idx)
{
    put2(c, OP_PRIM_RESTART, en, (uint32_t)idx, 0);
}

static void nvnCommandBufferSetPatchSize(O2nNvnCmd *c, int n)
{
    put2(c, OP_PATCH_SIZE, (uint32_t)n, 0, 0);
}

static void nvnCommandBufferSetRasterizerDiscard(O2nNvnCmd *c, uint32_t en)
{
    put2(c, OP_RAST_DISCARD, en, 0, 0);
}

static void nvnCommandBufferSetDepthBounds(O2nNvnCmd *c, uint32_t en, float n, float f)
{
    union {
        float f;
        uint32_t u;
    } a = {n}, b = {f};
    put2(c, OP_DEPTH_BOUNDS, (en & 0xFFu) != 0, a.u, b.u); /* NVNboolean: low byte */
}

/* Tiled cache (binning) control: recorded; the replay passes the action on
   only with gpu_tiled_cache (nvn_dk.c tc_action). Word 0: 0 an action
   (NVNtiledCacheAction in word 1), 1 a tile size (width, height). */
static void nvnCommandBufferSetTiledCacheAction(O2nNvnCmd *c, int action)
{
    put2(c, OP_TILED_CACHE, 0, (uint32_t)action, 0);
}

static void nvnCommandBufferSetTiledCacheTileSize(O2nNvnCmd *c, int w, int h)
{
    put2(c, OP_TILED_CACHE, 1, (uint32_t)w, (uint32_t)h);
}

static void nvnCommandBufferSetPolygonOffsetClamp(O2nNvnCmd *c, float fa, float un, float cl)
{
    union {
        float f;
        uint32_t u;
    } a = {fa}, b = {un}, d = {cl};
    put2(c, OP_POLY_OFFSET, a.u, b.u, d.u);
}

/* OP_STENCIL: words = {what (0 mask, 1 ref, 2 value mask), face, value} */
static void nvnCommandBufferSetStencilMask(O2nNvnCmd *c, int face, int m)
{
    put2(c, OP_STENCIL, 0, (uint32_t)face, (uint32_t)m);
}

static void nvnCommandBufferSetStencilRef(O2nNvnCmd *c, int face, int v)
{
    put2(c, OP_STENCIL, 1, (uint32_t)face, (uint32_t)v);
}

static void nvnCommandBufferSetStencilValueMask(O2nNvnCmd *c, int face, int m)
{
    put2(c, OP_STENCIL, 2, (uint32_t)face, (uint32_t)m);
}

static void nvnCommandBufferReportCounter(O2nNvnCmd *c, int type, uint64_t addr)
{
    static bool noted;
    RecBuffer *r = PUT(c, OP_COUNTER, RecBuffer);
    if (r) {
        r->stage = (uint32_t)type;
        r->slot = 0;
        r->addr = game_buf_addr(addr, 16, "ReportCounter destination", &noted);
        r->size = 0;
    }
}

/* The same record with slot 1: reset the counter instead of reporting it. */
static void nvnCommandBufferResetCounter(O2nNvnCmd *c, int type)
{
    RecBuffer *r = PUT(c, OP_COUNTER, RecBuffer);
    if (r) {
        r->stage = (uint32_t)type;
        r->slot = 1;
        r->addr = 0;
        r->size = 0;
    }
}

static void unsupported(O2nNvnCmd *c, uint32_t what)
{
    put2(c, OP_UNSUPPORTED, what, 0, 0);
}


static void nvnCommandBufferBeginTransformFeedback(O2nNvnCmd *c, uint64_t a)
{
    (void)a;
    unsupported(c, U_XFB_BEGIN);
}

static void nvnCommandBufferEndTransformFeedback(O2nNvnCmd *c, uint64_t a)
{
    (void)a;
    unsupported(c, U_XFB_END);
}

static void nvnCommandBufferBindTransformFeedbackBuffer(O2nNvnCmd *c, int i, uint64_t a, size_t n)
{
    (void)i;
    (void)a;
    (void)n;
    unsupported(c, U_XFB_BIND);
}

static void nvnCommandBufferDrawTransformFeedback(O2nNvnCmd *c, int m, uint64_t a)
{
    (void)m;
    (void)a;
    unsupported(c, U_XFB_DRAW);
}

/* --- more command buffer commands -------------------------------------------------------- */

/* NVNbufferRange */
typedef struct {
    uint64_t addr, size;
} NvnBufferRange;

#define NB(x) (((uint32_t)(x) & 0xFFu) != 0)

static void nvnCommandBufferBindUniformBuffers(O2nNvnCmd *c, int st, int first, int n,
                                               const NvnBufferRange *r)
{
    for (int i = 0; r && i < n; i++) {
        put_buffer(c, OP_UBO, st, first + i, r[i].addr, (size_t)r[i].size);
    }
}

static void nvnCommandBufferBindStorageBuffers(O2nNvnCmd *c, int st, int first, int n,
                                               const NvnBufferRange *r)
{
    for (int i = 0; r && i < n; i++) {
        put_buffer(c, OP_SSBO, st, first + i, r[i].addr, (size_t)r[i].size);
    }
}

static void nvnCommandBufferBindVertexBuffers(O2nNvnCmd *c, int first, int n,
                                              const NvnBufferRange *r)
{
    for (int i = 0; r && i < n; i++) {
        put_buffer(c, OP_VBUF, 0, first + i, r[i].addr, (size_t)r[i].size);
    }
}

static void nvnCommandBufferBindTextures(O2nNvnCmd *c, int st, int first, int n, const uint64_t *h)
{
    for (int i = 0; h && i < n; i++) {
        put_handle(c, OP_TEXTURE, st, first + i, h[i]);
    }
}

/* NVN2 deferred binds and pushes: the arguments of the plain calls, but the
   handles, buffer ranges or constants are read at submit, not when they are
   recorded. The Switch 2 driver reads them in nvnQueueSubmitCommands, so a
   game may rewrite them right after a submit. Each record keeps the game's
   address (RecDefer) and the records of one call begin a piece, where
   defer_snapshot finds them. */
static void *put_defer(O2nNvnCmd *c, uint32_t op, size_t payload, size_t at, size_t n,
                       const void *src)
{
    __atomic_store_n(&g_defer_used, true, __ATOMIC_RELAXED);
    RecDefer *d = o2n_nvn_cmd_put(c, OP_DEFER, (uint32_t)(sizeof(RecDefer) + payload));
    if (!d) {
        return NULL;
    }
    d->op = op;
    d->at = (uint16_t)at;
    d->n = (uint16_t)n;
    d->src = (uint64_t)(uintptr_t)src;
    o2n_memset(d + 1, 0, payload);
    return d + 1;
}

static void bind_handles_deferred(O2nNvnCmd *c, uint32_t op, int st, int first, int n,
                                  const uint64_t *h)
{
    o2n_nvn_cmd_split(c);
    for (int i = 0; h && i < n; i++) {
        RecHandle *r = put_defer(c, op, sizeof(RecHandle), 8, 8, &h[i]);
        if (!r) {
            return;
        }
        r->stage = (uint32_t)st;
        r->slot = (uint32_t)(first + i);
    }
}

static void bind_buffers_deferred(O2nNvnCmd *c, uint32_t op, int st, int first, int n,
                                  const NvnBufferRange *b)
{
    o2n_nvn_cmd_split(c);
    for (int i = 0; b && i < n; i++) {
        RecBuffer *r = put_defer(c, op, sizeof(RecBuffer), 8, 16, &b[i]); /* addr, size */
        if (!r) {
            return;
        }
        r->stage = (uint32_t)st;
        r->slot = (uint32_t)(first + i);
    }
}

static void nvnCommandBufferBindTexturesDeferred(O2nNvnCmd *c, int st, int first, int n,
                                                 const uint64_t *h)
{
    bind_handles_deferred(c, OP_TEXTURE, st, first, n, h);
}

static void nvnCommandBufferBindImagesDeferred(O2nNvnCmd *c, int st, int first, int n,
                                               const uint64_t *h)
{
    bind_handles_deferred(c, OP_IMAGE, st, first, n, h);
}

static void nvnCommandBufferBindSeparateTexturesDeferred(O2nNvnCmd *c, int st, int first, int n,
                                                         const uint64_t *h)
{
    bind_handles_deferred(c, OP_SEP_TEXTURE, st, first, n, h);
}

static void nvnCommandBufferBindSeparateSamplersDeferred(O2nNvnCmd *c, int st, int first, int n,
                                                         const uint64_t *h)
{
    bind_handles_deferred(c, OP_SEP_SAMPLER, st, first, n, h);
}

static void nvnCommandBufferBindUniformBuffersDeferred(O2nNvnCmd *c, int st, int first, int n,
                                                       const NvnBufferRange *b)
{
    bind_buffers_deferred(c, OP_UBO, st, first, n, b);
}

static void nvnCommandBufferBindStorageBuffersDeferred(O2nNvnCmd *c, int st, int first, int n,
                                                       const NvnBufferRange *b)
{
    bind_buffers_deferred(c, OP_SSBO, st, first, n, b);
}

/* At submit, on the game's thread: the game's values as they are now. Only
   the first records of each piece are read. */
static void defer_snapshot(uint64_t handle)
{
    static bool noted[2];
    const uint64_t *e = (const uint64_t *)(uintptr_t)handle;
    for (uint32_t steps = 0; e && !((uintptr_t)e & 7) && steps < O2N_NVN_WALK_MAX_ENTRIES;
         steps++) {
        uint64_t v = *e;
        uint8_t *p = (uint8_t *)(uintptr_t)((v & O2N_NVN_CTL_ADDR_MASK) << 3);
        if (v >> 62 == O2N_NVN_CTL_LINK) {
            e = (const uint64_t *)p;
            continue;
        }
        if (v >> 62 != O2N_NVN_CTL_PIECE) {
            return; /* the end */
        }
        const uint8_t *end = p + (((v >> 44) & O2N_NVN_CTL_LEN_MASK) << 3);
        while (p + 8 + sizeof(RecDefer) <= end) {
            const uint32_t *rh = (const uint32_t *)p;
            RecDefer *d = (RecDefer *)(p + 8);
            if (rh[0] != OP_DEFER || rh[1] > (size_t)(end - p) ||
                rh[1] < 8 + sizeof(RecDefer) + d->at + d->n) {
                break;
            }
            uint8_t *pl = (uint8_t *)(d + 1);
            o2n_memcpy(pl + d->at, (const void *)(uintptr_t)d->src, d->n);
            if (d->op == OP_UBO || d->op == OP_SSBO) {
                RecBuffer *b = (RecBuffer *)pl;
                uint32_t k = d->op == OP_SSBO;
                b->addr = game_buf_addr(b->addr, b->size,
                                        k ? "deferred storage buffer bind"
                                          : "deferred uniform buffer bind",
                                        &noted[k]);
            }
            p += rh[1];
        }
        e++;
    }
}

static void nvnCommandBufferBindImages(O2nNvnCmd *c, int st, int first, int n, const uint64_t *h)
{
    for (int i = 0; h && i < n; i++) {
        put_handle(c, OP_IMAGE, st, first + i, h[i]);
    }
}

static void nvnCommandBufferBindTransformFeedbackBuffers(O2nNvnCmd *c, int first, int n,
                                                         const NvnBufferRange *r)
{
    (void)first;
    (void)n;
    (void)r;
    unsupported(c, U_XFB_BIND);
}

static void nvnCommandBufferPauseTransformFeedback(O2nNvnCmd *c, uint64_t a)
{
    (void)a;
    unsupported(c, U_XFB_PAUSE);
}

static void nvnCommandBufferResumeTransformFeedback(O2nNvnCmd *c, uint64_t a)
{
    (void)a;
    unsupported(c, U_XFB_RESUME);
}

/* Separate textures and samplers: the replay keeps them as the driver keeps
   them, in its bank 2 tables (nvn_dk.c c2_word), and makes a shader's
   handles from those where the shader pairs them. */
static void nvnCommandBufferBindSeparateTexture(O2nNvnCmd *c, int st, int i, uint64_t h)
{
    put_handle(c, OP_SEP_TEXTURE, st, i, h);
}

static void nvnCommandBufferBindSeparateSampler(O2nNvnCmd *c, int st, int i, uint64_t h)
{
    put_handle(c, OP_SEP_SAMPLER, st, i, h);
}

static void nvnCommandBufferBindSeparateTextures(O2nNvnCmd *c, int st, int first, int n,
                                                 const uint64_t *h)
{
    for (int i = 0; h && i < n; i++) {
        put_handle(c, OP_SEP_TEXTURE, st, first + i, h[i]);
    }
}

static void nvnCommandBufferBindSeparateSamplers(O2nNvnCmd *c, int st, int first, int n,
                                                 const uint64_t *h)
{
    for (int i = 0; h && i < n; i++) {
        put_handle(c, OP_SEP_SAMPLER, st, first + i, h[i]);
    }
}

static void nvnCommandBufferDrawTexture(O2nNvnCmd *c, uint64_t h, const float *dst,
                                        const float *src)
{
    (void)h;
    (void)dst;
    (void)src;
    unsupported(c, U_DRAW_TEXTURE);
}

static void nvnCommandBufferSetProgramSubroutines(O2nNvnCmd *c, const NvnProg *p, int st,
                                                  int first, int n, const int *v)
{
    (void)p;
    (void)st;
    (void)first;
    (void)n;
    (void)v;
    unsupported(c, U_SUBROUTINES);
}

/* An OP_STATE record: kind, then n words. */
static void put_state(O2nNvnCmd *c, uint32_t kind, int n, const void *v)
{
    if (n < 0 || n > 31) {
        return;
    }
    RecWords *r = o2n_nvn_cmd_put(c, OP_STATE, 8 + 4 + (uint32_t)n * 4);
    if (!r) {
        return;
    }
    r->n = (uint32_t)n + 1;
    r->reserved = 0;
    r->words[0] = kind;
    if (n) {
        o2n_memcpy(&r->words[1], v, (size_t)n * 4);
    }
}

static void put_state1(O2nNvnCmd *c, uint32_t kind, uint32_t v)
{
    put_state(c, kind, 1, &v);
}

static void put_statef(O2nNvnCmd *c, uint32_t kind, float f)
{
    put_state(c, kind, 1, &f);
}

static void nvnCommandBufferSetAlphaRef(O2nNvnCmd *c, float ref)
{
    put_statef(c, ST_ALPHA_REF, ref);
}

static void nvnCommandBufferSetBlendColor(O2nNvnCmd *c, const float *rgba)
{
    if (rgba) {
        put_state(c, ST_BLEND_COLOR, 4, rgba);
    }
}

static void nvnCommandBufferSetLineWidth(O2nNvnCmd *c, float w)
{
    put_statef(c, ST_LINE_WIDTH, w);
}

static void nvnCommandBufferSetPointSize(O2nNvnCmd *c, float s)
{
    put_statef(c, ST_POINT_SIZE, s);
}

static void nvnCommandBufferSetSampleMask(O2nNvnCmd *c, int m)
{
    put_state1(c, ST_SAMPLE_MASK, (uint32_t)m);
}

static void nvnCommandBufferSetConservativeRasterEnable(O2nNvnCmd *c, uint32_t e)
{
    put_state1(c, ST_CONSERVATIVE, NB(e));
}

static void nvnCommandBufferSetConservativeRasterDilate(O2nNvnCmd *c, float d)
{
    put_statef(c, ST_DILATE, d);
}

static void nvnCommandBufferSetSubpixelPrecisionBias(O2nNvnCmd *c, int x, int y)
{
    uint32_t v[2] = {(uint32_t)x, (uint32_t)y};
    put_state(c, ST_SUBPIXEL_BIAS, 2, v);
}

static void nvnCommandBufferSetDepthClamp(O2nNvnCmd *c, uint32_t e)
{
    put_state1(c, ST_DEPTH_CLAMP, NB(e));
}

/* NVN2: which vertex of a primitive gives its flat-shaded values, 0 the
   first, 1 the last. The console's driver writes the mode into the 3D class's
   SET_PROVOKING_VERTEX (method 0x1684; nxnative), the same encoding as
   deko3d's DkProvokingVertex, which keeps it in the rasterizer state
   (nvn_dk.c rast_bind). */
static void nvnCommandBufferSetProvokingVertexMode(O2nNvnCmd *c, int mode)
{
    NOTE_ONCE("NVN: SetProvokingVertexMode %d (the %s vertex) first set", mode,
              mode ? "last" : "first");
    put_state1(c, ST_PROVOKING, mode != 0);
}

static void nvnCommandBufferSetOuterTessellationLevels(O2nNvnCmd *c, const float *l)
{
    if (l) {
        put_state(c, ST_TESS_OUTER, 4, l);
    }
}

static void nvnCommandBufferSetInnerTessellationLevels(O2nNvnCmd *c, const float *l)
{
    if (l) {
        put_state(c, ST_TESS_INNER, 2, l);
    }
}

static void nvnCommandBufferBindCoverageModulationTable(O2nNvnCmd *c, const float *t)
{
    if (t) {
        put_state(c, ST_COVERAGE_TABLE, 16, t);
    }
}

/* NVNviewportSwizzle: x, y, z, w per viewport, the values deko3d's. */
static void nvnCommandBufferSetViewportSwizzles(O2nNvnCmd *c, int first, int n, const int *sw)
{
    if (first < 0 || n <= 0 || first + n > 16 || !sw) {
        return;
    }
    uint32_t v[2 + 16];
    v[0] = (uint32_t)first;
    v[1] = (uint32_t)n;
    for (int i = 0; i < n; i++) {
        v[2 + i] = (uint32_t)(sw[4 * i] & 7) | (uint32_t)(sw[4 * i + 1] & 7) << 8 |
                   (uint32_t)(sw[4 * i + 2] & 7) << 16 | (uint32_t)(sw[4 * i + 3] & 7) << 24;
    }
    put_state(c, ST_VIEWPORT_SWIZZLE, 2 + n, v);
}

static void nvnCommandBufferSetRenderEnable(O2nNvnCmd *c, uint32_t e)
{
    put_state1(c, ST_RENDER_ENABLE, NB(e));
}

/* Draws while the 64-bit values at a and a + 16 (two counter reports) are
   equal (mode 0) or not equal (mode 1): the 3D engine's render condition
   (nvn_dk.c ST_RENDER_COND). The Switch 1 driver writes the same: address
   and mode 3 or 4 at method 0x554, nothing for other modes. SetRenderEnable
   takes it off. */
static void nvnCommandBufferSetRenderEnableConditional(O2nNvnCmd *c, int mode, uint64_t a)
{
    static bool noted;
    uint64_t g = game_buf_addr(a, 32, "conditional render's counters", &noted);
    if (!g || (mode != 0 && mode != 1)) {
        unsupported(c, U_CONDITIONAL);
        return;
    }
    NOTE_ONCE("NVN: SetRenderEnableConditional first set: mode %d (draw while the counters "
              "are %s), counters at 0x%lx, GPU 0x%lx",
              mode, mode ? "not equal" : "equal", (unsigned long)a, (unsigned long)g);
    uint32_t v[3] = {(uint32_t)mode, (uint32_t)g, (uint32_t)(g >> 32)};
    put_state(c, ST_RENDER_COND, 3, v);
}

/* NVN2 (no prototypes known; modelled on SetRenderEnable and its
   conditional form). */
static void nvnCommandBufferSetComputeEnable(O2nNvnCmd *c, uint32_t e)
{
    put_state1(c, ST_COMPUTE_ENABLE, NB(e));
}

static void nvnCommandBufferSetCopyEnable(O2nNvnCmd *c, uint32_t e)
{
    put_state1(c, ST_COPY_ENABLE, NB(e));
}

static void nvnCommandBufferSetComputeEnableConditional(O2nNvnCmd *c, int mode, uint64_t a)
{
    (void)mode;
    (void)a;
    unsupported(c, U_CONDITIONAL);
}

static void nvnCommandBufferSetCopyEnableConditional(O2nNvnCmd *c, int mode, uint64_t a)
{
    (void)mode;
    (void)a;
    unsupported(c, U_CONDITIONAL);
}

static void nvnCommandBufferDiscardColor(O2nNvnCmd *c, int i)
{
    put_state1(c, ST_DISCARD_COLOR, (uint32_t)i);
}

static void nvnCommandBufferDiscardDepthStencil(O2nNvnCmd *c)
{
    put_state(c, ST_DISCARD_DS, 0, NULL);
}

static void nvnCommandBufferResolveDepthBuffer(O2nNvnCmd *c)
{
    put_state(c, ST_RESOLVE_DEPTH, 0, NULL);
}

/* The clear value goes to the GPU as raw words, read by the target's format:
   ClearColor's floats and these integers take the same record. */
static void nvnCommandBufferClearColori(O2nNvnCmd *c, int index, const int *rgba, int mask)
{
    if (rgba) {
        nvnCommandBufferClearColor(c, index, (const float *)rgba, mask);
    }
}

static void nvnCommandBufferClearColorui(O2nNvnCmd *c, int index, const uint32_t *rgba, int mask)
{
    if (rgba) {
        nvnCommandBufferClearColor(c, index, (const float *)rgba, mask);
    }
}

static void clear_tex(O2nNvnCmd *c, const NvnTex *t, const NvnView *v, const NvnCopyRegion *rg,
                      const void *rgba, int mask)
{
    if (!rg || !rgba) {
        return;
    }
    pkg_tex_write(t, "a texture clear");
    RecClearTex *r = PUT(c, OP_CLEAR_TEX, RecClearTex);
    if (!r) {
        return;
    }
    target(&r->dst, t, v);
    o2n_memcpy(&r->r, rg, sizeof(r->r));
    r->mask = (uint32_t)mask;
    r->reserved = 0;
    o2n_memcpy(r->rgba, rgba, 16);
}

static void nvnCommandBufferClearTexture(O2nNvnCmd *c, const NvnTex *t, const NvnView *v,
                                         const NvnCopyRegion *rg, const float *rgba, int mask)
{
    clear_tex(c, t, v, rg, rgba, mask);
}

static void nvnCommandBufferClearTexturei(O2nNvnCmd *c, const NvnTex *t, const NvnView *v,
                                          const NvnCopyRegion *rg, const int *rgba, int mask)
{
    clear_tex(c, t, v, rg, rgba, mask);
}

static void nvnCommandBufferClearTextureui(O2nNvnCmd *c, const NvnTex *t, const NvnView *v,
                                           const NvnCopyRegion *rg, const uint32_t *rgba, int mask)
{
    clear_tex(c, t, v, rg, rgba, mask);
}

static void nvnCommandBufferClearBuffer(O2nNvnCmd *c, uint64_t dst, size_t n, uint32_t value)
{
    static bool noted;
    dst = game_buf_addr(dst, n, "ClearBuffer destination", &noted);
    pkg_copy(dst, n);
    raw_copy(dst, n);
    RecClearBuf *r = PUT(c, OP_CLEAR_BUF, RecClearBuf);
    if (r) {
        r->dst = dst;
        r->size = n;
        r->value = value;
        r->reserved = 0;
    }
}

static void nvnCommandBufferDispatchComputeIndirect(O2nNvnCmd *c, uint64_t a)
{
    static bool noted;
    RecBuffer *r = PUT(c, OP_DISPATCH_INDIRECT, RecBuffer);
    if (r) {
        r->stage = NVN_STAGE_COMPUTE;
        r->slot = 0;
        r->addr = game_buf_addr(a, 12, "indirect dispatch's arguments", &noted);
        r->size = 12;
    }
}

static void nvnCommandBufferReportValue(O2nNvnCmd *c, uint32_t value, uint64_t a)
{
    static bool noted;
    RecBuffer *r = PUT(c, OP_REPORT_VALUE, RecBuffer);
    if (r) {
        r->stage = 0;
        r->slot = value;
        r->addr = game_buf_addr(a, 4, "ReportValue destination", &noted);
        r->size = 4;
    }
}

/* Inline update of a uniform buffer, ordered with the draws around it. A
   large update is split into records the recorder can hold. */
static void nvnCommandBufferUpdateUniformBuffer(O2nNvnCmd *c, uint64_t ubo, size_t ubo_size,
                                                int64_t off, size_t n, const void *data)
{
    if (!data || off < 0 || ubo_size > 0x10000 || (uint64_t)off + n > ubo_size) {
        ONCE("NVN: a uniform buffer update outside its buffer (offset 0x%lx, 0x%lx bytes, "
             "buffer 0x%lx); skipped",
             (unsigned long)off, (unsigned long)n, (unsigned long)ubo_size);
        return;
    }
    static bool noted;
    ubo = game_buf_addr(ubo, ubo_size, "UpdateUniformBuffer's buffer", &noted);
    const uint8_t *d = data;
    const size_t chunk = 0x7000; /* deko3d pushes at most 0x7FFC bytes at a time */
    for (size_t done = 0; done < n; done += chunk) {
        size_t k = n - done < chunk ? n - done : chunk;
        RecUpdateUbo *r = o2n_nvn_cmd_put(c, OP_UPDATE_UBO, sizeof(RecUpdateUbo) + (uint32_t)k);
        if (!r) {
            return;
        }
        r->ubo = ubo;
        r->ubo_size = (uint32_t)ubo_size;
        r->off = (uint32_t)((uint64_t)off + done);
        r->size = (uint32_t)k;
        r->reserved = 0;
        o2n_memcpy(r->data, d + done, k);
    }
}

static void resolve(O2nNvnCmd *c, const NvnTex *s, const NvnView *sv, const NvnTex *d,
                    const NvnView *dv)
{
    pkg_tex_write(d, "a multisample resolve");
    RecResolve *r = PUT(c, OP_RESOLVE, RecResolve);
    if (r) {
        target(&r->src, s, sv);
        target(&r->dst, d, dv);
    }
}

static void nvnCommandBufferDownsample(O2nNvnCmd *c, const NvnTex *s, const NvnTex *d)
{
    resolve(c, s, NULL, d, NULL);
}

static void nvnCommandBufferDownsampleTextureView(O2nNvnCmd *c, const NvnTex *s, const NvnView *sv,
                                                  const NvnTex *d, const NvnView *dv)
{
    resolve(c, s, sv, d, dv);
}

/* The tiled variants resolve inside the tiled cache on the console; here
   the same resolve, after the pass. */
static void nvnCommandBufferTiledDownsample(O2nNvnCmd *c, const NvnTex *s, const NvnTex *d)
{
    resolve(c, s, NULL, d, NULL);
}

static void nvnCommandBufferTiledDownsampleTextureView(O2nNvnCmd *c, const NvnTex *s,
                                                       const NvnView *sv, const NvnTex *d,
                                                       const NvnView *dv)
{
    resolve(c, s, sv, d, dv);
}

static void multi_draw(O2nNvnCmd *c, int pr, uint32_t type, uint64_t ib, uint64_t ind,
                       uint64_t count, int max, int64_t stride)
{
    static bool noted[3];
    RecMultiDraw *r = PUT(c, OP_MULTI_DRAW_COUNT, RecMultiDraw);
    if (r) {
        r->prim = (uint32_t)pr;
        r->type = type;
        /* type ~0: no index buffer (arrays); the index bytes from the first
           256 draws' arguments otherwise. */
        uint32_t nd = max > 0 ? (max < 256 ? (uint32_t)max : 256u) : 1u;
        r->ib = game_idx_addr(ib,
                              type == ~0u ? 1
                                          : ind_idx_bytes(ib, ind, (int)type, nd,
                                                          stride > 0 ? (uint64_t)stride : 20),
                              "multi-draw's index buffer", &noted[0]);
        r->indirect = game_buf_addr(ind, 16, "multi-draw's arguments", &noted[1]);
        r->count = game_buf_addr(count, 4, "multi-draw's count", &noted[2]);
        r->max = max > 0 ? (uint32_t)max : 0;
        r->stride = stride > 0 ? (uint32_t)stride : 0;
    }
}

static void nvnCommandBufferMultiDrawArraysIndirectCount(O2nNvnCmd *c, int pr, uint64_t ind,
                                                         uint64_t count, int max, int64_t stride)
{
    multi_draw(c, pr, ~0u, 0, ind, count, max, stride);
}

static void nvnCommandBufferMultiDrawElementsIndirectCount(O2nNvnCmd *c, int pr, int it,
                                                           uint64_t ib, uint64_t ind,
                                                           uint64_t count, int max, int64_t stride)
{
    multi_draw(c, pr, (uint32_t)it, ib, ind, count, max, stride);
}

/* NVNevent: a 32-bit value in a pool, signalled and waited for by the GPU
   (semaphores) or the CPU. */
static uint64_t event_gpu(const NvnEvent *e)
{
    if (!e || e->magic != NVN_EVENT_MAGIC) {
        ONCE("NVN: a GPU signal or wait on an uninitialized event; skipped");
        return 0;
    }
    uint64_t a = data_addr(e->pool, e->off, 4, false);
    if (!a) {
        ONCE("NVN: an event's memory has no GPU address; its signals and waits are skipped");
    }
    return a;
}

/* Event waits keep the game's mode: an exact value (mode 0) is waited for
   exactly, as the Switch 2 driver does (GPFIFO acquire 0x1001). A game may
   reset its events to 0xFFFFFFFF each frame and then signal counter values
   0, 1, 2 ... from one queue to another; a wait for a value or later would
   pass on the previous frame's values. */
static void nvnCommandBufferSignalEvent(O2nNvnCmd *c, const NvnEvent *e, int mode, int loc,
                                        int flags, uint32_t value)
{
    (void)flags;
    uint64_t a = event_gpu(e);
    if (!a) {
        return;
    }
    RecEvent *r = PUT(c, OP_EVENT, RecEvent);
    if (r) {
        *r = (RecEvent){a, 0, (uint32_t)mode, (uint32_t)loc, value};
    }
}

static void nvnCommandBufferWaitEvent(O2nNvnCmd *c, const NvnEvent *e, int mode, uint32_t value)
{
    uint64_t a = event_gpu(e);
    if (!a) {
        return;
    }
    RecEvent *r = PUT(c, OP_EVENT, RecEvent);
    if (r) {
        *r = (RecEvent){a, 1, (uint32_t)mode, 0, value};
    }
}

static void nvnCommandBufferCallCommands(O2nNvnCmd *c, int n, const uint64_t *h)
{
    for (int i = 0; h && i < n; i++) {
        if (!o2n_nvn_cmd_call(c, h[i])) {
            ONCE("NVN: CallCommands: handle 0x%lx could not be called (a bad list or no control "
                 "memory)",
                 (unsigned long)h[i]);
        }
    }
}

static void nvnCommandBufferCopyCommands(O2nNvnCmd *c, int n, const uint64_t *h)
{
    for (int i = 0; h && i < n; i++) {
        if (!o2n_nvn_cmd_copy(c, h[i], OP_DEFER)) {
            ONCE("NVN: CopyCommands: handle 0x%lx could not be copied (a bad list or no command "
                 "memory)",
                 (unsigned long)h[i]);
        }
    }
}

static size_t nvnCommandBufferGetCommandMemorySize(const O2nNvnCmd *c)
{
    return (size_t)c->cmd_size;
}

static size_t nvnCommandBufferGetControlMemorySize(const O2nNvnCmd *c)
{
    return (size_t)c->ctl_size;
}

static size_t nvnCommandBufferGetCommandMemoryFree(const O2nNvnCmd *c)
{
    return o2n_nvn_cmd_command_free(c);
}

static size_t nvnCommandBufferGetControlMemoryFree(const O2nNvnCmd *c)
{
    return o2n_nvn_cmd_control_free(c);
}

static int64_t nvnCommandBufferGetCopyRowStride(const O2nNvnCmd *c)
{
    return c->copy_row;
}

static int64_t nvnCommandBufferGetCopyImageStride(const O2nNvnCmd *c)
{
    return c->copy_image;
}

static O2nNvnMemCb nvnCommandBufferGetMemoryCallback(const O2nNvnCmd *c)
{
    return c->cb;
}

static void *nvnCommandBufferGetMemoryCallbackData(const O2nNvnCmd *c)
{
    return c->cb_data;
}

static bool nvnCommandBufferIsRecording(const O2nNvnCmd *c)
{
    return c->recording != 0;
}

/* NVN2 (no prototypes known): the recorder always calls the memory
   callback when memory runs out, as without these. */
static void nvnCommandBufferSetCommandMemoryCallbackEnabled(O2nNvnCmd *c, uint32_t e)
{
    (void)c;
    if (!NB(e)) {
        NOTE_ONCE("NVN: the command memory callback was turned off; the recorder still calls it");
    }
}

static void nvnCommandBufferSetControlMemoryCallbackEnabled(O2nNvnCmd *c, uint32_t e)
{
    (void)c;
    if (!NB(e)) {
        NOTE_ONCE("NVN: the control memory callback was turned off; the recorder still calls it");
    }
}

/* --- more device, queue, memory pool and event calls ---------------------------------------- */

static uint64_t nvnDeviceGetTexelFetchHandle(const NvnDev *d, int id)
{
    (void)d;
    return (uint64_t)(uint32_t)id;
}

/* The two halves of a combined handle (nvnDeviceGetTextureHandle). */
static uint64_t nvnDeviceGetSeparateTextureHandle(const NvnDev *d, int id)
{
    (void)d;
    return (uint64_t)(uint32_t)id;
}

static uint64_t nvnDeviceGetSeparateSamplerHandle(const NvnDev *d, int id)
{
    (void)d;
    return (uint64_t)(uint32_t)id << 20;
}

/* The CPU's clock: the GPU's timer is not readable here, but both count
   from the same moment (the frame pacing summary's GPU clock line). */
static uint64_t nvnDeviceGetCurrentTimestampInNanoseconds(const NvnDev *d)
{
    (void)d;
    return armTicksToNs(armGetSystemTick());
}

/* NVNcounterData: counter, then timestamp. With gpu_timestamps ns a report
   is converted in place once its submit is done; raw ones are converted
   here (614.4 ticks a microsecond). */
static uint64_t nvnDeviceGetTimestampInNanoseconds(const NvnDev *d, const uint64_t *data)
{
    (void)d;
    if (!data) {
        return 0;
    }
    uint64_t t = data[1];
    if (o2n_nvn_ts_mode() == O2N_TS_RAW) {
        t = t / 384 * 625 + t % 384 * 625 / 384;
    }
    if (tls_self() == __atomic_load_n(&g_nvn_feed.win_tls, __ATOMIC_RELAXED)) {
        frame_time_gpu(t);
    }
    return t;
}

static void nvnDeviceInstallDebugCallback(NvnDev *d, void *cb, void *user, uint32_t enable)
{
    (void)d;
    (void)cb;
    (void)user;
    (void)enable;
    NOTE_ONCE("NVN: a debug callback was installed; there is no debug layer here, so it is never "
              "called");
}

static int nvnDeviceGenerateDebugDomainId(const NvnDev *d, const char *name)
{
    (void)d;
    (void)name;
    static int next;
    return __atomic_add_fetch(&next, 1, __ATOMIC_RELAXED);
}

static bool nvnDeviceIsExternalDebuggerAttached(const NvnDev *d)
{
    (void)d;
    return false;
}

static void nvnDeviceSetIntermediateShaderCache(NvnDev *d, int n)
{
    (void)d;
    (void)n;
}

static void nvnDeviceWalkDebugDatabase(const NvnDev *d, int type, void *cb, void *user)
{
    (void)d;
    (void)type;
    (void)cb;
    (void)user;
    NOTE_ONCE("NVN: WalkDebugDatabase: there is no debug database here; the callback is not "
              "called");
}

/* No zero-bandwidth clear table here: nothing is registered, clears with
   any value still work. */
static bool fast_clear_none(void)
{
    NOTE_ONCE("NVN: fast clear values are not registered on the Switch 1 backend (clears with "
              "any value still work)");
    return false;
}

static bool nvnDeviceRegisterFastClearColor(NvnDev *d, const float *c, int f)
{
    (void)d;
    (void)c;
    (void)f;
    return fast_clear_none();
}

static bool nvnDeviceRegisterFastClearColori(NvnDev *d, const int *c, int f)
{
    (void)d;
    (void)c;
    (void)f;
    return fast_clear_none();
}

static bool nvnDeviceRegisterFastClearColorui(NvnDev *d, const uint32_t *c, int f)
{
    (void)d;
    (void)c;
    (void)f;
    return fast_clear_none();
}

static bool nvnDeviceRegisterFastClearDepth(NvnDev *d, float z)
{
    (void)d;
    (void)z;
    return fast_clear_none();
}

static bool nvnDeviceRegisterFastClearStencil(NvnDev *d, int s)
{
    (void)d;
    (void)s;
    return fast_clear_none();
}

/* NVNqueueGetErrorResult: 0 no error, 1 an unknown GPU error. The error
   info is not filled in (its layout is not known). */
static int nvnQueueGetError(NvnQueue *q, void *info)
{
    (void)info;
    if (!queue_ok(q)) {
        return 0;
    }
    return __atomic_load_n(&g_nvn.queues[q->slot - 1].in_error, __ATOMIC_ACQUIRE) ? 1 : 0;
}

static size_t queue_mem_used(void)
{
    NOTE_ONCE("NVN: queue memory use is not counted (the queues keep their own command rings); "
              "0 returned");
    return 0;
}

static size_t nvnQueueGetTotalCommandMemoryUsed(NvnQueue *q)
{
    (void)q;
    return queue_mem_used();
}

static size_t nvnQueueGetTotalComputeMemoryUsed(NvnQueue *q)
{
    (void)q;
    return queue_mem_used();
}

static size_t nvnQueueGetTotalControlMemoryUsed(NvnQueue *q)
{
    (void)q;
    return queue_mem_used();
}

static void nvnQueueResetMemoryUsageCounts(NvnQueue *q)
{
    (void)q;
}

/* Virtual pools: the GPU pages are mapped on the service thread
   (nvn_vpool.c). Requests go over in batches; the first refused one ends the
   call with false, the ones before it stay done. */
#define VMAP_BATCH 16
static bool nvnMemoryPoolMapVirtual(NvnPool *p, int n, const void *req)
{
    FIRST("nvnMemoryPoolMapVirtual");
    NvnPoolHost *h = pool_host(p);
    if (!h || !(p->flags & NVN_POOL_VIRTUAL) || n < 0 || (n && !req)) {
        ONCE("NVN: MapVirtual on pool %u (flags 0x%x, %d requests), which is no virtual memory "
             "pool; refused",
             p ? p->slot : 0, p ? p->flags : 0, n);
        return false;
    }
    const NvnMapRequest *r = req;
    NvnVmapReq q[VMAP_BATCH];
    for (int i = 0; i < n;) {
        uint32_t k = 0;
        for (; k < VMAP_BATCH && i < n; k++, i++) {
            const NvnPool *ph = r[i].phys;
            if (ph && !pool_host(ph)) {
                ONCE("NVN: MapVirtual request %d names no memory pool; refused", i);
                return false;
            }
            q[k].pslot = ph ? ph->slot : 0;
            q[k].storage_class = r[i].storage_class;
            q[k].poff = r[i].poff;
            q[k].voff = r[i].voff;
            q[k].size = r[i].size;
        }
        NvnCall c = {.op = NC_VMAP, .a = {p->slot, k}, .p = {q}};
        if (rpc(&c) != 0) {
            return false;
        }
    }
    return true;
}

static bool nvnEventInitialize(NvnEvent *e, const NvnEventBuilder *b)
{
    FIRST("nvnEventInitialize");
    o2n_memset(e, 0, sizeof(*e));
    if (!b || !b->pool || b->pool->magic != NVN_POOL_MAGIC || b->off < 0 || !b->pool->mem ||
        (uint64_t)b->off + 4 > b->pool->size) {
        ONCE("NVN: an event without valid storage; not initialized");
        return false;
    }
    e->magic = NVN_EVENT_MAGIC;
    nvn_pool_mixed(pool_host(b->pool));
    e->pool = b->pool;
    e->off = b->off;
    return true;
}

static void nvnEventFinalize(NvnEvent *e)
{
    e->magic = 0;
}

static volatile uint32_t *event_cpu(const NvnEvent *e)
{
    if (!e || e->magic != NVN_EVENT_MAGIC) {
        return NULL;
    }
    return (volatile uint32_t *)(e->pool->mem + e->off);
}

static uint32_t nvnEventGetValue(const NvnEvent *e)
{
    volatile uint32_t *p = event_cpu(e);
    if (!p) {
        return 0;
    }
    cache_flush(e->pool, e->off, 4); /* lines cached before the GPU wrote */
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

/* NVNeventSignalMode: 0 write, 1 add. Earlier CPU writes are published
   first (release). */
static void nvnEventSignal(NvnEvent *e, int mode, uint32_t value)
{
    volatile uint32_t *p = event_cpu(e);
    if (!p) {
        return;
    }
    if (mode == 1) {
        __atomic_fetch_add(p, value, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(p, value, __ATOMIC_RELEASE);
    }
    cache_flush(e->pool, e->off, 4);
}

/* --- more texture calls ---------------------------------------------------------------- */

/* The bytes per block row and block rows of a region (the format's blocks). */
static bool region_rows(const NvnTex *t, const NvnView *v, const NvnCopyRegion *r, uint64_t *row,
                        uint32_t *rows, uint32_t *bh)
{
    uint32_t f = v && (v->set & NVN_VIEW_FORMAT) ? v->format : (t ? t->format : 0);
    const O2nNvnFormat *nf = o2n_nvn_format(f);
    uint32_t bw = 1, h = 1;
    uint32_t bpb = nf && nf->image ? o2n_dk_format_block(nf->image, &bw, &h) : 0;
    if (!bpb || !r || r->width <= 0 || r->height <= 0) {
        return false;
    }
    *row = ((uint64_t)r->width + bw - 1) / bw * bpb;
    *rows = (uint32_t)(((uint64_t)r->height + h - 1) / h);
    *bh = h;
    return true;
}

/* Strided texel access: the packed call when the strides are the packed
   ones, else one call per block row (each a copy of its own). */
static void texels_strided(const NvnTex *t, const NvnView *v, const NvnCopyRegion *r, uint8_t *data,
                           int64_t row_stride, int64_t img_stride, bool read)
{
    uint64_t prow;
    uint32_t rows, bh;
    if (!data || !region_rows(t, v, r, &prow, &rows, &bh)) {
        ONCE("NVN: a strided texel %s with a region or format it cannot size; skipped",
             read ? "read" : "write");
        return;
    }
    uint64_t rs = row_stride > 0 ? (uint64_t)row_stride : prow;
    uint64_t is = img_stride > 0 ? (uint64_t)img_stride : rs * rows;
    uint32_t depth = r->depth > 0 ? (uint32_t)r->depth : 1;
    if (rs == prow && (depth == 1 || is == prow * rows)) {
        if (read) {
            nvnTextureReadTexels(t, v, r, data);
        } else {
            nvnTextureWriteTexels(t, v, r, data);
        }
        return;
    }
    for (uint32_t z = 0; z < depth; z++) {
        for (uint32_t y = 0; y < rows; y++) {
            int32_t ty = r->y + (int32_t)(y * bh);
            int32_t th = r->height - (int32_t)(y * bh);
            NvnCopyRegion one = {r->x, ty, r->z + (int32_t)z, r->width,
                                 th < (int32_t)bh ? th : (int32_t)bh, 1};
            uint8_t *p = data + z * is + y * rs;
            if (read) {
                nvnTextureReadTexels(t, v, &one, p);
            } else {
                nvnTextureWriteTexels(t, v, &one, p);
            }
        }
    }
}

static void nvnTextureReadTexelsStrided(const NvnTex *t, const NvnView *v, const NvnCopyRegion *r,
                                        void *out, int64_t row_stride, int64_t img_stride)
{
    texels_strided(t, v, r, out, row_stride, img_stride, true);
}

static void nvnTextureWriteTexelsStrided(const NvnTex *t, const NvnView *v, const NvnCopyRegion *r,
                                         const void *src, int64_t row_stride, int64_t img_stride)
{
    texels_strided(t, v, r, (uint8_t *)(uintptr_t)src, row_stride, img_stride, false);
}

/* Byte offset of a view's first level and layer in the texture's storage
   (deko3d's layout): layers by the layer stride (the size over the layer
   count); levels by the size of the levels before it, as deko3d sizes them
   (exact for a level that starts a layout of its own; block heights that
   shrink between levels may not match). */
static int64_t view_offset(const NvnTex *t0, const NvnView *v)
{
    if (!v || !(v->set & (NVN_VIEW_LEVELS | NVN_VIEW_LAYERS))) {
        return 0;
    }
    ensure_device();
    NvnTex t = *t0;
    DkImageLayout l;
    if (!o2n_nvn_layout(&t, &l)) {
        return 0;
    }
    int64_t off = 0;
    uint32_t layers = t.target == NVN_TARGET_1D_ARRAY       ? (uint32_t)t.height
                      : t.target == NVN_TARGET_CUBEMAP       ? 6u
                      : t.target == NVN_TARGET_2D_ARRAY ||
                              t.target == NVN_TARGET_CUBEMAP_ARRAY ||
                              t.target == NVN_TARGET_2D_MULTISAMPLE_ARRAY
                          ? (uint32_t)t.depth
                          : 1u;
    if ((v->set & NVN_VIEW_LAYERS) && v->min_layer) {
        if (layers <= 1) {
            ONCE("NVN: a view offset for layer %u of a texture with no layers (target %u); "
                 "layer ignored",
                 v->min_layer, t.target);
        } else {
            off += (int64_t)(dkImageLayoutGetSize(&l) / layers) * v->min_layer;
        }
    }
    if ((v->set & NVN_VIEW_LEVELS) && v->base_level) {
        t.levels = v->base_level;
        if (layers > 1) {
            /* one layer's levels */
            if (t.target == NVN_TARGET_1D_ARRAY) {
                t.target = NVN_TARGET_1D;
                t.height = 1;
            } else {
                t.target = t.samples > 1 ? NVN_TARGET_2D_MULTISAMPLE : NVN_TARGET_2D;
                t.depth = 1;
            }
        }
        DkImageLayout lv;
        if (o2n_nvn_layout(&t, &lv)) {
            off += (int64_t)dkImageLayoutGetSize(&lv);
        }
    }
    return off;
}

static int64_t nvnTextureGetViewOffset(const NvnTex *t, const NvnView *v)
{
    return t && t->magic == NVN_TEX_MAGIC ? view_offset(t, v) : 0;
}

/* NVN2 (no prototype known; as nvnTextureGetViewOffset). */
static int64_t nvnTextureBuilderGetViewOffset(const NvnTexBuilder *b, const NvnView *v)
{
    NvnTex t;
    tex_from_builder(&t, b);
    return view_offset(&t, v);
}

/* --- more program and window calls ------------------------------------------------------- */

static bool nvnProgramSetSubroutineLinkage(NvnProg *p, int n, const void *maps)
{
    (void)p;
    (void)maps;
    ONCE("NVN: shader subroutine linkage (%d maps): the Switch 1 backend has no subroutines; "
         "failed",
         n);
    return false;
}

/* NVN2 program builders, modelled on nvnProgramSetShaders, whose shader data
   the builder keeps a pointer to until nvnProgramInitializeFromBuilder. The
   Switch 2 driver's builder keeps the device at +8, sample shading at +24,
   the shader count and array at +40 and +48 (the 16-byte NVNshaderData its
   nvnProgramSetShaders takes too), and debug data hashes (24-byte entries per
   stage, which it hands its shader setup as nvnProgramSetShadersExt's
   per-stage data; not applied here either), ray tracing modules and
   subroutine linkage after them. Games only use the calls, so this smaller
   layout fits in the game's builder. */
typedef struct {
    void *dev;
    const NvnShaderData *shaders;
    int32_t n;
    int32_t sample_shading;
} NvnProgBuilder;
_Static_assert(sizeof(NvnProgBuilder) <= 24, "NVNprogramBuilder");

static void nvnProgramBuilderSetDefaults(NvnProgBuilder *b)
{
    FIRST("nvnProgramBuilderSetDefaults (NVN2)");
    o2n_memset(b, 0, sizeof(*b));
}

static void nvnProgramBuilderSetDevice(NvnProgBuilder *b, void *d)
{
    b->dev = d;
}

static void *nvnProgramBuilderGetDevice(const NvnProgBuilder *b)
{
    return b->dev;
}

static void nvnProgramBuilderSetShaders(NvnProgBuilder *b, int n, const NvnShaderData *sd)
{
    b->shaders = sd;
    b->n = n;
}

static int nvnProgramBuilderGetShaderCount(const NvnProgBuilder *b)
{
    return b->n;
}

static const NvnShaderData *nvnProgramBuilderGetShaders(const NvnProgBuilder *b)
{
    return b->shaders;
}

static void nvnProgramBuilderSetSampleShading(NvnProgBuilder *b, int s)
{
    b->sample_shading = s;
}

static int nvnProgramBuilderGetSampleShading(const NvnProgBuilder *b)
{
    return b->sample_shading;
}

static bool nvnProgramInitializeFromBuilder(NvnProg *p, const NvnProgBuilder *b)
{
    FIRST("nvnProgramInitializeFromBuilder (NVN2)");
    if (!b || !nvnProgramInitialize(p, b->dev)) {
        return false;
    }
    if (b->n > 0 && b->shaders && !nvnProgramSetShaders(p, b->n, b->shaders)) {
        nvnProgramFinalize(p);
        return false;
    }
    return true;
}

/* NVN2: SetShaders with 24-byte elements (o2n/nvn_abi.h NvnShaderDataExt).
   The per-stage data behind ext is not known and not applied (logged once). */
static bool nvnProgramSetShadersExt(NvnProg *p, int n, const NvnShaderDataExt *se)
{
    FIRST("nvnProgramSetShadersExt");
    if (n < 0 || n > NVN_STAGES || (n && !se)) {
        O2N_ERR("NVN: nvnProgramSetShadersExt with %d stages", n);
        return false;
    }
    NvnShaderData sd[NVN_STAGES];
    for (int i = 0; i < n; i++) {
        sd[i] = se[i].sd;
        if (se[i].ext) {
            const uint64_t *x = se[i].ext;
            NOTE_ONCE("NVN: nvnProgramSetShadersExt: per-stage data 0x%016lx 0x%016lx 0x%016lx (stage "
                      "%d); its meaning is unknown and it is not applied",
                      (unsigned long)x[0], (unsigned long)x[1], (unsigned long)x[2], i);
        }
    }
    return nvnProgramSetShaders(p, n, sd);
}

static void nvnProgramSetSampleShading(NvnProg *p, int s)
{
    (void)p;
    if (s) {
        NOTE_ONCE("NVN: per-program sample shading %d asked for; not available here", s);
    }
}

/* NVN2 (no prototype known): the most scratch any loaded stage needs. */
static size_t nvnProgramGetScratchBytesPerWarp(const NvnProg *p)
{
    NvnProgHost *h = p && p->magic == NVN_PROG_MAGIC ? nvn_prog_host(p->slot) : NULL;
    if (!h || __atomic_load_n(&h->state, __ATOMIC_ACQUIRE) != 1) {
        return 0;
    }
    uint32_t m = 0;
    for (uint32_t i = 0; i < h->n && i < NVN_STAGES; i++) {
        if (h->sh[i] && h->sh[i]->scratch > m) {
            m = h->sh[i]->scratch;
        }
    }
    return m;
}

/* NVN2 (no prototype known): fewer textures in the acquire rotation. */
static void nvnWindowSetNumActiveTextures(NvnWin *w, int n)
{
    if (w->magic != NVN_WIN_MAGIC || n <= 0 || n > w->ntex) {
        return;
    }
    w->nactive = n; /* nvnWindowAcquireTexture rotates the first n */
}

/* --- NVN2's DLSS ----------------------------------------------------------------------------
 *
 * The Switch 1 GPU has no DLSS, and a Switch 2 title may evaluate a network
 * whatever nvnDeviceGetInteger says (even in its menus, with the capability
 * items answering unsupported). An evaluation here is a filtered, scaled copy
 * of the input colour's rectangle onto the output's (the 2D engine, as
 * nvnCommandBufferCopyTextureToTexture with NVN_COPY_LINEAR_FILTER), between
 * barriers that order it after the rendering of its input and before the
 * passes reading its output (the console's driver orders its own network).
 * Depth, motion vectors, jitter, the bias mask and the history are not used,
 * so the picture is softer than DLSS's. The layouts and argument orders are
 * nxnative's (dm/gfx/nvn/hle_nvn.c, "NVN2's DLSS"): the builder is packed in
 * the game's (0x108 bytes on its stack), the network in the memory the game
 * gives it (0x800 bytes), the parameters in the game's object.
 * GetOptimalSettings answers the method's input (0: half the output, 1: a
 * third, 2: the output) and the range of inputs, from a third of the output
 * to the output, smallest first (a game may evaluate only inside it). The
 * network's texture IDs and storage are the console driver's own needs and
 * are dropped. The capability items still say unsupported, so a title that
 * asks keeps its own upscaler. */
enum { DLSS_COLOR, DLSS_DEPTH, DLSS_MOTION, DLSS_OUTPUT, DLSS_BIAS, DLSS_EXPOSURE, DLSS_TEX };
typedef struct {
    int32_t w, h, method, preset;
    uint32_t flags;
} NvnDlssBuilder;
#define NVN_DLSS_MAGIC NVN_MAGIC('O', 'D', 'L', 'S')
typedef struct {
    NvnDlssBuilder b;
    uint32_t magic, serial, evals; /* evaluations recorded (diagnostics) */
} NvnDlssNet;
typedef struct {
    const NvnTex *tex[DLSS_TEX];
    int32_t iw, ih, base[DLSS_TEX][2];
    float mv[2], jitter[2], pre_exposure;
    uint32_t reset;
} NvnDlssParams;
_Static_assert(sizeof(NvnDlssBuilder) <= 0x108, "NVNdlssNetworkBuilder");
_Static_assert(sizeof(NvnDlssNet) <= 0x800, "NVNdlssNetwork");
_Static_assert(sizeof(NvnDlssParams) == 128, "NVNdlssParameters (nxnative's size)");

static int32_t dlss_factor(int32_t method)
{
    return method == 1 ? 3 : method == 2 ? 1 : 2;
}

static int32_t dlss_div(int32_t v, int32_t d)
{
    return v > 0 ? (v + d - 1) / d : 0;
}

static void nvnDlssNetworkBuilderSetDefaults(NvnDlssBuilder *b)
{
    o2n_memset(b, 0, sizeof(*b));
}

static void nvnDlssNetworkBuilderSetDevice(NvnDlssBuilder *b, const void *dev)
{
    (void)b;
    (void)dev;
}

static void nvnDlssNetworkBuilderSetOutputResolution(NvnDlssBuilder *b, int w, int h)
{
    b->w = w;
    b->h = h;
}

static void nvnDlssNetworkBuilderSetMethod(NvnDlssBuilder *b, int m)
{
    b->method = m;
}

static void nvnDlssNetworkBuilderSetPreset(NvnDlssBuilder *b, int p)
{
    b->preset = p;
}

static void nvnDlssNetworkBuilderSetFlags(NvnDlssBuilder *b, uint32_t f)
{
    b->flags = f;
}

static void nvnDlssNetworkBuilderSetMaxEvaluationEntries(NvnDlssBuilder *b, int n)
{
    (void)b;
    (void)n;
}

static void nvnDlssNetworkBuilderSetTextureIDs(NvnDlssBuilder *b, const void *pool, const int *ids,
                                               int n)
{
    (void)b;
    (void)pool;
    (void)ids;
    (void)n;
}

static void nvnDlssNetworkBuilderSetStorage(NvnDlssBuilder *b, void *mem, size_t n)
{
    (void)b;
    (void)mem;
    (void)n;
}

static size_t nvnDlssNetworkBuilderGetStorageSize(const NvnDlssBuilder *b)
{
    (void)b;
    return 0x1000; /* a page, for a game that allocates what it is told */
}

static bool nvnDlssNetworkBuilderGetOptimalSettings(const NvnDlssBuilder *b, int *ow, int *oh,
                                                    int *minw, int *minh, int *maxw, int *maxh,
                                                    float *sharp)
{
    int32_t f = dlss_factor(b->method);
    int32_t w = dlss_div(b->w, f), h = dlss_div(b->h, f);
    if (ow) {
        *ow = w;
    }
    if (oh) {
        *oh = h;
    }
    if (minw) {
        *minw = dlss_div(b->w, 3);
    }
    if (minh) {
        *minh = dlss_div(b->h, 3);
    }
    if (maxw) {
        *maxw = b->w;
    }
    if (maxh) {
        *maxh = b->h;
    }
    if (sharp) {
        *sharp = 0.0f;
    }
    /* The first few (the boot self-test asks once before the game). */
    static uint32_t told;
    if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 4) {
        O2N_INFO("NVN: DLSS optimal settings for a %dx%d network (method %d): input %dx%d, "
                 "%dx%d to %dx%d",
                 b->w, b->h, b->method, w, h, dlss_div(b->w, 3), dlss_div(b->h, 3), b->w, b->h);
    }
    return true;
}

static bool nvnDlssNetworkInitialize(NvnDlssNet *n, const NvnDlssBuilder *b)
{
    static uint32_t serial;
    n->b = *b;
    n->magic = NVN_DLSS_MAGIC;
    n->evals = 0;
    n->serial = __atomic_add_fetch(&serial, 1, __ATOMIC_RELAXED);
    if (n->serial <= 8) {
        O2N_INFO("NVN: DLSS network %u: %dx%d, method %d (input 1/%d), preset %d, flags 0x%x: a "
                 "filtered scaled copy stands in (no DLSS on the Switch 1 GPU)",
                 n->serial, b->w, b->h, b->method, dlss_factor(b->method), b->preset, b->flags);
    }
    return true;
}

static void nvnDlssNetworkFinalize(NvnDlssNet *n)
{
    if (n && n->magic == NVN_DLSS_MAGIC) {
        if (n->serial <= 16) {
            O2N_INFO("NVN: DLSS network %u finalized after %u evaluations recorded", n->serial,
                     __atomic_load_n(&n->evals, __ATOMIC_RELAXED));
        }
        n->magic = 0;
    }
}

static bool nvnDlssNetworkResize(NvnDlssNet *n, int w, int h)
{
    (void)n;
    NOTE_ONCE("NVN: DLSS network resized to %dx%d (each evaluation copies onto the network's "
              "output size)",
              w, h);
    return true;
}

static void nvnDlssParametersSetDefaults(NvnDlssParams *p)
{
    o2n_memset(p, 0, sizeof(*p));
    p->pre_exposure = 1.0f;
    p->mv[0] = p->mv[1] = 1.0f;
}

static void dlss_set_tex(NvnDlssParams *p, int k, const NvnTex *t, const NvnView *v)
{
    p->tex[k] = t;
    if (v) {
        NOTE_ONCE("NVN: a DLSS texture was given with a view; the whole texture is used");
    }
}

static void nvnDlssParametersSetInputColor(NvnDlssParams *p, const NvnTex *t, const NvnView *v)
{
    dlss_set_tex(p, DLSS_COLOR, t, v);
}

static void nvnDlssParametersSetDepth(NvnDlssParams *p, const NvnTex *t, const NvnView *v)
{
    dlss_set_tex(p, DLSS_DEPTH, t, v);
}

static void nvnDlssParametersSetMotionVectors(NvnDlssParams *p, const NvnTex *t, const NvnView *v)
{
    dlss_set_tex(p, DLSS_MOTION, t, v);
}

static void nvnDlssParametersSetOutputColor(NvnDlssParams *p, const NvnTex *t, const NvnView *v)
{
    dlss_set_tex(p, DLSS_OUTPUT, t, v);
}

static void nvnDlssParametersSetBiasCurrentColorMask(NvnDlssParams *p, const NvnTex *t,
                                                     const NvnView *v)
{
    dlss_set_tex(p, DLSS_BIAS, t, v);
}

static void nvnDlssParametersSetExposureTexture(NvnDlssParams *p, const NvnTex *t,
                                                const NvnView *v)
{
    dlss_set_tex(p, DLSS_EXPOSURE, t, v);
}

static void nvnDlssParametersSetInputSubrectangleSize(NvnDlssParams *p, int w, int h)
{
    p->iw = w;
    p->ih = h;
}

static void dlss_set_base(NvnDlssParams *p, int k, int x, int y)
{
    p->base[k][0] = x;
    p->base[k][1] = y;
}

static void nvnDlssParametersSetInputColorSubrectangleBase(NvnDlssParams *p, int x, int y)
{
    dlss_set_base(p, DLSS_COLOR, x, y);
}

static void nvnDlssParametersSetDepthSubrectangleBase(NvnDlssParams *p, int x, int y)
{
    dlss_set_base(p, DLSS_DEPTH, x, y);
}

static void nvnDlssParametersSetMotionVectorSubrectangleBase(NvnDlssParams *p, int x, int y)
{
    dlss_set_base(p, DLSS_MOTION, x, y);
}

static void nvnDlssParametersSetOutputSubrectangleBase(NvnDlssParams *p, int x, int y)
{
    dlss_set_base(p, DLSS_OUTPUT, x, y);
}

static void nvnDlssParametersSetBiasCurrentColorSubrectangleBase(NvnDlssParams *p, int x, int y)
{
    dlss_set_base(p, DLSS_BIAS, x, y);
}

static void nvnDlssParametersSetMotionVectorScale(NvnDlssParams *p, float x, float y)
{
    p->mv[0] = x;
    p->mv[1] = y;
}

static void nvnDlssParametersSetJitterOffset(NvnDlssParams *p, float x, float y)
{
    p->jitter[0] = x;
    p->jitter[1] = y;
}

static void nvnDlssParametersSetPreExposure(NvnDlssParams *p, float e)
{
    p->pre_exposure = e;
}

static void nvnDlssParametersSetHistoryReset(NvnDlssParams *p, uint32_t on)
{
    p->reset = on & 0xFFu; /* an NVNboolean: only its low 8 bits are the game's */
}

static void nvnDlssParametersSetEvaluationIndex(NvnDlssParams *p, int i)
{
    (void)p;
    (void)i;
}

/* One side of the copy: the rectangle at (x, y) of size w x h, cut to the
   texture's level 0. False if nothing is left. */
static bool dlss_rect(const NvnTex *t, int32_t x, int32_t y, int32_t w, int32_t h,
                      NvnCopyRegion *r)
{
    x = x < 0 ? 0 : x;
    y = y < 0 ? 0 : y;
    w = w > 0 ? w : t->width - x;
    h = h > 0 ? h : t->height - y;
    w = x + w > t->width ? t->width - x : w;
    h = y + h > t->height ? t->height - y : h;
    *r = (NvnCopyRegion){x, y, 0, w, h, 1};
    return w > 0 && h > 0;
}

static void nvnCommandBufferEvaluateDlss(O2nNvnCmd *c, NvnDlssNet *n, const NvnDlssParams *p)
{
    const NvnTex *in = p ? p->tex[DLSS_COLOR] : NULL, *out = p ? p->tex[DLSS_OUTPUT] : NULL;
    if (!n || n->magic != NVN_DLSS_MAGIC || !in || !out || in->magic != NVN_TEX_MAGIC ||
        out->magic != NVN_TEX_MAGIC) {
        ONCE("NVN: nvnCommandBufferEvaluateDlss without a network made here or without its "
             "input or output colour texture; skipped");
        return;
    }
    NvnCopyRegion sr, dr;
    int32_t ow = n->b.w, oh = n->b.h;
    /* A title that sizes the network's output as its input times a scale
       of its own truncates: one or two texels short of the texture's edge,
       the output still covers to it (928 * (1280 / 928) can come out as
       1279). */
    int32_t ox = p->base[DLSS_OUTPUT][0] > 0 ? p->base[DLSS_OUTPUT][0] : 0;
    int32_t oy = p->base[DLSS_OUTPUT][1] > 0 ? p->base[DLSS_OUTPUT][1] : 0;
    if (ow > 0 && out->width - ox - ow > 0 && out->width - ox - ow <= 2) {
        ow = out->width - ox;
    }
    if (oh > 0 && out->height - oy - oh > 0 && out->height - oy - oh <= 2) {
        oh = out->height - oy;
    }
    if (!dlss_rect(in, p->base[DLSS_COLOR][0], p->base[DLSS_COLOR][1], p->iw, p->ih, &sr) ||
        !dlss_rect(out, p->base[DLSS_OUTPUT][0], p->base[DLSS_OUTPUT][1], ow, oh, &dr)) {
        ONCE("NVN: a DLSS evaluation whose input or output rectangle lies outside its texture "
             "(input %dx%d at %d,%d of %dx%d, output %dx%d at %d,%d of %dx%d); skipped",
             p->iw, p->ih, p->base[DLSS_COLOR][0], p->base[DLSS_COLOR][1], in->width, in->height,
             n->b.w, n->b.h, p->base[DLSS_OUTPUT][0], p->base[DLSS_OUTPUT][1], out->width,
             out->height);
        return;
    }
    /* Logged at each network's first evaluation and when the sizes change
       (a title with a dynamic resolution renders a new input size into the
       same textures), up to 32 lines. */
    static uint32_t logged, last_key;
    uint32_t key = (uint32_t)sr.width * 2654435761u ^ (uint32_t)sr.height * 40503u ^
                   (uint32_t)dr.width * 97u ^ (uint32_t)dr.height ^ (uint32_t)in->format << 24;
    bool first = __atomic_add_fetch(&n->evals, 1, __ATOMIC_RELAXED) == 1;
    if ((__atomic_exchange_n(&last_key, key, __ATOMIC_RELAXED) != key || first) &&
        __atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 32) {
        O2N_INFO("NVN: DLSS network %u: %dx%d at %d,%d of texture %u (%dx%d, format 0x%x) copied "
                 "filtered onto %dx%d at %d,%d of texture %u (%dx%d, format 0x%x)%s",
                 n->serial, sr.width, sr.height, sr.x, sr.y, in->slot, in->width, in->height,
                 in->format, dr.width, dr.height, dr.x, dr.y, out->slot, out->width, out->height,
                 out->format, p->reset ? ", history reset" : "");
    }
    /* The copy is marked: with Bilinear + sharpening or FSR 1 for the
       scene (scene_upscale) the replay runs that upscaler in its place
       (nvn_dk.c dlss_upscale), else it is the filtered copy. */
    nvnCommandBufferBarrier(c, NVN_BARRIER_ORDER_FRAGMENTS | NVN_BARRIER_INVALIDATE_TEXTURE);
    t2t_put(c, in, NULL, &sr, out, NULL, &dr, NVN_COPY_LINEAR_FILTER, REC_T2T_DLSS);
    nvnCommandBufferBarrier(c, NVN_BARRIER_ORDER_FRAGMENTS | NVN_BARRIER_INVALIDATE_TEXTURE);
}

/* --- NVN2 entry points the Switch 1 backend cannot carry ---------------------------------
 *
 * Ray tracing, mesh shaders, DLSS, dirty tile maps, variable rate shading
 * and the other Switch 2 features below have no counterpart on the Switch 1
 * GPU, or their prototypes are not known. Each says once in the log that it
 * was called and does nothing: no argument is read, so a guessed signature
 * cannot write through a pointer, and it returns 0 in both return registers
 * (x0 and v0), which is NVN's failure (FALSE, NULL, 0, 0.0f).
 * nvnDeviceGetInteger answers 0 (unsupported) for the capability items of
 * these features. */
#define S2(name, what)                                                                             \
    static uint64_t name(void)                                                                     \
    {                                                                                              \
        static bool once_;                                                                         \
        if (!__atomic_exchange_n(&once_, true, __ATOMIC_RELAXED)) {                                \
            O2N_ERR("NVN: " #name ": " what "; it does nothing here");                            \
        }                                                                                          \
        __asm__ volatile("movi v0.2d, #0" ::: "v0");                                               \
        return 0;                                                                                  \
    }

#define S2_RT "no ray tracing on the Switch 1 GPU"
#define S2_MESH "no mesh shaders on the Switch 1 GPU"
#define S2_DLSS "no DLSS on the Switch 1 GPU"
#define S2_DTM "no dirty tile maps or colour reduction on the Switch 1 GPU"
#define S2_VRS "no variable rate shading on the Switch 1 GPU"
#define S2_HDR "no HDR output here (the picture is SDR)"
#define S2_DEVCMD "no GPU-generated commands or device messages on the Switch 1 backend"
#define S2_GL "no OpenGL interop here"
#define S2_SUB "no shader subroutines on the Switch 1 backend"
#define S2_S2U "a Switch 2 call whose prototype is not known"
/* (command buffer, compare function, reference, mask): a stencil test for
   zcull to cull by. Zcull only skips work the test would drop anyway. */
#define S2_ZCULL "a stencil hint for zcull; the picture is the same without it"

/* Calls whose doing nothing is what the Switch 1 GPU would do: scheduling
   hints (it runs the work in order anyway), the stencil hint for zcull (the
   same picture) and the DLSS debug overlay's switches (no DLSS, so no
   overlay; the stand-in draws none). Said once as a note, not an error. They
   return nothing. */
#define S2_NOP(name, what)                                                                         \
    static void name(void)                                                                         \
    {                                                                                              \
        static bool once_;                                                                         \
        if (!__atomic_exchange_n(&once_, true, __ATOMIC_RELAXED)) {                                \
            O2N_INFO("NVN: " #name ": " what "; nothing to do here");                             \
        }                                                                                          \
    }
#define S2_HINT "a Switch 2 scheduling hint (the Switch 1 GPU runs the work in order)"
#define S2_OVERLAY "the DLSS debug overlay's switch (no DLSS overlay is drawn)"

S2(nvnCommandBufferBeginDeviceCommands, S2_DEVCMD)
S2(nvnCommandBufferBindAccelerationStructure, S2_RT)
S2(nvnCommandBufferBindAccelerationStructures, S2_RT)
S2(nvnCommandBufferBindAccelerationStructuresDeferred, S2_RT)
S2(nvnCommandBufferBindDeviceMessageBuffer, S2_DEVCMD)
S2(nvnCommandBufferBindDeviceMessageBufferDeferred, S2_DEVCMD)
S2(nvnCommandBufferBindShadingRateImage, S2_VRS)
S2(nvnCommandBufferBuildAccelerationStructures, S2_RT)
S2(nvnCommandBufferCompactAccelerationStructure, S2_RT)
S2(nvnCommandBufferComputeDirtyTileMap, S2_DTM)
S2(nvnCommandBufferComputeDirtyTileMapEx, S2_DTM)
S2(nvnCommandBufferCopyAccelerationStructure, S2_RT)
S2(nvnCommandBufferDispatchRays, S2_RT)
S2(nvnCommandBufferDispatchRaysIndirect, S2_RT)
S2(nvnCommandBufferDrawMeshTasks, S2_MESH)
S2(nvnCommandBufferDrawMeshTasks3D, S2_MESH)
S2(nvnCommandBufferDrawMeshTasks3DIndirect, S2_MESH)
S2(nvnCommandBufferDrawMeshTasksIndirect, S2_MESH)
S2(nvnCommandBufferEnableExclusiveScissor, S2_S2U)
S2(nvnCommandBufferEndDeviceCommands, S2_DEVCMD)
S2(nvnCommandBufferGetAccelerationStructureVisualizationData, S2_RT)
S2(nvnCommandBufferMultiDrawMeshTasks3DIndirect, S2_MESH)
S2(nvnCommandBufferMultiDrawMeshTasks3DIndirectCount, S2_MESH)
S2(nvnCommandBufferMultiDrawMeshTasksIndirect, S2_MESH)
S2(nvnCommandBufferMultiDrawMeshTasksIndirectCount, S2_MESH)
S2(nvnCommandBufferOverrideSubtileSize, S2_DTM)
S2(nvnCommandBufferRelocateAccelerationStructure, S2_RT)
S2(nvnCommandBufferResetDeviceMessageBuffer, S2_DEVCMD)
S2(nvnCommandBufferResetDeviceMessageBufferDeferred, S2_DEVCMD)
S2(nvnCommandBufferSetColorReductionEnable, S2_DTM)
S2(nvnCommandBufferSetColorReductionThresholds, S2_DTM)
S2_NOP(nvnCommandBufferSetComputeOverlapMode, S2_HINT)
S2_NOP(nvnCommandBufferSetComputeWorkloadPriority, S2_HINT)
S2(nvnCommandBufferSetConservativeRasterMode, S2_S2U)
S2(nvnCommandBufferSetExclusiveScissor, S2_S2U)
S2(nvnCommandBufferSetExclusiveScissors, S2_S2U)
S2(nvnCommandBufferSetFloatBlendClamp, S2_S2U)
S2_NOP(nvnCommandBufferSetGraphicsWorkloadPriority, S2_HINT)
S2(nvnCommandBufferSetRepresentativeFragmentTest, S2_S2U)
S2_NOP(nvnCommandBufferSetResourceOccupancy, S2_HINT)
S2(nvnCommandBufferSetShadingRatePaletteMode, S2_VRS)
S2_NOP(nvnCommandBufferSetStencilCullCriteria, S2_ZCULL)
S2(nvnCommandBufferSetZCullZF32CompressionEnable, S2_S2U)
S2(nvnCommandBufferShadingRateImagePalette, S2_VRS)
S2(nvnCommandBufferSubmitDeviceCommands, S2_DEVCMD)
S2(nvnDeviceCalculateAccelerationStructureMemoryRequirements, S2_RT)
S2(nvnDeviceCommandBufferGetHandle, S2_DEVCMD)
S2(nvnDeviceCommandBufferSetCommandMemorySize, S2_DEVCMD)
S2(nvnDeviceCommandBufferSetComputeMemorySize, S2_DEVCMD)
S2(nvnDeviceCommandBufferSetDefaults, S2_DEVCMD)
S2(nvnDeviceCommandBufferSetDevice, S2_DEVCMD)
S2(nvnDeviceCommandBufferSetStorage, S2_DEVCMD)
S2(nvnDeviceCompactAccelerationStructure, S2_RT)
S2(nvnDeviceCopyAccelerationStructure, S2_RT)
S2(nvnDeviceGetCommandHandleMemorySize, S2_DEVCMD)
S2(nvnDeviceGetUniformBufferHandle, S2_S2U)
S2(nvnDeviceMessageBufferBeginMessages, S2_DEVCMD)
S2(nvnDeviceMessageBufferEndMessages, S2_DEVCMD)
S2(nvnDeviceMessageBufferGetNextMessage, S2_DEVCMD)
S2(nvnDeviceMessageBufferReset, S2_DEVCMD)
S2(nvnDeviceMessageBufferSetDefaults, S2_DEVCMD)
S2(nvnDeviceMessageBufferSetDevice, S2_DEVCMD)
S2(nvnDeviceMessageBufferSetStorage, S2_DEVCMD)
S2(nvnDeviceRegisterFastClearColoriIndex, S2_S2U)
S2(nvnDeviceRegisterFastClearColorIndex, S2_S2U)
S2(nvnDeviceRegisterFastClearColoruiIndex, S2_S2U)
S2(nvnDeviceRegisterFastClearDepthIndex, S2_S2U)
S2(nvnDeviceRegisterFastClearStencilIndex, S2_S2U)
S2(nvnDeviceRelocateAccelerationStructure, S2_RT)
S2(nvnDirtyTileMapParametersGetConstantColorTable, S2_DTM)
S2(nvnDirtyTileMapParametersGetDepthStencilMask, S2_DTM)
S2(nvnDirtyTileMapParametersGetExpandFootprint, S2_DTM)
S2(nvnDirtyTileMapParametersGetInputs, S2_DTM)
S2(nvnDirtyTileMapParametersGetOutputs, S2_DTM)
S2(nvnDirtyTileMapParametersGetTexture, S2_DTM)
S2(nvnDirtyTileMapParametersSetConstantColorTable, S2_DTM)
S2(nvnDirtyTileMapParametersSetDefaults, S2_DTM)
S2(nvnDirtyTileMapParametersSetDepthStencilMask, S2_DTM)
S2(nvnDirtyTileMapParametersSetExpandFootprint, S2_DTM)
S2(nvnDirtyTileMapParametersSetInputs, S2_DTM)
S2(nvnDirtyTileMapParametersSetOutputs, S2_DTM)
S2(nvnDirtyTileMapParametersSetTexture, S2_DTM)
S2(nvnDlssNetworkBuilderGetDevice, S2_DLSS)
S2(nvnDlssNetworkBuilderGetFlags, S2_DLSS)
S2(nvnDlssNetworkBuilderGetMaxEvaluationEntries, S2_DLSS)
S2(nvnDlssNetworkBuilderGetMemory, S2_DLSS)
S2(nvnDlssNetworkBuilderGetMemorySize, S2_DLSS)
S2(nvnDlssNetworkBuilderGetMethod, S2_DLSS)
S2(nvnDlssNetworkBuilderGetOutputResolution, S2_DLSS)
S2(nvnDlssNetworkBuilderGetPreset, S2_DLSS)
S2(nvnDlssNetworkBuilderGetTextureIDs, S2_DLSS)
S2(nvnDlssNetworkBuilderGetTexturePool, S2_DLSS)
S2(nvnDlssParametersGetBiasCurrentColorSubrectangleBase, S2_DLSS)
S2(nvnDlssParametersGetDepthSubrectangleBase, S2_DLSS)
S2(nvnDlssParametersGetEvaluationIndex, S2_DLSS)
S2(nvnDlssParametersGetHistoryReset, S2_DLSS)
S2(nvnDlssParametersGetInputColorSubrectangleBase, S2_DLSS)
S2(nvnDlssParametersGetInputSubrectangleSize, S2_DLSS)
S2(nvnDlssParametersGetJitterOffset, S2_DLSS)
S2(nvnDlssParametersGetMotionVectorScale, S2_DLSS)
S2(nvnDlssParametersGetMotionVectorSubrectangleBase, S2_DLSS)
S2(nvnDlssParametersGetOutputSubrectangleBase, S2_DLSS)
S2(nvnDlssParametersGetPreExposure, S2_DLSS)
S2_NOP(nvnDlssParametersSetOverlayDebugLayer, S2_OVERLAY)
S2_NOP(nvnDlssParametersSetOverlayFullScreen, S2_OVERLAY)
S2_NOP(nvnDlssParametersSetOverlayJitterDebug, S2_OVERLAY)
S2_NOP(nvnDlssParametersSetOverlayShowNans, S2_OVERLAY)
S2(nvnEventBuilderGetStorage, S2_S2U)
S2(nvnMultisampleStateGetSampleLocations, S2_S2U)
S2(nvnProgramBuilderGetDebugDataHashes, S2_S2U)
S2(nvnProgramBuilderGetMaxCallableRecursionDepth, S2_RT)
S2(nvnProgramBuilderGetMaxTraceRecursionDepth, S2_RT)
S2(nvnProgramBuilderGetProgramRayTracingFlags, S2_RT)
S2(nvnProgramBuilderGetRayTracingModuleCount, S2_RT)
S2(nvnProgramBuilderGetRayTracingModuleData, S2_RT)
S2(nvnProgramBuilderGetSubroutineLinkage, S2_SUB)
S2(nvnProgramBuilderGetSubroutineLinkageCount, S2_SUB)
S2(nvnProgramBuilderSetMaxCallableRecursionDepth, S2_RT)
S2(nvnProgramBuilderSetMaxTraceRecursionDepth, S2_RT)
S2(nvnProgramBuilderSetProgramRayTracingFlags, S2_RT)
S2(nvnProgramBuilderSetRayTracingModules, S2_RT)
S2(nvnProgramBuilderSetSubroutineLinkage, S2_SUB)
S2(nvnProgramGetDeviceComputeMemorySize, S2_DEVCMD)
S2(nvnProgramGetShaderGroupHandle, S2_RT)
S2(nvnProgramGetSubtileSize, S2_DTM)
S2(nvnQueueGetTotalRayTracingMemoryUsed, S2_RT)
S2(nvnSyncCreateGLSync, S2_GL)
S2(nvnSyncInitializeFromFencedGLSync, S2_GL)
S2(nvnWindowBuilderGetHdrContentMetadata, S2_HDR)
S2(nvnWindowBuilderGetHdrDisplayMetadata, S2_HDR)
S2(nvnWindowBuilderSetHdrContentMetadata, S2_HDR)
S2(nvnWindowBuilderSetHdrDisplayMetadata, S2_HDR)
S2(nvnWindowGetHdrContentMetadata, S2_HDR)
S2(nvnWindowGetHdrDisplayMetadata, S2_HDR)
S2(nvnWindowSetHdrContentMetadata, S2_HDR)
S2(nvnWindowSetHdrDisplayMetadata, S2_HDR)

#undef S2_RT
#undef S2_MESH
#undef S2_DLSS
#undef S2_DTM
#undef S2_VRS
#undef S2_HDR
#undef S2_DEVCMD
#undef S2_GL
#undef S2_SUB
#undef S2_HINT
#undef S2_S2U

/* Commands with no effect on this backend's output: tiled caching (the
   Switch 1 GPU's binning is driven by deko3d itself), scratch memory
   (deko3d's queue owns it), debug groups, labels and markers, GPU
   checkpoints (crash breadcrumbs), and saving or restoring ZCull data
   (deko3d keeps no ZCull state to save; depth tests stay exact). */
static void nvn_ignored(void)
{
}

/* --- the table --------------------------------------------------------------------------- */

typedef struct {
    const char *name;
    void *fn;
} Entry;

#define E(f) {#f, (void *)&f}
#define EI(name) {name, (void *)&nvn_ignored}

static const Entry g_entries[] = {
    E(nvnDeviceBuilderSetDefaults),
    E(nvnDeviceBuilderSetFlags),
    E(nvnDeviceInitialize),
    E(nvnDeviceFinalize),
    E(nvnDeviceGetInteger),
    E(nvnDeviceSetWindowOriginMode),
    E(nvnDeviceSetDepthMode),
    E(nvnDeviceGetTextureHandle),
    E(nvnDeviceGetImageHandle),
    E(nvnDeviceFinalizeCommandHandle),
    E(nvnQueueBuilderSetDefaults),
    E(nvnQueueBuilderSetDevice),
    E(nvnQueueBuilderSetFlags),
    E(nvnQueueBuilderSetCommandMemorySize),
    E(nvnQueueBuilderSetComputeMemorySize),
    E(nvnQueueBuilderSetControlMemorySize),
    E(nvnQueueBuilderSetCommandFlushThreshold),
    E(nvnQueueBuilderSetPrimaryQueue),
    E(nvnQueueInitialize),
    E(nvnQueueFinalize),
    E(nvnQueueSubmitCommands),
    E(nvnQueueFlush),
    E(nvnQueueFinish),
    E(nvnQueueFenceSync),
    E(nvnQueueWaitSync),
    E(nvnQueuePresentTexture),
    E(nvnSyncInitialize),
    E(nvnSyncFinalize),
    E(nvnSyncWait),
    E(nvnMemoryPoolBuilderSetDefaults),
    E(nvnMemoryPoolBuilderSetDevice),
    E(nvnMemoryPoolBuilderSetFlags),
    E(nvnMemoryPoolBuilderSetStorage),
    E(nvnMemoryPoolInitialize),
    E(nvnMemoryPoolFinalize),
    E(nvnMemoryPoolMap),
    E(nvnMemoryPoolFlushMappedRange),
    E(nvnMemoryPoolInvalidateMappedRange),
    E(nvnMemoryPoolGetBufferAddress),
    E(nvnMemoryPoolGetFlags),
    E(nvnBufferBuilderSetDefaults),
    E(nvnBufferBuilderSetDevice),
    E(nvnBufferBuilderSetStorage),
    E(nvnBufferInitialize),
    E(nvnBufferFinalize),
    E(nvnBufferGetAddress),
    E(nvnBufferGetMemoryPool),
    E(nvnBufferGetSize),
    E(nvnBufferMap),
    E(nvnBufferFlushMappedRange),
    E(nvnBufferInvalidateMappedRange),
    E(nvnTextureBuilderSetDefaults),
    E(nvnTextureBuilderSetDevice),
    E(nvnTextureBuilderSetFlags),
    E(nvnTextureBuilderSetTarget),
    E(nvnTextureBuilderSetFormat),
    E(nvnTextureBuilderSetWidth),
    E(nvnTextureBuilderSetHeight),
    E(nvnTextureBuilderSetDepth),
    E(nvnTextureBuilderSetSize1D),
    E(nvnTextureBuilderSetSize2D),
    E(nvnTextureBuilderSetSize3D),
    E(nvnTextureBuilderSetLevels),
    E(nvnTextureBuilderSetSamples),
    E(nvnTextureBuilderSetStride),
    E(nvnTextureBuilderSetStorage),
    E(nvnTextureBuilderSetPackagedTextureLayout),
    E(nvnTextureBuilderGetWidth),
    E(nvnTextureBuilderGetHeight),
    E(nvnTextureBuilderGetStorageSize),
    E(nvnTextureBuilderGetStorageAlignment),
    E(nvnTextureInitialize),
    E(nvnTextureFinalize),
    E(nvnTextureGetWidth),
    E(nvnTextureGetHeight),
    E(nvnTextureGetFormat),
    E(nvnTextureGetFlags),
    E(nvnTextureGetTarget),
    E(nvnTextureGetStorageSize),
    E(nvnTextureGetTextureAddress),
    E(nvnTextureWriteTexels),
    E(nvnTextureReadTexels),
    E(nvnTextureFlushTexels),
    E(nvnTextureInvalidateTexels),
    E(nvnTextureViewSetDefaults),
    E(nvnTextureViewSetLevels),
    E(nvnTextureViewSetLayers),
    E(nvnTextureViewSetFormat),
    E(nvnTextureViewSetTarget),
    E(nvnTextureViewSetSwizzle),
    E(nvnTextureViewSetDepthStencilMode),
    E(nvnTexturePoolInitialize),
    E(nvnTexturePoolFinalize),
    E(nvnTexturePoolGetMemoryPool),
    E(nvnTexturePoolGetMemoryOffset),
    E(nvnTexturePoolGetSize),
    E(nvnTexturePoolRegisterTexture),
    E(nvnTexturePoolRegisterImage),
    E(nvnSamplerPoolInitialize),
    {"nvnSamplerPoolFinalize", (void *)&nvnTexturePoolFinalize},
    {"nvnSamplerPoolGetMemoryPool", (void *)&nvnTexturePoolGetMemoryPool},
    {"nvnSamplerPoolGetMemoryOffset", (void *)&nvnTexturePoolGetMemoryOffset},
    {"nvnSamplerPoolGetSize", (void *)&nvnTexturePoolGetSize},
    E(nvnSamplerPoolRegisterSampler),
    E(nvnSamplerPoolRegisterSamplerBuilder),
    E(nvnSamplerBuilderSetDevice),
    E(nvnSamplerBuilderSetMinMagFilter),
    E(nvnSamplerBuilderSetWrapMode),
    E(nvnSamplerBuilderSetLodClamp),
    E(nvnSamplerBuilderSetLodBias),
    E(nvnSamplerBuilderSetCompare),
    E(nvnSamplerBuilderSetBorderColor),
    E(nvnSamplerBuilderSetMaxAnisotropy),
    E(nvnSamplerBuilderSetReductionFilter),
    E(nvnSamplerInitialize),
    E(nvnSamplerFinalize),
    E(nvnProgramInitialize),
    E(nvnProgramSetShaders),
    E(nvnProgramFinalize),
    E(nvnWindowBuilderSetDefaults),
    E(nvnWindowBuilderSetDevice),
    E(nvnWindowBuilderSetNativeWindow),
    E(nvnWindowBuilderSetPresentInterval),
    E(nvnWindowBuilderSetTextures),
    E(nvnWindowInitialize),
    E(nvnWindowFinalize),
    E(nvnWindowAcquireTexture),
    E(nvnWindowGetPresentInterval),
    E(nvnWindowSetPresentInterval),
    E(nvnWindowSetCrop),
    E(nvnCommandBufferInitialize),
    E(nvnCommandBufferFinalize),
    E(nvnCommandBufferSetMemoryCallback),
    E(nvnCommandBufferSetMemoryCallbackData),
    E(nvnCommandBufferAddCommandMemory),
    E(nvnCommandBufferAddControlMemory),
    E(nvnCommandBufferBeginRecording),
    E(nvnCommandBufferEndRecording),
    E(nvnCommandBufferGetCommandMemoryUsed),
    E(nvnCommandBufferGetControlMemoryUsed),
    E(nvnCommandBufferSetRecordingMode),
    E(nvnCommandBufferSetCopyRowStride),
    E(nvnCommandBufferSetCopyImageStride),
    E(nvnCommandBufferSetRenderTargets),
    E(nvnCommandBufferSetViewports),
    E(nvnCommandBufferSetViewport),
    E(nvnCommandBufferSetDepthRanges),
    E(nvnCommandBufferSetDepthRange),
    E(nvnCommandBufferSetScissors),
    E(nvnCommandBufferSetScissor),
    E(nvnCommandBufferClearColor),
    E(nvnCommandBufferClearDepthStencil),
    E(nvnCommandBufferBindProgram),
    E(nvnCommandBufferBindUniformBuffer),
    E(nvnCommandBufferBindStorageBuffer),
    E(nvnCommandBufferBindVertexBuffer),
    E(nvnCommandBufferBindTexture),
    E(nvnCommandBufferBindImage),
    E(nvnCommandBufferBindVertexAttribState),
    E(nvnCommandBufferBindVertexStreamState),
    E(nvnCommandBufferBindBlendState),
    E(nvnCommandBufferBindColorState),
    E(nvnCommandBufferBindChannelMaskState),
    E(nvnCommandBufferBindDepthStencilState),
    E(nvnCommandBufferBindPolygonState),
    E(nvnCommandBufferBindMultisampleState),
    E(nvnCommandBufferSetTexturePool),
    E(nvnCommandBufferSetSamplerPool),
    E(nvnCommandBufferDrawArrays),
    E(nvnCommandBufferDrawArraysInstanced),
    E(nvnCommandBufferDrawElements),
    E(nvnCommandBufferDrawElementsBaseVertex),
    E(nvnCommandBufferDrawElementsInstanced),
    E(nvnCommandBufferDrawArraysIndirect),
    E(nvnCommandBufferDrawElementsIndirect),
    E(nvnCommandBufferDispatchCompute),
    E(nvnCommandBufferBarrier),
    E(nvnCommandBufferFenceSync),
    E(nvnCommandBufferWaitSync),
    E(nvnCommandBufferCopyBufferToBuffer),
    E(nvnCommandBufferCopyBufferToTexture),
    E(nvnCommandBufferCopyTextureToTexture),
    E(nvnCommandBufferCopyTextureToBuffer),
    E(nvnCommandBufferSetPrimitiveRestart),
    E(nvnCommandBufferSetPatchSize),
    E(nvnCommandBufferSetRasterizerDiscard),
    E(nvnCommandBufferSetPolygonOffsetClamp),
    E(nvnCommandBufferSetDepthBounds),
    E(nvnCommandBufferSetStencilMask),
    E(nvnCommandBufferSetStencilRef),
    E(nvnCommandBufferSetStencilValueMask),
    E(nvnCommandBufferReportCounter),
    E(nvnCommandBufferResetCounter),
    E(nvnCommandBufferBeginTransformFeedback),
    E(nvnCommandBufferEndTransformFeedback),
    E(nvnCommandBufferBindTransformFeedbackBuffer),
    E(nvnCommandBufferDrawTransformFeedback),
    E(nvnCommandBufferSetTiledCacheAction),
    E(nvnCommandBufferSetTiledCacheTileSize),
    EI("nvnCommandBufferSetShaderScratchMemory"),
    EI("nvnCommandBufferPushDebugGroupGraphics"),
    EI("nvnCommandBufferPopDebugGroupGraphics"),
    EI("nvnCommandBufferPushDebugGroupCompute"),
    EI("nvnCommandBufferPopDebugGroupCompute"),
    EI("nvnCommandBufferInsertDebugMarker"),
    EI("nvnTexturePoolSetDebugLabel"),
    EI("nvnSamplerPoolSetDebugLabel"),
    EI("nvnMemoryPoolSetDebugLabel"),
    EI("nvnTextureSetDebugLabel"),
    EI("nvnBufferSetDebugLabel"),
    EI("nvnProgramSetDebugLabel"),
    EI("nvnSyncSetDebugLabel"),
    EI("nvnQueueSetDebugLabel"),
    EI("nvnWindowSetDebugLabel"),
    EI("nvnCommandBufferSetDebugLabel"),
    EI("nvnSamplerSetDebugLabel"),
    /* More NVN entry points: */
    E(nvnCommandBufferBindCoverageModulationTable),
    E(nvnCommandBufferBindImages),
    E(nvnCommandBufferBindSeparateSampler),
    E(nvnCommandBufferBindSeparateSamplers),
    E(nvnCommandBufferBindSeparateTexture),
    E(nvnCommandBufferBindSeparateTextures),
    E(nvnCommandBufferBindStorageBuffers),
    E(nvnCommandBufferBindTextures),
    E(nvnCommandBufferBindTransformFeedbackBuffers),
    E(nvnCommandBufferBindUniformBuffers),
    E(nvnCommandBufferBindVertexBuffers),
    E(nvnCommandBufferCallCommands),
    E(nvnCommandBufferClearBuffer),
    E(nvnCommandBufferClearColori),
    E(nvnCommandBufferClearColorui),
    E(nvnCommandBufferClearTexture),
    E(nvnCommandBufferClearTexturei),
    E(nvnCommandBufferClearTextureui),
    E(nvnCommandBufferCopyCommands),
    E(nvnCommandBufferDiscardColor),
    E(nvnCommandBufferDiscardDepthStencil),
    E(nvnCommandBufferDispatchComputeIndirect),
    E(nvnCommandBufferDownsample),
    E(nvnCommandBufferDownsampleTextureView),
    E(nvnCommandBufferDrawTexture),
    E(nvnCommandBufferGetCommandMemoryFree),
    E(nvnCommandBufferGetCommandMemorySize),
    E(nvnCommandBufferGetControlMemoryFree),
    E(nvnCommandBufferGetControlMemorySize),
    E(nvnCommandBufferGetCopyImageStride),
    E(nvnCommandBufferGetCopyRowStride),
    E(nvnCommandBufferGetMemoryCallback),
    E(nvnCommandBufferGetMemoryCallbackData),
    E(nvnCommandBufferIsRecording),
    E(nvnCommandBufferMultiDrawArraysIndirectCount),
    E(nvnCommandBufferMultiDrawElementsIndirectCount),
    E(nvnCommandBufferPauseTransformFeedback),
    E(nvnCommandBufferReportValue),
    E(nvnCommandBufferResolveDepthBuffer),
    E(nvnCommandBufferResumeTransformFeedback),
    E(nvnCommandBufferSetAlphaRef),
    E(nvnCommandBufferSetBlendColor),
    E(nvnCommandBufferSetCommandMemoryCallbackEnabled),
    E(nvnCommandBufferSetComputeEnable),
    E(nvnCommandBufferSetComputeEnableConditional),
    E(nvnCommandBufferSetConservativeRasterDilate),
    E(nvnCommandBufferSetConservativeRasterEnable),
    E(nvnCommandBufferSetControlMemoryCallbackEnabled),
    E(nvnCommandBufferSetCopyEnable),
    E(nvnCommandBufferSetCopyEnableConditional),
    E(nvnCommandBufferSetDepthClamp),
    E(nvnCommandBufferSetInnerTessellationLevels),
    E(nvnCommandBufferSetLineWidth),
    E(nvnCommandBufferSetOuterTessellationLevels),
    E(nvnCommandBufferSetPointSize),
    E(nvnCommandBufferSetProgramSubroutines),
    E(nvnCommandBufferSetRenderEnable),
    E(nvnCommandBufferSetRenderEnableConditional),
    E(nvnCommandBufferSetSampleMask),
    E(nvnCommandBufferSetSubpixelPrecisionBias),
    E(nvnCommandBufferSetViewportSwizzles),
    E(nvnCommandBufferSignalEvent),
    E(nvnCommandBufferTiledDownsample),
    E(nvnCommandBufferTiledDownsampleTextureView),
    E(nvnCommandBufferUpdateUniformBuffer),
    E(nvnCommandBufferWaitEvent),
    E(nvnDeviceGenerateDebugDomainId),
    E(nvnDeviceGetCurrentTimestampInNanoseconds),
    E(nvnDeviceGetSeparateSamplerHandle),
    E(nvnDeviceGetSeparateTextureHandle),
    E(nvnDeviceGetTexelFetchHandle),
    E(nvnDeviceGetTimestampInNanoseconds),
    E(nvnDeviceInstallDebugCallback),
    E(nvnDeviceIsExternalDebuggerAttached),
    E(nvnDeviceRegisterFastClearColor),
    E(nvnDeviceRegisterFastClearColori),
    E(nvnDeviceRegisterFastClearColorui),
    E(nvnDeviceRegisterFastClearDepth),
    E(nvnDeviceRegisterFastClearStencil),
    E(nvnDeviceSetIntermediateShaderCache),
    E(nvnDeviceWalkDebugDatabase),
    E(nvnEventFinalize),
    E(nvnEventGetValue),
    E(nvnEventInitialize),
    E(nvnEventSignal),
    E(nvnMemoryPoolMapVirtual),
    E(nvnProgramBuilderGetDevice),
    E(nvnProgramBuilderGetSampleShading),
    E(nvnProgramBuilderGetShaderCount),
    E(nvnProgramBuilderGetShaders),
    E(nvnProgramBuilderSetDefaults),
    E(nvnProgramBuilderSetDevice),
    E(nvnProgramBuilderSetSampleShading),
    E(nvnProgramBuilderSetShaders),
    E(nvnProgramGetScratchBytesPerWarp),
    E(nvnProgramInitializeFromBuilder),
    E(nvnProgramSetSampleShading),
    E(nvnProgramSetShadersExt),
    E(nvnProgramSetSubroutineLinkage),
    E(nvnQueueGetError),
    E(nvnQueueGetTotalCommandMemoryUsed),
    E(nvnQueueGetTotalComputeMemoryUsed),
    E(nvnQueueGetTotalControlMemoryUsed),
    E(nvnQueueResetMemoryUsageCounts),
    E(nvnTextureBuilderGetViewOffset),
    E(nvnTextureGetViewOffset),
    E(nvnTextureReadTexelsStrided),
    E(nvnTextureWriteTexelsStrided),
    E(nvnWindowSetNumActiveTextures),
    EI("nvnCommandBufferInsertCheckpointDynamic"),
    EI("nvnCommandBufferInsertCheckpointStatic"),
    EI("nvnCommandBufferInsertDebugMarkerCompute"),
    EI("nvnCommandBufferInsertDebugMarkerGraphics"),
    EI("nvnCommandBufferPopDebugGroup"),
    EI("nvnCommandBufferPushDebugGroup"),
    EI("nvnCommandBufferRestoreZCullData"),
    EI("nvnCommandBufferSaveZCullData"),
    EI("nvnDeviceSetAutomaticCheckpointsByDebugGroup"),
    EI("nvnDeviceSetAutomaticCheckpointsEnable"),
    EI("nvnDeviceSetAutomaticCheckpointsMask"),
    EI("nvnDeviceSetAutomaticCheckpointsSamplingInterval"),
    EI("nvnDeviceSetCheckpointCallStacksEnable"),
    EI("nvnDeviceSetCheckpointMaxCallStacksDepth"),
    EI("nvnDeviceSetDebugLabel"),
    EI("nvnProgramBuilderSetDebugDataHashes"),
    /* NVN2 entry points with no Switch 1 counterpart (S2): */
    E(nvnCommandBufferBeginDeviceCommands),
    E(nvnCommandBufferBindAccelerationStructure),
    E(nvnCommandBufferBindAccelerationStructures),
    E(nvnCommandBufferBindAccelerationStructuresDeferred),
    E(nvnCommandBufferBindDeviceMessageBuffer),
    E(nvnCommandBufferBindDeviceMessageBufferDeferred),
    E(nvnCommandBufferBindImagesDeferred),
    E(nvnCommandBufferBindSeparateSamplersDeferred),
    E(nvnCommandBufferBindSeparateTexturesDeferred),
    E(nvnCommandBufferBindShadingRateImage),
    E(nvnCommandBufferBindStorageBuffersDeferred),
    E(nvnCommandBufferBindTexturesDeferred),
    E(nvnCommandBufferBindUniformBuffersDeferred),
    E(nvnCommandBufferBuildAccelerationStructures),
    E(nvnCommandBufferCompactAccelerationStructure),
    E(nvnCommandBufferComputeDirtyTileMap),
    E(nvnCommandBufferComputeDirtyTileMapEx),
    E(nvnCommandBufferCopyAccelerationStructure),
    E(nvnCommandBufferDispatchRays),
    E(nvnCommandBufferDispatchRaysIndirect),
    E(nvnCommandBufferDrawMeshTasks),
    E(nvnCommandBufferDrawMeshTasks3D),
    E(nvnCommandBufferDrawMeshTasks3DIndirect),
    E(nvnCommandBufferDrawMeshTasksIndirect),
    E(nvnCommandBufferEnableExclusiveScissor),
    E(nvnCommandBufferEndDeviceCommands),
    E(nvnCommandBufferEvaluateDlss),
    E(nvnCommandBufferGetAccelerationStructureVisualizationData),
    E(nvnCommandBufferMultiDrawMeshTasks3DIndirect),
    E(nvnCommandBufferMultiDrawMeshTasks3DIndirectCount),
    E(nvnCommandBufferMultiDrawMeshTasksIndirect),
    E(nvnCommandBufferMultiDrawMeshTasksIndirectCount),
    E(nvnCommandBufferOverrideSubtileSize),
    E(nvnCommandBufferPushComputeConstants),
    E(nvnCommandBufferPushComputeConstantsDeferred),
    E(nvnCommandBufferPushGraphicsConstants),
    E(nvnCommandBufferPushGraphicsConstantsDeferred),
    E(nvnCommandBufferRelocateAccelerationStructure),
    E(nvnCommandBufferResetDeviceMessageBuffer),
    E(nvnCommandBufferResetDeviceMessageBufferDeferred),
    E(nvnCommandBufferSetColorReductionEnable),
    E(nvnCommandBufferSetColorReductionThresholds),
    E(nvnCommandBufferSetComputeOverlapMode),
    E(nvnCommandBufferSetComputeWorkloadPriority),
    E(nvnCommandBufferSetConservativeRasterMode),
    E(nvnCommandBufferSetExclusiveScissor),
    E(nvnCommandBufferSetExclusiveScissors),
    E(nvnCommandBufferSetFloatBlendClamp),
    E(nvnCommandBufferSetGeometryProcessingMode),
    E(nvnCommandBufferSetGraphicsWorkloadPriority),
    E(nvnCommandBufferSetProvokingVertexMode),
    E(nvnCommandBufferSetRepresentativeFragmentTest),
    E(nvnCommandBufferSetResourceOccupancy),
    E(nvnCommandBufferSetShadingRatePaletteMode),
    E(nvnCommandBufferSetStencilCullCriteria),
    E(nvnCommandBufferSetZCullZF32CompressionEnable),
    E(nvnCommandBufferShadingRateImagePalette),
    E(nvnCommandBufferSubmitDeviceCommands),
    E(nvnDeviceCalculateAccelerationStructureMemoryRequirements),
    E(nvnDeviceCommandBufferGetHandle),
    E(nvnDeviceCommandBufferSetCommandMemorySize),
    E(nvnDeviceCommandBufferSetComputeMemorySize),
    E(nvnDeviceCommandBufferSetDefaults),
    E(nvnDeviceCommandBufferSetDevice),
    E(nvnDeviceCommandBufferSetStorage),
    E(nvnDeviceCompactAccelerationStructure),
    E(nvnDeviceCopyAccelerationStructure),
    E(nvnDeviceGetCommandHandleMemorySize),
    E(nvnDeviceGetUniformBufferHandle),
    E(nvnDeviceMessageBufferBeginMessages),
    E(nvnDeviceMessageBufferEndMessages),
    E(nvnDeviceMessageBufferGetNextMessage),
    E(nvnDeviceMessageBufferReset),
    E(nvnDeviceMessageBufferSetDefaults),
    E(nvnDeviceMessageBufferSetDevice),
    E(nvnDeviceMessageBufferSetStorage),
    E(nvnDeviceRegisterFastClearColoriIndex),
    E(nvnDeviceRegisterFastClearColorIndex),
    E(nvnDeviceRegisterFastClearColoruiIndex),
    E(nvnDeviceRegisterFastClearDepthIndex),
    E(nvnDeviceRegisterFastClearStencilIndex),
    E(nvnDeviceRelocateAccelerationStructure),
    E(nvnDirtyTileMapParametersGetConstantColorTable),
    E(nvnDirtyTileMapParametersGetDepthStencilMask),
    E(nvnDirtyTileMapParametersGetExpandFootprint),
    E(nvnDirtyTileMapParametersGetInputs),
    E(nvnDirtyTileMapParametersGetOutputs),
    E(nvnDirtyTileMapParametersGetTexture),
    E(nvnDirtyTileMapParametersSetConstantColorTable),
    E(nvnDirtyTileMapParametersSetDefaults),
    E(nvnDirtyTileMapParametersSetDepthStencilMask),
    E(nvnDirtyTileMapParametersSetExpandFootprint),
    E(nvnDirtyTileMapParametersSetInputs),
    E(nvnDirtyTileMapParametersSetOutputs),
    E(nvnDirtyTileMapParametersSetTexture),
    E(nvnDlssNetworkBuilderGetDevice),
    E(nvnDlssNetworkBuilderGetFlags),
    E(nvnDlssNetworkBuilderGetMaxEvaluationEntries),
    E(nvnDlssNetworkBuilderGetMemory),
    E(nvnDlssNetworkBuilderGetMemorySize),
    E(nvnDlssNetworkBuilderGetMethod),
    E(nvnDlssNetworkBuilderGetOptimalSettings),
    E(nvnDlssNetworkBuilderGetOutputResolution),
    E(nvnDlssNetworkBuilderGetPreset),
    E(nvnDlssNetworkBuilderGetStorageSize),
    E(nvnDlssNetworkBuilderGetTextureIDs),
    E(nvnDlssNetworkBuilderGetTexturePool),
    E(nvnDlssNetworkBuilderSetDefaults),
    E(nvnDlssNetworkBuilderSetDevice),
    E(nvnDlssNetworkBuilderSetFlags),
    E(nvnDlssNetworkBuilderSetMaxEvaluationEntries),
    E(nvnDlssNetworkBuilderSetMethod),
    E(nvnDlssNetworkBuilderSetOutputResolution),
    E(nvnDlssNetworkBuilderSetPreset),
    E(nvnDlssNetworkBuilderSetStorage),
    E(nvnDlssNetworkBuilderSetTextureIDs),
    E(nvnDlssNetworkFinalize),
    E(nvnDlssNetworkInitialize),
    E(nvnDlssNetworkResize),
    E(nvnDlssParametersGetBiasCurrentColorSubrectangleBase),
    E(nvnDlssParametersGetDepthSubrectangleBase),
    E(nvnDlssParametersGetEvaluationIndex),
    E(nvnDlssParametersGetHistoryReset),
    E(nvnDlssParametersGetInputColorSubrectangleBase),
    E(nvnDlssParametersGetInputSubrectangleSize),
    E(nvnDlssParametersGetJitterOffset),
    E(nvnDlssParametersGetMotionVectorScale),
    E(nvnDlssParametersGetMotionVectorSubrectangleBase),
    E(nvnDlssParametersGetOutputSubrectangleBase),
    E(nvnDlssParametersGetPreExposure),
    E(nvnDlssParametersSetBiasCurrentColorMask),
    E(nvnDlssParametersSetBiasCurrentColorSubrectangleBase),
    E(nvnDlssParametersSetDefaults),
    E(nvnDlssParametersSetDepth),
    E(nvnDlssParametersSetDepthSubrectangleBase),
    E(nvnDlssParametersSetEvaluationIndex),
    E(nvnDlssParametersSetExposureTexture),
    E(nvnDlssParametersSetHistoryReset),
    E(nvnDlssParametersSetInputColor),
    E(nvnDlssParametersSetInputColorSubrectangleBase),
    E(nvnDlssParametersSetInputSubrectangleSize),
    E(nvnDlssParametersSetJitterOffset),
    E(nvnDlssParametersSetMotionVectors),
    E(nvnDlssParametersSetMotionVectorScale),
    E(nvnDlssParametersSetMotionVectorSubrectangleBase),
    E(nvnDlssParametersSetOutputColor),
    E(nvnDlssParametersSetOutputSubrectangleBase),
    E(nvnDlssParametersSetOverlayDebugLayer),
    E(nvnDlssParametersSetOverlayFullScreen),
    E(nvnDlssParametersSetOverlayJitterDebug),
    E(nvnDlssParametersSetOverlayShowNans),
    E(nvnDlssParametersSetPreExposure),
    E(nvnEventBuilderGetStorage),
    E(nvnMultisampleStateGetSampleLocations),
    E(nvnProgramBuilderGetDebugDataHashes),
    E(nvnProgramBuilderGetMaxCallableRecursionDepth),
    E(nvnProgramBuilderGetMaxTraceRecursionDepth),
    E(nvnProgramBuilderGetProgramRayTracingFlags),
    E(nvnProgramBuilderGetRayTracingModuleCount),
    E(nvnProgramBuilderGetRayTracingModuleData),
    E(nvnProgramBuilderGetSubroutineLinkage),
    E(nvnProgramBuilderGetSubroutineLinkageCount),
    E(nvnProgramBuilderSetMaxCallableRecursionDepth),
    E(nvnProgramBuilderSetMaxTraceRecursionDepth),
    E(nvnProgramBuilderSetProgramRayTracingFlags),
    E(nvnProgramBuilderSetRayTracingModules),
    E(nvnProgramBuilderSetSubroutineLinkage),
    E(nvnProgramGetDeviceComputeMemorySize),
    E(nvnProgramGetShaderGroupHandle),
    E(nvnProgramGetSubtileSize),
    E(nvnQueueGetTotalRayTracingMemoryUsed),
    E(nvnSyncCreateGLSync),
    E(nvnSyncInitializeFromFencedGLSync),
    E(nvnWindowBuilderGetHdrContentMetadata),
    E(nvnWindowBuilderGetHdrDisplayMetadata),
    E(nvnWindowBuilderSetHdrContentMetadata),
    E(nvnWindowBuilderSetHdrDisplayMetadata),
    E(nvnWindowGetHdrContentMetadata),
    E(nvnWindowGetHdrDisplayMetadata),
    E(nvnWindowSetHdrContentMetadata),
    E(nvnWindowSetHdrDisplayMetadata),
};

/* --- movie frames (movie.c) ----------------------------------------------------- */

static const uint32_t k_bad = MAKERESULT(Module_Libnx, LibnxError_BadInput);

bool o2n_nvn_movie_texture(const void *p, int *w, int *h, uint32_t *format)
{
    const NvnTex *t = p;
    if (!t || t->magic != NVN_TEX_MAGIC || !t->slot) {
        return false;
    }
    *w = t->width;
    *h = t->height;
    *format = t->format;
    return true;
}

uint32_t o2n_nvn_movie_write(const void *p, const void *rgba, int w, int h)
{
    const NvnTex *t = p;
    if (!t || t->magic != NVN_TEX_MAGIC || !rgba || w <= 0 || h <= 0 || w > t->width ||
        h > t->height) {
        return k_bad;
    }
    NvnCopyRegion r = {0, 0, 0, w, h, 1};
    size_t row, bytes;
    uint8_t *dst = texel_base(t, &r, &row, &bytes);
    if (dst) {
        nvn_pool_mixed(pool_host(t->pool));
        const uint8_t *s = rgba;
        for (int y = 0; y < h; y++) {
            o2n_memcpy(dst + (size_t)y * row, s + (size_t)y * (size_t)w * 4, (size_t)w * 4);
        }
        return 0;
    }
    NvnCall c = {.op = NC_TEXELS, .a = {0, t->slot, 0}, .p = {NULL, &r, rgba}};
    return rpc(&c);
}

uint32_t o2n_nvn_movie_signal(void *p)
{
    uint32_t slot = sync_slot(p);
    if (!slot) {
        return k_bad;
    }
    NvnCall c = {.op = NC_SYNC_SIGNAL, .a = {slot}};
    return rpc(&c);
}

void *o2n_nvn_lookup(const char *name)
{
    for (unsigned i = 0; i < sizeof(g_entries) / sizeof(g_entries[0]); i++) {
        if (o2n_strcmp(g_entries[i].name, name) == 0) {
            return g_entries[i].fn;
        }
    }
    return o2n_nvn_state_lookup(name);
}

unsigned o2n_nvn_implemented(void)
{
    return (unsigned)(sizeof(g_entries) / sizeof(g_entries[0]) + o2n_nvn_state_count);
}
