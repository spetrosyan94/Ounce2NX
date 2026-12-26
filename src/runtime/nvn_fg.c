/*
 * Frame generation (frame_generation setting), NVN service thread.
 *
 * A game present of present interval k (2: 30 frames a second, 3: 20, 4:
 * 15) is shown as k presents of interval 1: the k - 1 frames limitlessNX
 * (third_party/limitlessnx) makes between the game's last two frames, at
 * 1/k, 2/k and so on, then the game's frame. The display then gets a new
 * picture at every refresh. With frame_generation_target = 30 only every
 * second refresh gets one, presented at interval 2, and presents of
 * interval 2 are shown as they are (o2n/fgsched.h). nvn_dk.c runs them as
 * the stages of the game present's pending present (gpu_present_wait =
 * game): the first where the present runs, each later one when the display
 * has an image free, before any later present. Each later stage generates
 * its frame just before its present; with frame_generation_ahead
 * (o2n_fg_ahead) the first stage generates them all, right after its
 * present, and the later stages only copy them. With frame_generation_pace
 * the pictures follow the game's real frame time instead (o2n/fgpace.h),
 * and each stage's frame is generated right after the stage before.
 *
 * Everything here runs on a queue of its own (compute and graphics): the
 * game's queue signals a fence after the frame, in queue order; this queue
 * waits for it, copies the game's picture (the present's crop of the
 * window texture) into the generator's input and signals a fence the
 * game's queue waits for before its next work; then the generator's
 * passes, the copy of the frame to show into the swapchain image, the
 * status strip and the present. The game's own frame is shown from the
 * generator's copy of it, so every frame takes the same way to the screen.
 *
 * The generator has the size of the first crop it gets; a crop of another
 * size is scaled into it (the 2D engine's bilinear copy). After more than
 * FG_GAP_NS without a game frame (a loading screen, a pause) it starts
 * again: its first frame is then shown alone, at the game's own interval.
 * A deko3d error turns frame generation off for the rest of the run.
 */

#include "o2n/starfox.h"
#include <switch.h>

#include <deko3d.h>
#include <stdlib.h>
#include <string.h>

#include "nvn_priv.h"
#include "o2n/config.h"
#include "o2n/fgdisplay.h"
#include "o2n/fgfill.h"
#include "o2n/fgpace.h"
#include "o2n/fgsched.h"
#include "o2n/gfx.h"
#include "o2n/log.h"
#include "o2n/nvn_fmt.h"
#include "o2n/passtime.h"
#include "o2n/util.h"

#ifdef O2N_FG_BUILT
#include "fgui_csh_dksh.h"
#include "limitless/fg.h"

/* Command lists: FG_SLICES slices of FG_CMD_SIZE, each with its own fence,
   then each slice's five timestamps (16 bytes each; the fourth at the
   list's end, o2n_fg_end; the fifth at its start, a push's once it passed
   the wait for the game's frame). One list is one present's work, or the
   frames generated ahead (o2n_fg_ahead). A present with
   frame_generation_pace and two made frames has five lists: the copy in
   slot 0, the push with the first made frame, that frame's copy, the
   second made frame, its copy. */
#define FG_SLICES 8u
#define FG_CMD_SIZE 0x20000u
#define FG_O_TS (FG_SLICES * FG_CMD_SIZE)
#define FG_TS_SLOT 0x50u
/* Then FG_INS input slots, one a present with frame generation, each two
   timestamps: the GPU's end of the game's frame, written by the game's
   queue before the fence the push waits for (o2n_fg_input_mark), and the
   time this queue passed that wait (o2n_fg_push). A slot is marked when
   the game's present is queued (at most 4 before it runs: nvn_dk.c
   PP_MAX) and read once its first picture's list is done (at most
   FG_SLICES lists after the push): 16 slots are not taken again before. */
#define FG_INS 16u
#define FG_IN_SLOT 0x20u
#define FG_O_IN (FG_O_TS + FG_SLICES * FG_TS_SLOT)
/* Then frame_generation_ui's area (UI_*, below), on a page of its own. */
#define FG_O_UI ((FG_O_IN + FG_INS * FG_IN_SLOT + 0xFFFu) & ~0xFFFu)
#define FG_DATA_SIZE (FG_O_UI + UI_SIZE)
/* frame_generation_ui (o2n_fg_ui_clean): UI_HS copies of the picture
   before the UI, each taken after a dispatch of a listed shader and read by
   the compare of the present that took it (ui_mask); UI_RING compares
   queued and not seen done, each with its UI_DESCS image descriptors
   (limitlessNX's input, which holds the window texture's bytes, through an
   sRGB view; the copy; limitlessNX's mask), its parameters (a uniform
   buffer), its count of UI texels and two timestamps; one sampler
   descriptor; each copy's two timestamps. */
#define UI_HS 2u
#define UI_RING 8u
#define UI_DESCS 3u
#define UI_O_DESC 0u
#define UI_O_SAMP (UI_RING * UI_DESCS * 32u)
#define UI_O_PAR 0x400u
#define UI_O_CNT (UI_O_PAR + UI_RING * 0x100u)
#define UI_O_TS (UI_O_CNT + UI_RING * 16u)
#define UI_O_CTS (UI_O_TS + UI_RING * 32u)
#define UI_SIZE 0x1000u
_Static_assert(UI_O_SAMP + 32u <= UI_O_PAR && UI_O_CTS + UI_HS * 32u <= UI_SIZE,
               "frame_generation_ui's area");
/* The window texture's texel differs from the copy's when the largest
   channel difference is above UI_TOL_A + UI_TOL_B * sqrt(brighter value),
   in linear light: twice the step of 8-bit sRGB there, (0.08 + 2.3 *
   sqrt(x)) / 255 at most. */
#define UI_TOL_A (0.16f / 255.0f)
#define UI_TOL_B (4.6f / 255.0f)
/* limitlessNX: at most 8 push and generate calls queued and not done (its
   uniform buffer slots). */
#define FG_CALLS_MAX 8u
/* The first lists are measured for the command memory they use (a marker
   fill before, the last word that is not the marker after): deko3d's
   release build stops the thread when a list outgrows its memory. */
#define FG_CMD_FILL 0x5A5A5A5Au
#define FG_MEASURE 16u
/* A pause longer than this between game frames starts the generator again. */
#define FG_GAP_NS 250000000ull
/* A picture's GPU end more than this before the time its fence was seen
   done, or any after it, is not used (fg_pictures). */
#define FG_LAG_BAD_NS 500000000ll

/* What a slice's timestamps time: nothing, the push and the first
   generate, a later generate, a push alone (o2n_fg_push_alone; with
   frame_generation_ahead the made frame after it, to its third
   timestamp), or the frames generated ahead in a list of their own. */
enum { FG_TS_NONE, FG_TS_FIRST, FG_TS_LATER, FG_TS_ALONE, FG_TS_AHEAD };
/* The slots a present can have: o2n/fgsched.h's or o2n/fgpace.h's. */
#define FG_SLOTS_MAX O2N_FGP_SLOTS
_Static_assert(FG_SLOTS_MAX >= O2N_FGS_K_MAX, "slots of either kind");
/* A picture's margin counts for the pace while the last refresh time seen
   is at most this old: a refresh is not exactly O2N_FGD_PERIOD_NS long. */
#define FG_GRID_NS 1000000000ull
/* The last lists' times on the GPU (o2n_fg_worked): more than the frame
   pacing report's lag (nvn_dk.c FP_LAG, 8 frames) has at 8 lists a frame. */
#define FG_WORK_N 128u
/* An image held for a later stage is safe until O2N_FGS_IMAGES more
   generates: those held for one present must fit (o2n/fgsched.h). With
   frame_generation_pace at most one is held. */
_Static_assert(O2N_FGS_K_MAX - 2u <= O2N_FGS_IMAGES,
               "the frames generated ahead for one present need their own images");
/* Why the next push starts the generator again (fg_restart). */
enum { FG_RESTART_NONE, FG_RESTART_STALE, FG_RESTART_GAP };

static struct {
    uint32_t mode;     /* O2N_FG_*: off, quality, performance */
    uint32_t step;     /* frame_generation_target: refreshes a shown picture stays up (1, 2) */
    bool target_auto;  /* frame_generation_target = auto: the step by each present's interval */
    uint32_t flow_pct; /* frame_generation_flow (0: the generator's default) */
    void *pack;        /* the network pack, for each generator made (o2n_fg_fini keeps it) */
    size_t pack_size;
    bool ahead_on;  /* frame_generation_ahead: on now (atomic) */
    bool ahead_alt; /* frame_generation_ahead = alternate */
    bool delay;     /* frame_generation_delay */
    /* frame_generation_pace: in use; what the next present uses (atomic;
       o2n_fg_pace_latch); alternate. */
    bool pace_on, pace_next, pace_alt;
    bool boost;     /* the game's CPU boost is on (atomic): paused */
    uint64_t boost_since; /* when the pause began (ns) */
    bool tried;    /* the set-up ran: ready, or failed */
    bool failed;   /* a set-up or deko3d error: off from then on */
    bool stale;    /* a game present was shown without it (o2n_fg_plain) */
    DkQueue q;
    DkCmdBuf cb;
    DkMemBlock data;
    DkFence fence[FG_SLICES];
    bool armed[FG_SLICES];
    uint8_t calls[FG_SLICES];
    uint8_t ts_kind[FG_SLICES];
    uint8_t ts_ahead[FG_SLICES]; /* frames generated ahead the slice times */
    bool marked[FG_SLICES];
    uint32_t next, cur;
    LimitlessFg *fg;
    uint32_t w, h;
    const DkImage *real; /* the game's frame of the last push */
    /* frame_generation_ahead: the frame generated ahead for each later
       stage of the last push (NULL: none), and gens after its generate.
       gens counts the generates that wrote an image: one is written again
       O2N_FGS_IMAGES generates later. */
    const DkImage *ahead[FG_SLOTS_MAX];
    uint32_t ahead_gen[FG_SLOTS_MAX];
    uint32_t gens;
    /* frame_generation_pace: its state, and the places of the last plan's
       slots (o2n_fgp_plan). */
    O2nFgPace pace;
    int32_t place[O2N_FGP_SLOTS];
    uint64_t last_push;  /* ticks; 0: none since the start or a restart */
    /* A push since the generator was made or reset: the next push makes a
       pair unless it starts the generator again. */
    bool held;
    /* Step 2: the refresh count at the next present's start, from the
       generator's restart, kept below the step (o2n_fgs_after); o2n_fg_plan's
       decision for the next push (planned): its restart and its pair. */
    uint32_t refresh;
    bool planned, plan_pair;
    uint8_t plan_restart;
    uint32_t measured, marking, cmd_max; /* lists measured, slices marked */
    /* The display (o2n/fgdisplay.h): each slice that presents a picture,
       when it was sent, its swap interval and kind, and whether it starts
       a new chain; fed in order once its fence is seen done. */
    bool pic[FG_SLICES], pic_break[FG_SLICES];
    uint8_t pic_hold[FG_SLICES], pic_kind[FG_SLICES];
    uint8_t pic_in[FG_SLICES]; /* a first picture's input slot + 1 (FG_O_IN); 0: none */
    bool pic_paced[FG_SLICES]; /* frame_generation_pace planned it, at pic_place */
    int32_t pic_place[FG_SLICES];
    uint64_t pic_sent[FG_SLICES];
    /* Input slots: the next to mark, the next push's and the last push's
       (slot + 1; 0: none). */
    uint32_t in_next, in_push, in_cur;
    bool chain_break;    /* the next picture starts a new chain */
    uint64_t unfree;     /* ns of the last look that found no free image; 0: none since */
    O2nFgDisplay disp;
    /* The same pictures with the GPU's end of their list for their done
       time, not the time the service thread saw their fence (disp): it
       may be busy elsewhere then. lag: that time minus the GPU's (ns,
       since the last report); bad: pictures whose GPU time was missing or
       more than FG_LAG_BAD_NS off, modelled with the time seen. */
    O2nFgDisplay disp_gpu;
    uint64_t lag_n, lag_sum, lag_max, lag_bad;
    int64_t lag_min;
    /* From the GPU's end of the game's frame to frame generation's start
       on it (ns, since the last report). */
    uint64_t start_n, start_sum, start_max;
    /* The last lists' start and end (GPU ticks), a ring. */
    struct {
        uint64_t a, b;
    } work[FG_WORK_N];
    uint32_t work_next;
    /* Since the last frame pacing report (o2n_fg_window_log). */
    uint64_t w_first, w_later, w_real, w_warm, w_restart, w_plain, w_alone;
    uint64_t w_first_ticks, w_later_ticks, w_alone_ticks, w_ahead_ticks; /* GPU timestamp ticks */
    uint32_t w_first_timed, w_later_timed, w_alone_timed;
    uint32_t w_ahead_timed; /* frames generated ahead, timed */
    uint64_t w_cpu_ticks; /* the service thread's time recording */
    uint64_t w_at60, w_at30; /* auto: presents with a pair at each target */
    uint64_t w_switch;       /* auto: presents with a pair at another target than the one before */
    uint32_t auto_step;      /* auto: the step of the last present with a pair (0: none since a start) */
    /* GPU ticks and game frames since the status strip last read them
       (o2n_fg_gpu_us). */
    uint64_t o_ticks, o_frames;
} g_fg;

/* frame_generation_ui. Service thread. */
static struct {
    bool set; /* frame_generation_ui is set, with shaders, and frame generation on */
    bool alt; /* alternate */
    bool on;  /* now (alternate turns it off and on) */
    uint64_t keys[O2N_FG_UI_SHADERS];
    uint32_t nkeys;
    uint64_t dkeys[O2N_FG_UI_DRAWS]; /* frame_generation_ui_draw */
    uint32_t ndkeys;
    bool failed; /* the set-up failed: off from then on */
    DkMemBlock code;
    DkShader cs;
    /* The copies: their memory, images, size and DkImageFormat (hfmt 0:
       not made yet), the capture each holds (0: none) and the compare that
       read it last, until its list is seen done (-1: none). */
    DkMemBlock hmem[UI_HS];
    DkImage himg[UI_HS];
    uint32_t hw, hh, hfmt;
    uint32_t hseq[UI_HS];
    int32_t hreader[UI_HS];
    uint32_t seq; /* the last capture's number (never 0 once taken) */
    bool fresh;   /* a capture since the last present took one */
    /* The picture the last capture copied, and whether a draw other than
       a frame_generation_ui_draw's went onto it since (o2n_fg_ui_over). */
    const NvnTexHost *src;
    bool over;
    /* The compares: the next entry, and each entry's fence, capture and
       mask size (texels). */
    uint32_t next;
    bool armed[UI_RING];
    DkFence done[UI_RING];
    uint32_t rseq[UI_RING], rtexels[UI_RING];
    bool told_change; /* the picture's size or format changed (logged once) */
    /* Since the last frame pacing summary: captures (frames with a copy),
       copies made (each taking of a copy: w_takes; after a draw: w_dcaps);
       pushes with a capture
       and of those pushed with the mask, lost (the copy was taken again
       before the push, or none at the push) and unfit (the picture or
       window did not fit); presents without a capture, shown without made
       frames (o2n_fg_ui_plain); the masks seen: how many, per mille sum,
       smallest and largest, and by share (under 1%, 1-3, 3-10, 10-25,
       25-50, 50% or more); GPU ticks and counts of the copies and the
       compares. */
    uint64_t w_caps, w_takes, w_dcaps, w_pres, w_used, w_lost, w_unfit, w_none;
    uint64_t w_seen, w_pm_sum;
    uint32_t w_pm_min, w_pm_max;
    uint64_t w_hist[6];
    uint64_t w_copy_ticks, w_cmp_ticks;
    uint32_t w_copy_timed, w_cmp_timed;
} g_ui = {.hreader = {-1, -1}};
_Static_assert(UI_HS == 2u, "g_ui.hreader's initializer");

static uint8_t *fg_cpu(uint32_t off)
{
    return (uint8_t *)dkMemBlockGetCpuAddr(g_fg.data) + off;
}

static DkGpuAddr fg_gpu(uint32_t off)
{
    return dkMemBlockGetGpuAddr(g_fg.data) + off;
}

bool o2n_nvn_set_frame_generation(uint32_t mode, uint32_t target, uint32_t flow_pct, void *pack,
                                  size_t pack_size, const char *pack_path)
{
    (void)mode;(void)target;(void)flow_pct;(void)pack_size;(void)pack_path;
    free(pack);
    if (!sf_graphics.fg) { g_fg.mode=O2N_FG_OFF; return false; }
    g_fg.mode=O2N_FG_PERFORMANCE;
    g_fg.step=o2n_fgs_step(60);
    g_fg.target_auto=false;
    O2N_INFO("P316: local midpoint 720p visible, no network");
    return true;
}

void o2n_nvn_set_frame_generation_ahead(bool on, bool alternate)
{
    g_fg.ahead_on = on;
    g_fg.ahead_alt = on && alternate;
}

void o2n_nvn_set_frame_generation_delay(bool on)
{
    g_fg.delay = on;
}

void o2n_nvn_set_frame_generation_pace(bool on, bool alternate)
{
    g_fg.pace_on = g_fg.pace_next = on;
    g_fg.pace_alt = on && alternate;
}

void o2n_nvn_set_frame_generation_ui(bool on, bool alternate, const uint64_t *keys, uint32_t n)
{
    g_ui.nkeys = n < O2N_FG_UI_SHADERS ? n : O2N_FG_UI_SHADERS;
    if (g_ui.nkeys) {
        memcpy(g_ui.keys, keys, g_ui.nkeys * sizeof(g_ui.keys[0]));
    }
    g_ui.set = on && g_ui.nkeys && g_fg.mode != O2N_FG_OFF;
    g_ui.alt = g_ui.set && alternate;
    g_ui.on = g_ui.set;
}

void o2n_nvn_set_frame_generation_ui_draws(const uint64_t *keys, uint32_t n)
{
    g_ui.ndkeys = n < O2N_FG_UI_DRAWS ? n : O2N_FG_UI_DRAWS;
    if (g_ui.ndkeys) {
        memcpy(g_ui.dkeys, keys, g_ui.ndkeys * sizeof(g_ui.dkeys[0]));
    }
}

bool o2n_fg_delay(void)
{
    return g_fg.delay && o2n_fg_on();
}

bool o2n_fg_pace(void)
{
    return g_fg.pace_on && o2n_fg_on();
}

bool o2n_fg_pace_alternate(void)
{
    return g_fg.pace_alt;
}

void o2n_fg_pace_flip(void)
{
    __atomic_store_n(&g_fg.pace_next, !__atomic_load_n(&g_fg.pace_next, __ATOMIC_RELAXED),
                     __ATOMIC_RELAXED);
}

void o2n_fg_pace_latch(void)
{
    const bool on = __atomic_load_n(&g_fg.pace_next, __ATOMIC_RELAXED);
    if (on == g_fg.pace_on) {
        return;
    }
    g_fg.pace_on = on;
    /* Either schedule goes on from the game's frame before, at slot 0. */
    g_fg.refresh = 1u;
    o2n_fgp_start(&g_fg.pace, armTicksToNs(armGetSystemTick()));
}

uint32_t o2n_fg_slots(uint32_t k)
{
    return g_fg.pace_on ? O2N_FGP_SLOTS : k;
}

float o2n_fg_at(uint32_t s, uint32_t k, bool delay)
{
    if (g_fg.pace_on && s < O2N_FGP_SLOTS) {
        return (float)g_fg.place[s] / (float)O2N_FGP_ONE;
    }
    return (float)(delay ? s : s + 1u) / (float)k;
}

bool o2n_fg_delay_copy(void)
{
    return (o2n_fg_delay() || o2n_fg_pace()) && g_fg.planned && g_fg.plan_pair && g_fg.real;
}

bool o2n_fg_on(void)
{
    return g_fg.mode != O2N_FG_OFF && !g_fg.failed;
}

/* At 77 MHz a made frame takes 24-34 ms (Quality; about 8 at 461 MHz), and
   the game falls from about 40 to 81 ms a frame while it loads. */
void o2n_nvn_cpu_boost(bool on)
{
    if (g_fg.mode == O2N_FG_OFF) {
        return;
    }
    if (__atomic_exchange_n(&g_fg.boost, on, __ATOMIC_RELAXED) == on) {
        return;
    }
    uint64_t now = armTicksToNs(armGetSystemTick());
    if (on) {
        __atomic_store_n(&g_fg.boost_since, now, __ATOMIC_RELAXED);
        O2N_INFO("NVN: frame generation: paused, the game asked for its CPU boost (the GPU runs "
                 "at 77 MHz while it loads)");
    } else {
        uint64_t since = __atomic_load_n(&g_fg.boost_since, __ATOMIC_RELAXED);
        O2N_INFO("NVN: frame generation: on again, the game turned its CPU boost off after "
                 "%lu ms",
                 (unsigned long)((now - since) / 1000000u));
    }
}

static bool sf_stop_gen;
bool o2n_fg_paused(void)
{
    return sf_stop_gen || __atomic_load_n(&g_fg.boost, __ATOMIC_RELAXED);
}

static uint64_t fg_now(void)
{
    return armTicksToNs(armGetSystemTick());
}

/* Presents of interval 1 (o2n/fgfill.h), and their base for any thread
   (0: none yet). */
static O2nFgFill g_fill;
static uint32_t g_fill_base;

/* The pictures whose work is done, oldest first, to the display model
   (one queue: a list is done only after every list before it). */
static void fg_pictures(void)
{
    uint64_t now = 0;
    for (uint32_t j = 0; j < FG_SLICES; j++) {
        uint32_t s = (g_fg.next + j) % FG_SLICES;
        if (!g_fg.pic[s]) {
            continue;
        }
        if (g_fg.armed[s] && dkFenceWait(&g_fg.fence[s], 0) != DkResult_Success) {
            break;
        }
        if (!now) {
            now = fg_now();
        }
        g_fg.pic[s] = false;
        if (g_fg.pic_break[s]) {
            o2n_fgd_break(&g_fg.disp);
            o2n_fgd_break(&g_fg.disp_gpu);
        }
        o2n_fgd_picture(&g_fg.disp, g_fg.pic_sent[s], now, g_fg.pic_hold[s], g_fg.pic_kind[s]);
        /* The GPU's end of the list, on the CPU clock (both count from the
           same start: the frame pacing report's GPU clock line). */
        const volatile uint64_t *ts = (const volatile uint64_t *)fg_cpu(FG_O_TS + s * FG_TS_SLOT);
        const uint64_t g = ts[7] ? o2n_gpu_ticks_to_ns(ts[7]) : 0;
        const int64_t lag = (int64_t)now - (int64_t)g;
        uint64_t done = now;
        if (g && lag >= 0 && lag <= FG_LAG_BAD_NS) {
            done = g;
            g_fg.lag_min = g_fg.lag_n && g_fg.lag_min < lag ? g_fg.lag_min : lag;
            g_fg.lag_max = g_fg.lag_n && g_fg.lag_max > (uint64_t)lag ? g_fg.lag_max : (uint64_t)lag;
            g_fg.lag_sum += (uint64_t)lag;
            g_fg.lag_n++;
        } else {
            g_fg.lag_bad++;
        }
        if (g_fg.pic_in[s]) {
            const volatile uint64_t *in =
                (const volatile uint64_t *)fg_cpu(FG_O_IN + (g_fg.pic_in[s] - 1u) * FG_IN_SLOT);
            const uint64_t game = in[1] ? o2n_gpu_ticks_to_ns(in[1]) : 0;
            const uint64_t start = in[3] ? o2n_gpu_ticks_to_ns(in[3]) : 0;
            o2n_fgd_input(&g_fg.disp_gpu, game, start);
            if (game && start >= game) {
                g_fg.start_max = start - game > g_fg.start_max ? start - game : g_fg.start_max;
                g_fg.start_sum += start - game;
                g_fg.start_n++;
            }
            g_fg.pic_in[s] = 0;
        }
        o2n_fgd_picture(&g_fg.disp_gpu, g_fg.pic_sent[s], done, g_fg.pic_hold[s],
                        g_fg.pic_kind[s]);
        if (g_fg.pic_paced[s] && g_fg.disp_gpu.margin_known &&
            done < g_fg.disp_gpu.grid + FG_GRID_NS) {
            o2n_fgp_margin(&g_fg.pace, g_fg.disp_gpu.margin, g_fg.pic_place[s]);
        }
        if (g_fg.pic_kind[s] == O2N_FGD_FIRST && g_fg.disp_gpu.margin_known &&
            done < g_fg.disp_gpu.grid + FG_GRID_NS) {
            o2n_fgf_margin(&g_fill, g_fg.disp_gpu.margin);
        }
    }
}

void o2n_fg_sent(uint32_t hold, uint32_t kind, uint32_t slot)
{
    uint32_t s = g_fg.cur;
    g_fg.pic[s] = true;
    g_fg.pic_sent[s] = fg_now();
    g_fg.pic_hold[s] = (uint8_t)hold;
    g_fg.pic_kind[s] = (uint8_t)kind;
    g_fg.pic_in[s] = kind == O2N_FGD_FIRST ? (uint8_t)g_fg.in_cur : 0u;
    /* A made frame's: slot 0 is the game's own, or a start's alone. */
    g_fg.pic_paced[s] = g_fg.pace_on && kind == O2N_FGD_FIRST && slot && slot < O2N_FGP_SLOTS;
    g_fg.pic_place[s] = g_fg.pic_paced[s] ? g_fg.place[slot] : 0;
    g_fg.pic_break[s] = g_fg.chain_break;
    g_fg.chain_break = false;
}

uint32_t o2n_fg_input_mark(DkGpuAddr *game)
{
    if (!g_fg.fg || g_fg.failed) {
        return 0;
    }
    const uint32_t s = g_fg.in_next++ % FG_INS;
    volatile uint64_t *in = (volatile uint64_t *)fg_cpu(FG_O_IN + s * FG_IN_SLOT);
    in[1] = 0;
    in[3] = 0;
    *game = fg_gpu(FG_O_IN + s * FG_IN_SLOT);
    return s + 1u;
}

void o2n_fg_input(uint32_t in)
{
    g_fg.in_push = in <= FG_INS ? in : 0u;
}

bool o2n_fg_watch(void)
{
    if (!g_fg.fg) {
        return false;
    }
    fg_pictures();
    for (uint32_t s = 0; s < FG_SLICES; s++) {
        if (g_fg.pic[s]) {
            return true;
        }
    }
    return false;
}

void o2n_fg_look(bool free, uint64_t t0)
{
    if (!g_fg.fg || g_fg.failed) {
        return;
    }
    uint64_t t = fg_now();
    if (!free) {
        g_fg.unfree = t;
        return;
    }
    if (t > t0 + 50000ull) {
        /* The look waited: the image came free as it ended. */
        o2n_fgd_edge(&g_fg.disp, t);
        o2n_fgd_edge(&g_fg.disp_gpu, t);
    } else if (g_fg.unfree && t < g_fg.unfree + 1000000ull) {
        /* None free at the last look, under a millisecond ago. */
        o2n_fgd_edge(&g_fg.disp, g_fg.unfree + (t - g_fg.unfree) / 2u);
        o2n_fgd_edge(&g_fg.disp_gpu, g_fg.unfree + (t - g_fg.unfree) / 2u);
    }
    g_fg.unfree = 0;
}

/* Slice s's work is done: its timestamps and the command memory it used. */
static void fg_slice_done(uint32_t s)
{
    if (g_fg.pic[s]) {
        fg_pictures(); /* s and every list before it are done */
    }
    g_fg.armed[s] = false;
    const volatile uint64_t *ts = (const volatile uint64_t *)fg_cpu(FG_O_TS + s * FG_TS_SLOT);
    uint64_t a = ts[1], e = ts[3], x = ts[5];
    uint32_t kind = g_fg.ts_kind[s], ahead = g_fg.ts_ahead[s];
    if (ts[9] && ts[7] > ts[9]) {
        g_fg.work[g_fg.work_next].a = ts[9];
        g_fg.work[g_fg.work_next].b = ts[7];
        g_fg.work_next = (g_fg.work_next + 1u) % FG_WORK_N;
    }
    if (kind != FG_TS_NONE && a && e > a) {
        g_fg.o_ticks += e - a;
        g_fg.o_frames += kind == FG_TS_FIRST || kind == FG_TS_ALONE; /* the slices with a push */
        if (kind == FG_TS_FIRST) {
            static uint64_t sf_ticks;
            static unsigned sf_n,sf_over;
            sf_ticks+=e-a;
            sf_over+=(e-a)>4915200u;
            if(++sf_n==120){
                O2N_INFO("P316: 120 midpoint mean %lu us over8ms %u",(unsigned long)(sf_ticks*625/384/120000),sf_over);
                uint64_t cap=0,used=0;
                svcGetInfo(&cap,InfoType_TotalMemorySize,CUR_PROCESS_HANDLE,0);
                svcGetInfo(&used,InfoType_UsedMemorySize,CUR_PROCESS_HANDLE,0);
                if(cap<used || cap-used<(16ull<<20) || sf_ticks>120ull*6144000ull){
                    sf_stop_gen=true;
                    O2N_INFO("P316: stop midpoint free %lu MiB or average over 10ms",(unsigned long)((cap>=used?cap-used:0)>>20));
                }
                sf_ticks=0;sf_n=sf_over=0;
            }
            g_fg.w_first_ticks += e - a;
            g_fg.w_first_timed++;
        } else if (kind == FG_TS_ALONE) {
            g_fg.w_alone_ticks += e - a;
            g_fg.w_alone_timed++;
            /* The frames generated ahead after the push, in its list. */
            if (ahead && x > e) {
                g_fg.o_ticks += x - e;
                g_fg.w_ahead_ticks += x - e;
                g_fg.w_ahead_timed += ahead;
            }
        } else if (kind == FG_TS_AHEAD) {
            if (ahead) {
                g_fg.w_ahead_ticks += e - a;
                g_fg.w_ahead_timed += ahead;
            }
        } else {
            g_fg.w_later_ticks += e - a;
            g_fg.w_later_timed++;
        }
    }
    g_fg.ts_kind[s] = FG_TS_NONE;
    g_fg.ts_ahead[s] = 0;
    if (g_fg.marked[s]) {
        g_fg.marked[s] = false;
        g_fg.marking--;
        const volatile uint32_t *w = (const volatile uint32_t *)fg_cpu(s * FG_CMD_SIZE);
        uint32_t n = FG_CMD_SIZE / 4u;
        while (n && w[n - 1] == FG_CMD_FILL) {
            n--;
        }
        if (n * 4u > g_fg.cmd_max) {
            g_fg.cmd_max = n * 4u;
        }
        if (++g_fg.measured == FG_MEASURE) {
            O2N_INFO("NVN: frame generation: a command list used at most %u of its %u bytes "
                     "(%u lists measured)",
                     g_fg.cmd_max, FG_CMD_SIZE, FG_MEASURE);
        }
    }
}

static void fg_slice_wait(uint32_t s)
{
    if (g_fg.armed[s]) {
        dkFenceWait(&g_fg.fence[s], -1);
        fg_slice_done(s);
    }
}

DkCmdBuf o2n_fg_begin(uint32_t calls)
{
    uint64_t t0 = armGetSystemTick();
    /* Room for this list's generator calls: the oldest lists first. */
    for (uint32_t j = 0; j < FG_SLICES; j++) {
        uint32_t queued = 0;
        for (uint32_t i = 0; i < FG_SLICES; i++) {
            if (g_fg.armed[i] && dkFenceWait(&g_fg.fence[i], 0) == DkResult_Success) {
                fg_slice_done(i);
            }
            queued += g_fg.armed[i] ? g_fg.calls[i] : 0u;
        }
        if (queued + calls <= FG_CALLS_MAX) {
            break;
        }
        fg_slice_wait((g_fg.next + j) % FG_SLICES);
    }
    uint32_t s = g_fg.next;
    fg_slice_wait(s);
    g_fg.next = (s + 1) % FG_SLICES;
    g_fg.cur = s;
    g_fg.calls[s] = (uint8_t)calls;
    if (g_fg.measured + g_fg.marking < FG_MEASURE) {
        uint32_t *w = (uint32_t *)fg_cpu(s * FG_CMD_SIZE);
        for (uint32_t i = 0; i < FG_CMD_SIZE / 4u; i++) {
            w[i] = FG_CMD_FILL;
        }
        g_fg.marked[s] = true;
        g_fg.marking++;
    }
    volatile uint64_t *ts = (volatile uint64_t *)fg_cpu(FG_O_TS + s * FG_TS_SLOT);
    ts[1] = 0;
    ts[3] = 0;
    ts[5] = 0;
    ts[7] = 0;
    ts[9] = 0;
    dkCmdBufClear(g_fg.cb);
    dkCmdBufAddMemory(g_fg.cb, g_fg.data, s * FG_CMD_SIZE, FG_CMD_SIZE);
    dkCmdBufReportCounter(g_fg.cb, DkCounter_Timestamp, fg_gpu(FG_O_TS + s * FG_TS_SLOT + 64u));
    g_fg.w_cpu_ticks += armGetSystemTick() - t0;
    return g_fg.cb;
}

void o2n_fg_end(void)
{
    uint64_t t0 = armGetSystemTick();
    uint32_t s = g_fg.cur;
    /* The list's end, after all its work (a picture's copy to the screen
       image too): the display model's GPU done time (fg_pictures). */
    dkCmdBufBarrier(g_fg.cb, DkBarrier_Full, 0);
    dkCmdBufReportCounter(g_fg.cb, DkCounter_Timestamp, fg_gpu(FG_O_TS + s * FG_TS_SLOT + 48u));
    dkCmdBufSignalFence(g_fg.cb, &g_fg.fence[s], false);
    g_fg.armed[s] = true;
    dkQueueSubmitCommands(g_fg.q, dkCmdBufFinishList(g_fg.cb));
    g_fg.w_cpu_ticks += armGetSystemTick() - t0;
}

DkQueue o2n_fg_queue(void)
{
    return g_fg.q;
}

uint64_t o2n_fg_worked(uint64_t a, uint64_t b)
{
    uint64_t sum = 0;
    for (uint32_t i = 0; i < FG_WORK_N; i++) {
        const uint64_t s = g_fg.work[i].a > a ? g_fg.work[i].a : a;
        const uint64_t e = g_fg.work[i].b < b ? g_fg.work[i].b : b;
        sum += e > s ? e - s : 0u;
    }
    return sum;
}

/* No frame generated ahead is held (o2n_fg_ahead). */
static void fg_ahead_clear(void)
{
    memset(g_fg.ahead, 0, sizeof(g_fg.ahead));
}

static void fg_free(void)
{
    if (g_fg.q) {
        dkQueueWaitIdle(g_fg.q);
    }
    memset(g_fg.pic, 0, sizeof(g_fg.pic));
    g_fg.chain_break = true;
    if (g_fg.fg) {
        limitless_fg_destroy(g_fg.fg);
        g_fg.fg = NULL;
    }
    if (g_fg.cb) {
        dkCmdBufDestroy(g_fg.cb);
        g_fg.cb = NULL;
    }
    if (g_fg.q) {
        dkQueueDestroy(g_fg.q);
        g_fg.q = NULL;
    }
    if (g_fg.data) {
        dkMemBlockDestroy(g_fg.data);
        g_fg.data = NULL;
    }
    /* frame_generation_ui: its copies and shader (with the device: the
       game's queue is idle too). */
    for (uint32_t i = 0; i < UI_HS; i++) {
        if (g_ui.hmem[i]) {
            dkMemBlockDestroy(g_ui.hmem[i]);
            g_ui.hmem[i] = NULL;
        }
        g_ui.hseq[i] = 0;
        g_ui.hreader[i] = -1;
    }
    if (g_ui.code) {
        dkMemBlockDestroy(g_ui.code);
        g_ui.code = NULL;
    }
    g_ui.hfmt = 0;
    g_ui.fresh = false;
    memset(g_ui.armed, 0, sizeof(g_ui.armed));
    memset(g_fg.armed, 0, sizeof(g_fg.armed));
    memset(g_fg.marked, 0, sizeof(g_fg.marked));
    memset(g_fg.ts_ahead, 0, sizeof(g_fg.ts_ahead));
    fg_ahead_clear();
    g_fg.marking = 0;
    g_fg.stale = false;
    g_fg.real = NULL;
    g_fg.last_push = 0;
    g_fg.held = false;
    g_fg.refresh = 0;
    g_fg.planned = false;
}

/* The queue, the command memory and the generator, for w x h frames. */
static bool fg_init(uint32_t w, uint32_t h)
{
    DkDevice dev = g_nvn.dev;
    uint64_t used0 = 0, used1 = 0, total = 0;
    svcGetInfo(&used0, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    uint32_t e0 = o2n_nvn_dk_errors();
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, dev, FG_DATA_SIZE);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_fg.data = o2n_nvn_memblock(&mm);
    if (!g_fg.data) {
        O2N_ERR("NVN: frame generation: no memory block for its command lists (%u KiB); it "
                "stays off",
                FG_DATA_SIZE >> 10);
        return false;
    }
    DkQueueMaker qm;
    dkQueueMakerDefaults(&qm, dev);
    qm.flags = DkQueueFlags_Graphics | DkQueueFlags_Compute | DkQueueFlags_HighPrio |
               DkQueueFlags_DisableZcull;
    qm.perWarpScratchMemorySize = 8u * DK_PER_WARP_SCRATCH_MEM_ALIGNMENT;
    qm.commandMemorySize = LIMITLESS_FG_QUEUE_COMMAND_MEMORY;
    g_fg.q = dkQueueCreate(&qm);
    DkCmdBufMaker cbm;
    dkCmdBufMakerDefaults(&cbm, dev);
    g_fg.cb = g_fg.q ? dkCmdBufCreate(&cbm) : NULL;
    if (!g_fg.cb || o2n_nvn_dk_errors() != e0) {
        O2N_ERR("NVN: frame generation: its queue or command buffer: failed; it stays off");
        return false;
    }
    LimitlessFgConfig c;
    memset(&c, 0, sizeof(c));
    c.device = dev;
    c.width = w;
    c.height = h;
    c.quality = g_fg.mode == O2N_FG_QUALITY ? 1u : 0u;
    c.mode = LimitlessFgMode_2X;
    c.memblock_create = o2n_nvn_memblock;
    c.generated_images = 1u;
    c.flow_scale = g_fg.flow_pct ? (float)g_fg.flow_pct / 100.0f : 0.0f;
    c.network_pack = g_fg.pack;
    c.network_pack_size = g_fg.pack_size;
    c.ui_mask = g_ui.set ? 1u : 0u;
    g_fg.fg = limitless_fg_create(&c);
    if (!g_fg.fg || o2n_nvn_dk_errors() != e0) {
        O2N_ERR("NVN: frame generation: the generator for %ux%u frames could not be made (not "
                "enough memory?); it stays off",
                w, h);
        return false;
    }
    g_fg.w = w;
    g_fg.h = h;
    g_fg.held = false;
    g_fg.refresh = 0;
    svcGetInfo(&used1, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    /* o2n_vsnprintf has no floating point: the flow scale as a percentage */
    O2N_INFO("NVN: frame generation: %s network, %ux%u frames, flow %ux%u (scale %u%%, %u levels); %lu KiB "
             "of memory with its queue (%lu of %lu MiB in use now)",
             c.quality ? "quality" : "performance", w, h, limitless_fg_flow_width(g_fg.fg),
             limitless_fg_flow_height(g_fg.fg),
             (unsigned)(limitless_fg_flow_scale(g_fg.fg) * 100.0f + 0.5f),
             limitless_fg_levels(g_fg.fg),
             (unsigned long)((used1 - used0) >> 10), (unsigned long)(used1 >> 20),
             (unsigned long)(total >> 20));
    return true;
}

bool o2n_fg_ready(uint32_t w, uint32_t h)
{
    if (!o2n_fg_on()) {
        return false;
    }
    if (!g_fg.tried) {
        g_fg.tried = true;
        if (w < 64u || h < 64u) {
            O2N_ERR("NVN: frame generation: the game's picture is %ux%u, below 64x64; it stays "
                    "off",
                    w, h);
            g_fg.failed = true;
            return false;
        }
        uint64_t total=0,used=0;
        svcGetInfo(&total,InfoType_TotalMemorySize,CUR_PROCESS_HANDLE,0);
        svcGetInfo(&used,InfoType_UsedMemorySize,CUR_PROCESS_HANDLE,0);
        if(w!=1280 || h!=720 || total<used || total-used<(48ull<<20)){
            O2N_INFO("P316: skipped FG %ux%u free %lu MiB",w,h,(unsigned long)(total>=used?(total-used)>>20:0));
            g_fg.failed=true;return false;
        }
        O2N_INFO("P316: before FG free %lu MiB",(unsigned long)((total-used)>>20));
        if (!fg_init(w, h)) {
            fg_free();
            g_fg.failed = true;
            return false;
        }
    }
    return g_fg.fg != NULL;
}

/* Whether a push at time now starts the generator again: after a game
   present shown without it (o2n_fg_plain), or after more than FG_GAP_NS
   without a game frame. */
static uint32_t fg_restart(uint64_t now)
{
    if (g_fg.stale) {
        return FG_RESTART_STALE;
    }
    if (g_fg.last_push && armTicksToNs(now - g_fg.last_push) > FG_GAP_NS) {
        return FG_RESTART_GAP;
    }
    return FG_RESTART_NONE;
}

uint32_t o2n_fg_step(uint32_t k)
{
    if (g_fg.target_auto) {
        return o2n_fgs_step_auto(k);
    }
    return g_fg.step ? g_fg.step : 1u;
}

static uint32_t g_fg_without; /* 1: the last present that could get frames made got none */

/* Whether a present of interval 1 may get frames made: at target 60 and
   auto (one refresh each, as the present's own). */
static bool fill_on(int32_t interval)
{
    return interval == 1 && (g_fg.target_auto || g_fg.step <= 1u);
}

int32_t o2n_fg_interval(int32_t interval)
{
    const uint32_t base = __atomic_load_n(&g_fill_base, __ATOMIC_RELAXED);
    return fill_on(interval) && base ? (int32_t)base : interval;
}

int32_t o2n_fg_fill(int32_t interval)
{
    if (!fill_on(interval)) {
        return interval;
    }
    if (g_fg.fg) {
        fg_pictures();
    }
    /* The CPU part of the game's frames since the present before. */
    static uint64_t n0, cpu0;
    const uint64_t n = __atomic_load_n(&g_nvn_feed.fr_n, __ATOMIC_RELAXED);
    const uint64_t cpu = __atomic_load_n(&g_nvn_feed.fr_cpu, __ATOMIC_RELAXED);
    const uint64_t part = n > n0 && cpu > cpu0 ? (cpu - cpu0) / (n - n0) : 0;
    uint32_t k = o2n_fgf_next(&g_fill, fg_now(), part);
    n0 = n;
    cpu0 = cpu;
    uint32_t base = g_fill.base;
    /* auto shows 3 refreshes at 30, and the pace has a count of its own. */
    if (g_fg.target_auto || g_fg.pace_on) {
        k = k > 2u ? 2u : k;
        base = base > 2u ? 2u : base;
    }
    __atomic_store_n(&g_fill_base, base, __ATOMIC_RELAXED);
    return (int32_t)k;
}

static bool fg_above_step(int32_t interval)
{
    interval = o2n_fg_interval(interval);
    return o2n_fg_on() &&
           o2n_fgs_k(interval, o2n_fg_step(interval > 0 ? (uint32_t)interval : 0u)) != 0;
}

bool o2n_fg_makes(int32_t interval)
{
    return fg_above_step(interval) && !__atomic_load_n(&g_fg_without, __ATOMIC_RELAXED);
}

void o2n_fg_made(int32_t interval, bool made)
{
    if (made || fg_above_step(interval)) {
        __atomic_store_n(&g_fg_without, !made, __ATOMIC_RELAXED);
    }
}

bool o2n_fg_auto(void)
{
    return g_fg.target_auto;
}

/* auto: a present planned at its target (pair: with made frames). */
static void plan_auto_count(uint32_t k, bool pair)
{
    const uint32_t st = o2n_fgs_step_auto(k);
    if (pair && st > 1u) {
        g_fg.w_at30++;
    } else if (pair) {
        g_fg.w_at60++;
    }
    if (pair && g_fg.auto_step && g_fg.auto_step != st) {
        g_fg.w_switch++;
    }
    g_fg.auto_step = pair ? st : 0u;
}

uint32_t o2n_fg_plan(uint32_t k)
{
    uint64_t t0 = armGetSystemTick();
    uint32_t restart = fg_restart(t0);
    bool pair = g_fg.held && restart == FG_RESTART_NONE;
    g_fg.planned = true;
    g_fg.plan_restart = (uint8_t)restart;
    g_fg.plan_pair = pair;
    if (g_fg.pace_on) {
        uint32_t slots = 1u;
        if (pair) {
            slots = o2n_fgp_plan(&g_fg.pace, armTicksToNs(t0), k, o2n_fg_step(k), g_fg.place);
        } else {
            memset(g_fg.place, 0, sizeof(g_fg.place));
            o2n_fgp_start(&g_fg.pace, armTicksToNs(t0));
        }
        if (g_fg.target_auto) {
            plan_auto_count(k, pair);
        }
        g_fg.w_cpu_ticks += armGetSystemTick() - t0;
        return slots;
    }
    /* No pair: the generator starts again with this frame, shown alone at
       the game's interval k; the count starts with it. */
    if (!pair) {
        g_fg.refresh = 0;
    }
    uint32_t r0 = g_fg.refresh;
    if (g_fg.target_auto) {
        /* The count says whether slot 0 is free, at either step; a start
           (its frame alone, at interval k) leaves it free. */
        g_fg.refresh = pair ? o2n_fgs_after_auto(r0, k) : 1u;
        plan_auto_count(k, pair);
        g_fg.w_cpu_ticks += armGetSystemTick() - t0;
        return pair ? o2n_fgs_slots_auto(r0, k) : 1u;
    }
    g_fg.refresh = o2n_fgs_after(r0, k, o2n_fg_step(k));
    g_fg.w_cpu_ticks += armGetSystemTick() - t0;
    return pair ? o2n_fgs_slots(r0, k, o2n_fg_step(k)) : 1u;
}

/* frame_generation_ui: the compare shader, in code memory of its own, and
   the sampler descriptor. False when either cannot be had. */
static bool ui_setup(void)
{
    uint32_t h[4] = {0};
    if (fgui_csh_dksh_size >= sizeof(h)) {
        memcpy(h, fgui_csh_dksh, sizeof(h));
    }
    if (h[0] != 0x48534B44u || (uint64_t)h[2] + h[3] > fgui_csh_dksh_size || !h[3]) {
        O2N_ERR("NVN: frame generation: UI masks: the built-in compare shader is not a DKSH "
                "module");
        return false;
    }
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, g_nvn.dev,
                            (h[3] + DK_SHADER_CODE_UNUSABLE_SIZE + DK_MEMBLOCK_ALIGNMENT - 1u) &
                                ~(DK_MEMBLOCK_ALIGNMENT - 1u));
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
    g_ui.code = o2n_nvn_memblock(&mm);
    if (!g_ui.code) {
        return false;
    }
    memcpy(dkMemBlockGetCpuAddr(g_ui.code), fgui_csh_dksh + h[2], h[3]);
    uint32_t e0 = o2n_nvn_dk_errors();
    DkShaderMaker sm;
    dkShaderMakerDefaults(&sm, g_ui.code, 0);
    sm.control = fgui_csh_dksh;
    dkShaderInitialize(&g_ui.cs, &sm);
    if (o2n_nvn_dk_errors() != e0 || !dkShaderIsValid(&g_ui.cs)) {
        return false;
    }
    DkSampler smp;
    dkSamplerDefaults(&smp);
    smp.minFilter = DkFilter_Nearest;
    smp.magFilter = DkFilter_Nearest;
    smp.wrapMode[0] = smp.wrapMode[1] = smp.wrapMode[2] = DkWrapMode_ClampToEdge;
    DkSamplerDescriptor sd;
    dkSamplerDescriptorInitialize(&sd, &smp);
    memcpy(fg_cpu(FG_O_UI + UI_O_SAMP), &sd, sizeof(sd));
    return true;
}

/* The copies of the picture, w x h of DkImageFormat fmt. */
static bool ui_copies(uint32_t fmt, uint32_t w, uint32_t h)
{
    DkImageLayoutMaker lm;
    dkImageLayoutMakerDefaults(&lm, g_nvn.dev);
    lm.type = DkImageType_2D;
    lm.format = (DkImageFormat)fmt;
    lm.dimensions[0] = w;
    lm.dimensions[1] = h;
    lm.dimensions[2] = 1;
    DkImageLayout lay;
    dkImageLayoutInitialize(&lay, &lm);
    uint64_t size = dkImageLayoutGetSize(&lay);
    uint64_t align = dkImageLayoutGetAlignment(&lay);
    if (align < DK_MEMBLOCK_ALIGNMENT) {
        align = DK_MEMBLOCK_ALIGNMENT;
    }
    size = (size + align - 1u) & ~(align - 1u);
    for (uint32_t i = 0; i < UI_HS; i++) {
        DkMemBlockMaker mm;
        dkMemBlockMakerDefaults(&mm, g_nvn.dev, (uint32_t)size);
        mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        g_ui.hmem[i] = o2n_nvn_memblock(&mm);
        if (!g_ui.hmem[i]) {
            return false;
        }
        dkImageInitialize(&g_ui.himg[i], &lay, g_ui.hmem[i], 0);
    }
    g_ui.hfmt = fmt;
    g_ui.hw = w;
    g_ui.hh = h;
    O2N_INFO("NVN: frame generation: UI masks: the picture (%ux%u, format %u) is copied after "
             "each dispatch of a frame_generation_ui_shader; %lu KiB for %u copies",
             w, h, fmt, (unsigned long)(size * UI_HS >> 10), UI_HS);
    return true;
}

/* Compare r is done: its mask's share of UI (the valve), its times and its
   copy's. */
static void ui_entry_done(uint32_t r)
{
    g_ui.armed[r] = false;
    for (uint32_t i = 0; i < UI_HS; i++) {
        if (g_ui.hreader[i] == (int32_t)r) {
            g_ui.hreader[i] = -1;
        }
    }
    /* The compare's four counters (fgui_csh.glsl). */
    const volatile uint32_t *cnt = (const volatile uint32_t *)fg_cpu(FG_O_UI + UI_O_CNT + r * 16u);
    uint32_t n = cnt[0] + cnt[1] + cnt[2] + cnt[3];
    uint32_t pm = g_ui.rtexels[r] ? (uint32_t)((uint64_t)n * 1000u / g_ui.rtexels[r]) : 0u;
    if (pm > 1000u) {
        pm = 1000u;
    }
    if (!g_ui.w_seen || pm < g_ui.w_pm_min) {
        g_ui.w_pm_min = pm;
    }
    if (pm > g_ui.w_pm_max) {
        g_ui.w_pm_max = pm;
    }
    g_ui.w_seen++;
    g_ui.w_pm_sum += pm;
    g_ui.w_hist[pm < 10u ? 0 : pm < 30u ? 1 : pm < 100u ? 2 : pm < 250u ? 3 : pm < 500u ? 4 : 5]++;
    volatile uint64_t *ts = (volatile uint64_t *)fg_cpu(FG_O_UI + UI_O_TS + r * 32u);
    if (ts[1] && ts[3] > ts[1]) {
        g_ui.w_cmp_ticks += ts[3] - ts[1];
        g_ui.w_cmp_timed++;
    }
    ts[1] = 0;
    ts[3] = 0;
    /* Its capture's copy, unless the copy was taken again since. */
    uint32_t s = g_ui.rseq[r] % UI_HS;
    if (g_ui.hseq[s] == g_ui.rseq[r]) {
        const volatile uint64_t *ct =
            (const volatile uint64_t *)fg_cpu(FG_O_UI + UI_O_CTS + s * 32u);
        if (ct[1] && ct[3] > ct[1]) {
            g_ui.w_copy_ticks += ct[3] - ct[1];
            g_ui.w_copy_timed++;
        }
    }
}

/* The compares seen done since the last look, oldest first. */
static void ui_seen(void)
{
    for (uint32_t j = 0; j < UI_RING; j++) {
        uint32_t r = (g_ui.next + j) % UI_RING;
        if (g_ui.armed[r] && dkFenceWait(&g_ui.done[r], 0) == DkResult_Success) {
            ui_entry_done(r);
        }
    }
}

/* The sRGB view format of a window texture of NVN format nvn (as the game
   wrote it: its last pass writes linear light through an sRGB view), None
   for a format without one. */
static DkImageFormat ui_shown_format(uint32_t nvn)
{
    const O2nNvnFormat *f = o2n_nvn_format(nvn);
    switch (f ? f->image : 0) {
    case DkImageFormat_RGBA8_Unorm:
    case DkImageFormat_RGBA8_Unorm_sRGB:
        return DkImageFormat_RGBA8_Unorm_sRGB;
    case DkImageFormat_RGBX8_Unorm:
    case DkImageFormat_RGBX8_Unorm_sRGB:
        return DkImageFormat_RGBX8_Unorm_sRGB;
    case DkImageFormat_BGRA8_Unorm:
    case DkImageFormat_BGRA8_Unorm_sRGB:
        return DkImageFormat_BGRA8_Unorm_sRGB;
    case DkImageFormat_BGRX8_Unorm:
    case DkImageFormat_BGRX8_Unorm_sRGB:
        return DkImageFormat_BGRX8_Unorm_sRGB;
    default:
        return DkImageFormat_None;
    }
}

/* The push of the present with capture tag (0: none) from window texture
   win, crop sr, which the push has copied into limitlessNX's input in (the
   window texture's bytes, RGBA8: the generator's frames are not HDR): the
   compare of that copy and the picture's into limitlessNX's mask, after
   the push's copy is signalled done, so that the game's queue does not
   wait for it. True when the push uses that mask. */
static bool ui_mask(DkCmdBuf cb, uint32_t tag, const NvnTexHost *win, const DkImageRect *sr,
                    const DkImage *in)
{
    if (!g_ui.set) {
        return false;
    }
    ui_seen();
    if (!__atomic_load_n(&g_ui.on, __ATOMIC_RELAXED)) {
        /* alternate, off: a copy taken before it turned off is not used. */
        return false;
    }
    if (g_ui.failed) {
        return false;
    }
    g_ui.w_pres++;
    const uint32_t s = tag % UI_HS;
    if (!tag || !g_ui.hfmt || g_ui.hseq[s] != tag) {
        g_ui.w_lost++;
        return false;
    }
    const DkImageFormat vf = win && win->ok ? ui_shown_format(win->format) : DkImageFormat_None;
    const DkImage *mask = limitless_fg_ui_input(g_fg.fg);
    const uint32_t mw = limitless_fg_ui_width(g_fg.fg), mh = limitless_fg_ui_height(g_fg.fg);
    if (vf == DkImageFormat_None || !mask || !in || !mw || !mh || win->width != g_ui.hw ||
        win->height != g_ui.hh || sr->width != g_fg.w || sr->height != g_fg.h ||
        sr->x + sr->width > win->width || sr->y + sr->height > win->height) {
        g_ui.w_unfit++;
        static bool told;
        if (!told) {
            told = true;
            O2N_INFO("NVN: frame generation: UI masks: a present's window texture (%ux%u, NVN "
                     "format 0x%x, crop %ux%u at %u,%u) does not fit the picture's copy (%ux%u) "
                     "or the generator's frames (%ux%u); its frames get no UI mask (logged "
                     "once)",
                     win ? win->width : 0u, win ? win->height : 0u, win ? win->format : 0u,
                     sr->width, sr->height, sr->x, sr->y, g_ui.hw, g_ui.hh, g_fg.w, g_fg.h);
        }
        return false;
    }
    const uint32_t r = g_ui.next;
    g_ui.next = (r + 1u) % UI_RING;
    if (g_ui.armed[r]) {
        dkFenceWait(&g_ui.done[r], -1);
        ui_entry_done(r);
    }
    /* The window texture's bytes as the game wrote them: linear light
       through an sRGB view, as the window texture's own would read. */
    DkImageView v;
    DkImageDescriptor d[UI_DESCS];
    dkImageViewDefaults(&v, in);
    v.format = DkImageFormat_RGBA8_Unorm_sRGB;
    dkImageDescriptorInitialize(&d[0], &v, false, false);
    dkImageViewDefaults(&v, &g_ui.himg[s]);
    dkImageDescriptorInitialize(&d[1], &v, false, false);
    dkImageViewDefaults(&v, mask);
    dkImageDescriptorInitialize(&d[2], &v, true, false);
    memcpy(fg_cpu(FG_O_UI + UI_O_DESC + r * sizeof(d)), d, sizeof(d));
    int32_t par[12] = {(int32_t)sr->x, (int32_t)sr->y, (int32_t)sr->width, (int32_t)sr->height,
                       (int32_t)mw,    (int32_t)mh,    0,                   0};
    const float tol[4] = {UI_TOL_A, UI_TOL_B, 0.0f, 0.0f};
    memcpy(&par[8], tol, sizeof(tol));
    memcpy(fg_cpu(FG_O_UI + UI_O_PAR + r * 0x100u), par, sizeof(par));
    static const uint32_t zero[4];
    const DkGpuAddr cnt = fg_gpu(FG_O_UI + UI_O_CNT + r * 16u);
    dkCmdBufPushData(cb, cnt, zero, sizeof(zero));
    dkCmdBufBindImageDescriptorSet(cb, fg_gpu(FG_O_UI + UI_O_DESC + r * sizeof(d)), UI_DESCS);
    dkCmdBufBindSamplerDescriptorSet(cb, fg_gpu(FG_O_UI + UI_O_SAMP), 1u);
    dkCmdBufBarrier(cb, DkBarrier_Full,
                    DkInvalidateFlags_Image | DkInvalidateFlags_Shader |
                        DkInvalidateFlags_Descriptors);
    dkCmdBufReportCounter(cb, DkCounter_Timestamp, fg_gpu(FG_O_UI + UI_O_TS + r * 32u));
    const DkShader *sh = &g_ui.cs;
    dkCmdBufBindShaders(cb, DkStageFlag_Compute, &sh, 1);
    const DkResHandle th[2] = {dkMakeTextureHandle(0, 0), dkMakeTextureHandle(1, 0)};
    dkCmdBufBindTextures(cb, DkStage_Compute, 0, th, 2);
    const DkResHandle ih = dkMakeImageHandle(2);
    dkCmdBufBindImages(cb, DkStage_Compute, 0, &ih, 1);
    dkCmdBufBindUniformBuffer(cb, DkStage_Compute, 0, fg_gpu(FG_O_UI + UI_O_PAR + r * 0x100u),
                              0x100u);
    dkCmdBufBindStorageBuffer(cb, DkStage_Compute, 0, cnt, 16u);
    dkCmdBufDispatchCompute(cb, (mw + 15u) / 16u, (mh + 7u) / 8u, 1);
    /* Done before the fences below (a fence after compute work alone may
       pass before it wrote) and before limitlessNX reads the mask. */
    dkCmdBufBarrier(cb, DkBarrier_Primitives, 0);
    dkCmdBufReportCounter(cb, DkCounter_Timestamp, fg_gpu(FG_O_UI + UI_O_TS + r * 32u + 16u));
    dkCmdBufSignalFence(cb, &g_ui.done[r], true);
    g_ui.armed[r] = true;
    g_ui.rseq[r] = tag;
    g_ui.rtexels[r] = mw * mh;
    g_ui.hreader[s] = (int32_t)r;
    g_ui.w_used++;
    return true;
}

bool o2n_fg_ui_now(void)
{
    return g_ui.set && !g_ui.failed && __atomic_load_n(&g_ui.on, __ATOMIC_RELAXED) && g_fg.fg &&
           o2n_fg_on() && !o2n_fg_paused();
}

bool o2n_fg_ui_listed(uint64_t key)
{
    for (uint32_t i = 0; i < g_ui.nkeys; i++) {
        if (g_ui.keys[i] == key) {
            return true;
        }
    }
    return false;
}

bool o2n_fg_ui_draw_listed(uint64_t key)
{
    for (uint32_t i = 0; i < g_ui.ndkeys; i++) {
        if (g_ui.dkeys[i] == key) {
            return true;
        }
    }
    return false;
}

void o2n_fg_ui_clean(DkCmdBuf cb, const NvnTexHost *t, bool draw)
{
    if (g_ui.failed) {
        return;
    }
    if (draw) {
        /* A frame_generation_ui_draw, just after its draw: only into copies
           a frame_generation_ui_shader made, of the same size and format (a
           UI part drawn on a small target is left alone). In a frame with a
           copy already, only of the same picture with nothing else drawn
           onto it since (o2n_fg_ui_over): a full-screen layer the game puts
           over its scene before the UI joins the scene, while a copy after
           any other draw could hold UI. */
        const O2nNvnFormat *df = t && t->ok && !t->buffer && t->target == NVN_TARGET_2D &&
                                         t->samples <= 1u && !t->cut
                                     ? o2n_nvn_format(t->format)
                                     : NULL;
        if (!g_ui.hfmt || !df || df->image != g_ui.hfmt || t->width != g_ui.hw ||
            t->height != g_ui.hh || (g_ui.fresh && (t != g_ui.src || g_ui.over))) {
            return;
        }
    }
    const O2nNvnFormat *f = t && t->ok && !t->buffer && t->target == NVN_TARGET_2D &&
                                    t->samples <= 1u && !t->cut
                                ? o2n_nvn_format(t->format)
                                : NULL;
    uint32_t bw = 0, bh = 0;
    const uint32_t fmt = f ? f->image : 0u;
    if (!fmt || !o2n_dk_format_block(fmt, &bw, &bh) || bw * bh != 1u || t->width < 64u ||
        t->height < 64u) {
        static bool told;
        if (!told) {
            told = true;
            O2N_INFO("NVN: frame generation: UI masks: a frame_generation_ui_shader's image 0 "
                     "is not a 2D picture (NVN format 0x%x, %ux%u, target %u); not copied "
                     "(logged once)",
                     t ? t->format : 0u, t ? t->width : 0u, t ? t->height : 0u,
                     t ? t->target : 0u);
        }
        return;
    }
    if (!g_ui.hfmt) {
        if (!ui_setup() || !ui_copies(fmt, t->width, t->height)) {
            g_ui.failed = true;
            O2N_ERR("NVN: frame generation: UI masks: no memory for the compare shader or the "
                    "copies of the picture (%ux%u); frames get no UI masks",
                    t->width, t->height);
            return;
        }
    } else if (fmt != g_ui.hfmt || t->width != g_ui.hw || t->height != g_ui.hh) {
        if (!g_ui.told_change) {
            g_ui.told_change = true;
            O2N_INFO("NVN: frame generation: UI masks: a frame_generation_ui_shader's picture "
                     "is %ux%u (format %u), its copies %ux%u (format %u); frames with it get no "
                     "UI mask (logged once)",
                     t->width, t->height, fmt, g_ui.hw, g_ui.hh, g_ui.hfmt);
        }
        return;
    }
    if (!g_ui.fresh) {
        g_ui.seq = g_ui.seq + 1u ? g_ui.seq + 1u : 1u;
        g_ui.fresh = true;
        g_ui.w_caps++;
    }
    g_ui.w_takes++;
    g_ui.w_dcaps += draw ? 1u : 0u;
    g_ui.src = t;
    g_ui.over = false;
    const uint32_t s = g_ui.seq % UI_HS;
    g_ui.hseq[s] = g_ui.seq;
    if (g_ui.hreader[s] >= 0) {
        /* The compare that read this copy last is done first. */
        dkCmdBufWaitFence(cb, &g_ui.done[g_ui.hreader[s]]);
    }
    DkImageView sv, dv;
    dkImageViewDefaults(&sv, &t->img);
    dkImageViewDefaults(&dv, &g_ui.himg[s]);
    const DkImageRect rc = {0, 0, 0, t->width, t->height, 1};
    dkCmdBufBarrier(cb, DkBarrier_Full, 0);
    dkCmdBufReportCounter(cb, DkCounter_Timestamp, fg_gpu(FG_O_UI + UI_O_CTS + s * 32u));
    dkCmdBufCopyImage(cb, &sv, &rc, &dv, &rc, 0);
    /* Copied before the game draws its UI over the picture. */
    dkCmdBufBarrier(cb, DkBarrier_Full, 0);
    dkCmdBufReportCounter(cb, DkCounter_Timestamp, fg_gpu(FG_O_UI + UI_O_CTS + s * 32u + 16u));
}

uint32_t o2n_fg_ui_take(void)
{
    uint32_t tag = g_ui.fresh ? g_ui.seq : 0u;
    g_ui.fresh = false;
    return tag;
}

uint32_t o2n_fg_ui_peek(void)
{
    return g_ui.fresh ? g_ui.seq : 0u;
}

void o2n_fg_ui_over(const NvnTexHost *t)
{
    if (g_ui.fresh && t == g_ui.src) {
        g_ui.over = true;
    }
}

bool o2n_fg_ui_plain(uint32_t tag, bool count)
{
    if (tag || !o2n_fg_ui_now()) {
        return false;
    }
    if (count) {
        g_ui.w_none++;
    }
    return true;
}

bool o2n_fg_ui_alternate(void)
{
    return g_ui.alt;
}

void o2n_fg_ui_flip(void)
{
    __atomic_store_n(&g_ui.on, !__atomic_load_n(&g_ui.on, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
}

bool o2n_fg_push(DkCmdBuf cb, DkFence *ready, const DkImageView *src, const DkImageRect *sr,
                 DkFence *copied, uint32_t ui, const NvnTexHost *win)
{
    uint64_t t0 = armGetSystemTick();
    uint64_t now = t0;
    uint32_t restart = g_fg.planned ? g_fg.plan_restart : fg_restart(now);
    if (restart == FG_RESTART_STALE) {
        g_fg.stale = false;
        limitless_fg_reset(g_fg.fg);
        g_fg.chain_break = true;
    } else if (restart == FG_RESTART_GAP) {
        limitless_fg_reset(g_fg.fg);
        g_fg.w_restart++;
        g_fg.chain_break = true;
    }
    g_fg.last_push = now;
    fg_ahead_clear(); /* every stage of the present before was sent (o2n/fgsched.h) */
    dkCmdBufWaitFence(cb, ready);
    /* The time this queue passed the wait: frame generation starts on
       the game's frame (the display model's input, o2n_fg_input). */
    g_fg.in_cur = g_fg.in_push;
    g_fg.in_push = 0;
    if (g_fg.in_cur) {
        dkCmdBufReportCounter(cb, DkCounter_Timestamp,
                              fg_gpu(FG_O_IN + (g_fg.in_cur - 1u) * FG_IN_SLOT + 16u));
    }
    dkCmdBufReportCounter(cb, DkCounter_Timestamp, fg_gpu(FG_O_TS + g_fg.cur * FG_TS_SLOT + 64u));
    const DkImage *in = limitless_fg_input(g_fg.fg);
    DkImageView iv;
    dkImageViewDefaults(&iv, in);
    DkImageRect dr = {0, 0, 0, g_fg.w, g_fg.h, 1};
    bool same = sr->width == g_fg.w && sr->height == g_fg.h;
    dkCmdBufBlitImage(cb, src, sr, &iv, &dr, same ? DkBlitFlag_FilterNearest : DkBlitFlag_FilterLinear,
                      0);
    /* The game's queue may draw into the window texture once this passed:
       it waits for this right after its present (nvn_dk.c present_fg). */
    dkCmdBufSignalFence(cb, copied, true);
    /* frame_generation_ui: the mask, from that copy of the frame, so the
       game's queue does not wait for the compare (1.04 ms of GPU time a
       push when it reads the window texture before this signal). A compare
       that also writes the input, in place of the copy above, is slower:
       1.51 ms a push against 1.39. */
    const bool masked = ui_mask(cb, ui, win, sr, in);
    g_fg.real = in;
    dkCmdBufReportCounter(cb, DkCounter_Timestamp, fg_gpu(FG_O_TS + g_fg.cur * FG_TS_SLOT));
    bool pair = g_ui.set ? limitless_fg_push_ui(g_fg.fg, cb, masked)
                         : limitless_fg_push(g_fg.fg, cb);
    g_fg.held = true;
    /* o2n_fg_plan expects a pair after any push but the first after a
       start, as limitlessNX's fg.h says. Another answer is not ours to
       fix: this frame then counts as a first one (shown alone, if its
       present took an image), and the next push starts again. */
    if (g_fg.planned && pair != g_fg.plan_pair) {
        static bool told;
        if (!told) {
            told = true;
            O2N_ERR("NVN: frame generation: limitlessNX's push %s a pair against its warm-up "
                    "rule; the generator starts again at the next game frame",
                    pair ? "made" : "did not make");
        }
        g_fg.stale = true;
        pair = false;
    }
    g_fg.planned = false;
    if (!pair) {
        g_fg.w_warm++;
    }
    g_fg.w_cpu_ticks += armGetSystemTick() - t0;
    return pair;
}

void o2n_fg_push_alone(DkCmdBuf cb)
{
    uint64_t t0 = armGetSystemTick();
    uint32_t s = g_fg.cur;
    dkCmdBufReportCounter(cb, DkCounter_Timestamp, fg_gpu(FG_O_TS + s * FG_TS_SLOT + 16u));
    g_fg.ts_kind[s] = FG_TS_ALONE;
    g_fg.w_alone++;
    g_fg.w_cpu_ticks += armGetSystemTick() - t0;
}

const DkImage *o2n_fg_generate(DkCmdBuf cb, float t, bool first)
{
    uint64_t t0 = armGetSystemTick();
    uint32_t s = g_fg.cur;
    if (!first) {
        dkCmdBufReportCounter(cb, DkCounter_Timestamp, fg_gpu(FG_O_TS + s * FG_TS_SLOT));
    }
    const DkImage *img = limitless_fg_generate(g_fg.fg, cb, t);
    g_fg.gens += img != NULL;
    dkCmdBufReportCounter(cb, DkCounter_Timestamp, fg_gpu(FG_O_TS + s * FG_TS_SLOT + 16u));
    g_fg.ts_kind[s] = first ? FG_TS_FIRST : FG_TS_LATER;
    if (first) {
        g_fg.w_first++;
    } else {
        g_fg.w_later++;
    }
    g_fg.w_cpu_ticks += armGetSystemTick() - t0;
    return img;
}

bool o2n_fg_ahead_on(void)
{
    return __atomic_load_n(&g_fg.ahead_on, __ATOMIC_RELAXED) && o2n_fg_on();
}

bool o2n_fg_ahead_alternate(void)
{
    return g_fg.ahead_alt;
}

/* A present that comes after it decides by the new value; a frame kept
   for a stage before it is still only copied (o2n_fg_ahead_image). */
void o2n_fg_ahead_flip(void)
{
    __atomic_store_n(&g_fg.ahead_on, !__atomic_load_n(&g_fg.ahead_on, __ATOMIC_RELAXED),
                     __ATOMIC_RELAXED);
}

void o2n_fg_ahead(DkCmdBuf cb, uint32_t stages, uint32_t k, bool own)
{
    uint64_t t0 = armGetSystemTick();
    uint32_t s = g_fg.cur;
    if (own) {
        dkCmdBufReportCounter(cb, DkCounter_Timestamp, fg_gpu(FG_O_TS + s * FG_TS_SLOT));
    }
    uint32_t n = 0;
    const uint32_t slots = o2n_fg_slots(k);
    for (uint32_t j = o2n_fgs_next(stages, 1, slots); j < slots && j < FG_SLOTS_MAX;
         j = o2n_fgs_next(stages, j + 1u, slots)) {
        const DkImage *img = limitless_fg_generate(g_fg.fg, cb, o2n_fg_at(j, k, false));
        if (img) {
            g_fg.ahead[j] = img;
            g_fg.ahead_gen[j] = ++g_fg.gens;
            n++;
        }
    }
    /* The end: the second timestamp of its own list, or the third after
       the push's two. */
    dkCmdBufReportCounter(cb, DkCounter_Timestamp,
                          fg_gpu(FG_O_TS + s * FG_TS_SLOT + (own ? 16u : 32u)));
    if (own) {
        g_fg.ts_kind[s] = FG_TS_AHEAD;
    }
    g_fg.ts_ahead[s] = (uint8_t)n;
    g_fg.w_cpu_ticks += armGetSystemTick() - t0;
}

const DkImage *o2n_fg_ahead_image(uint32_t s)
{
    if (s >= FG_SLOTS_MAX || !g_fg.ahead[s]) {
        return NULL;
    }
    const DkImage *img = g_fg.ahead[s];
    g_fg.ahead[s] = NULL;
    uint32_t since = g_fg.gens - g_fg.ahead_gen[s];
    if (since >= O2N_FGS_IMAGES) {
        /* Not when every stage of a present is sent before the next push
           (o2n/fgsched.h): the stage generates its frame again. */
        static bool told;
        if (!told) {
            told = true;
            O2N_ERR("NVN: frame generation: the frame generated ahead for stage %u was written "
                    "over (%u generates after it, %u images); it is generated again",
                    s, since, O2N_FGS_IMAGES);
        }
        return NULL;
    }
    g_fg.w_later++;
    return img;
}

const DkImage *o2n_fg_real(void)
{
    g_fg.w_real++;
    return g_fg.real;
}

uint32_t o2n_fg_width(void)
{
    return g_fg.w;
}

uint32_t o2n_fg_height(void)
{
    return g_fg.h;
}

void o2n_fg_failed(void)
{
    g_fg.failed = true;
    g_fg.planned = false;
    g_fg.refresh = 0;
    fg_ahead_clear();
}

const char *o2n_fg_name(void)
{
    return g_fg.mode == O2N_FG_QUALITY ? "quality" : "performance";
}

uint32_t o2n_fg_gpu_us(void)
{
    uint64_t us = g_fg.o_frames ? g_fg.o_ticks * 625u / 384u / 1000u / g_fg.o_frames : 0;
    g_fg.o_ticks = g_fg.o_frames = 0;
    return us > 0xffffffffull ? 0xffffffffu : (uint32_t)us;
}

void o2n_fg_plain(void)
{
    if (g_fg.fg && !g_fg.failed) {
        g_fg.stale = true;
        g_fg.refresh = 0;
        g_fg.w_plain++;
        g_fg.chain_break = true; /* that picture went to the screen another way */
    }
}

/* frame_generation_ui's line of the frame pacing report; with alternate,
   whether the masks were on in this summary's frames (they flip after it). */
static void ui_window_log(void)
{
    if (!g_ui.set) {
        return;
    }
    ui_seen();
    const bool on = __atomic_load_n(&g_ui.on, __ATOMIC_RELAXED);
    const uint64_t copy_us =
        g_ui.w_copy_timed ? g_ui.w_copy_ticks * 625u / 384u / 1000u / g_ui.w_copy_timed : 0;
    const uint64_t cmp_us =
        g_ui.w_cmp_timed ? g_ui.w_cmp_ticks * 625u / 384u / 1000u / g_ui.w_cmp_timed : 0;
    const uint64_t avg = g_ui.w_seen ? g_ui.w_pm_sum / g_ui.w_seen : 0;
    O2N_INFO_LONG("frame pacing:   UI masks%s%s: %lu pictures copied after the scene (%lu "
                  "copies in all, %lu of them after a frame_generation_ui_draw); of %lu "
                  "pushes, %lu with their mask, %lu lost (the copy was taken again first, or "
                  "none), %lu that did not fit; %lu presents "
                  "without a copy, shown without made frames; UI share of %lu masks seen: "
                  "%lu.%lu%% on average, %u.%u%% to %u.%u%%; under 1%% %lu, 1-3%% %lu, 3-10%% "
                  "%lu, 10-25%% %lu, 25-50%% %lu, 50%% or more %lu; GPU time copy %lu.%02lu ms "
                  "(%u measured), compare %lu.%02lu ms (%u)",
                  g_ui.alt ? (on ? " (on, alternate)" : " (off, alternate)") : "",
                  g_ui.failed ? " (off after a failed set-up)" : "", (unsigned long)g_ui.w_caps,
                  (unsigned long)g_ui.w_takes, (unsigned long)g_ui.w_dcaps,
                  (unsigned long)g_ui.w_pres, (unsigned long)g_ui.w_used, (unsigned long)g_ui.w_lost,
                  (unsigned long)g_ui.w_unfit, (unsigned long)g_ui.w_none,
                  (unsigned long)g_ui.w_seen, (unsigned long)(avg / 10u),
                  (unsigned long)(avg % 10u), g_ui.w_pm_min / 10u, g_ui.w_pm_min % 10u,
                  g_ui.w_pm_max / 10u, g_ui.w_pm_max % 10u, (unsigned long)g_ui.w_hist[0],
                  (unsigned long)g_ui.w_hist[1], (unsigned long)g_ui.w_hist[2],
                  (unsigned long)g_ui.w_hist[3], (unsigned long)g_ui.w_hist[4],
                  (unsigned long)g_ui.w_hist[5], (unsigned long)(copy_us / 1000u),
                  (unsigned long)(copy_us % 1000u / 10u), g_ui.w_copy_timed,
                  (unsigned long)(cmp_us / 1000u), (unsigned long)(cmp_us % 1000u / 10u),
                  g_ui.w_cmp_timed);
    g_ui.w_caps = g_ui.w_takes = g_ui.w_dcaps = g_ui.w_pres = g_ui.w_used = g_ui.w_lost = 0;
    g_ui.w_unfit = 0;
    g_ui.w_none = g_ui.w_seen = g_ui.w_pm_sum = 0;
    g_ui.w_pm_min = g_ui.w_pm_max = 0;
    memset(g_ui.w_hist, 0, sizeof(g_ui.w_hist));
    g_ui.w_copy_ticks = g_ui.w_cmp_ticks = 0;
    g_ui.w_copy_timed = g_ui.w_cmp_timed = 0;
}

/* frame_generation_pace's line of the frame pacing report; with alternate,
   whether it was on in this summary's frames (it flips after it). */
static void pace_window_log(void)
{
    /* Hundredths of a ms. */
    const uint64_t st = g_fg.start_n ? g_fg.start_sum / g_fg.start_n / 10000u : 0;
    const uint64_t st_max = g_fg.start_max / 10000u;
    O2N_INFO("frame pacing:   frame generation started on a game frame %lu.%02lu ms after the "
             "GPU was done with it on average, %lu.%02lu at most (%lu frames)",
             (unsigned long)(st / 100u), (unsigned long)(st % 100u),
             (unsigned long)(st_max / 100u), (unsigned long)(st_max % 100u),
             (unsigned long)g_fg.start_n);
    g_fg.start_n = g_fg.start_sum = g_fg.start_max = 0;
    O2nFgPaceStats p;
    o2n_fgp_take(&g_fg.pace, &p);
    if (!p.frames) {
        if (g_fg.pace_alt) {
            O2N_INFO("frame pacing:   pace: off (alternate)");
        }
        return;
    }
    /* Hundredths of a refresh; whole ms. */
    const uint64_t r = O2N_FGD_PERIOD_NS / 100u;
    const uint64_t avg = p.given / p.frames / r, lo = p.given_min / r, hi = p.given_max / r;
    const int64_t n = p.leads ? (int64_t)p.leads : 1;
    O2N_INFO_LONG("frame pacing:   pace%s: %lu game frames shown as %lu pictures, %lu made and "
                  "%lu the game's own; a game frame got %lu.%02lu refreshes on average, "
                  "%lu.%02lu to %lu.%02lu, its present interval %lu times; its first made frame "
                  "left the next game frame's own refresh %ld ms away on average, %ld to %ld "
                  "(%lu of them known), %ld wanted",
                  g_fg.pace_alt ? " on (alternate)" : "", (unsigned long)p.frames,
                  (unsigned long)(p.made + p.copies), (unsigned long)p.made,
                  (unsigned long)p.copies, (unsigned long)(avg / 100u),
                  (unsigned long)(avg % 100u), (unsigned long)(lo / 100u),
                  (unsigned long)(lo % 100u), (unsigned long)(hi / 100u),
                  (unsigned long)(hi % 100u), (unsigned long)p.base,
                  (long)(p.lead_sum / n / 1000000), (long)(p.lead_min / 1000000),
                  (long)(p.lead_max / 1000000), (unsigned long)p.leads,
                  (long)(p.want_sum / n / 1000000));
}

/* The frame pacing report's line for presents of interval 1. */
static void fill_window_log(void)
{
    const uint32_t *n = g_fill.w_n;
    if (n[0] + n[1] + n[2] + n[3]) {
        const uint64_t cpu = g_fill.cpu / 10000u;
        O2N_INFO("frame pacing:   presents without a frame rate of their own: %u shown alone, %u "
                 "with 2 pictures, %u with 3 (%u more with 3 because the display ran short); the "
                 "count went up %u times and down %u, now %u; the game's CPU part %lu.%02lu ms",
                 n[1], n[2], n[3], n[0], g_fill.w_up, g_fill.w_down, g_fill.base,
                 (unsigned long)(cpu / 100u), (unsigned long)(cpu % 100u));
    }
    memset(g_fill.w_n, 0, sizeof(g_fill.w_n));
    g_fill.w_up = g_fill.w_down = 0;
}

void o2n_fg_window_log(uint64_t frames, uint64_t stages_flushed, uint64_t stage_wait_ticks,
                       uint64_t stages)
{
    if (!g_fg.mode || !frames) {
        return;
    }
    fill_window_log();
    uint64_t f_us = g_fg.w_first_timed
                        ? g_fg.w_first_ticks * 625u / 384u / 1000u / g_fg.w_first_timed
                        : 0;
    uint64_t l_us = g_fg.w_later_timed
                        ? g_fg.w_later_ticks * 625u / 384u / 1000u / g_fg.w_later_timed
                        : 0;
    /* Presents with a pair: their push came with the first generate, or
       alone (step 2, slot 0 not shown). */
    uint64_t paired = g_fg.w_first + g_fg.w_alone;
    uint64_t game = paired + g_fg.w_warm;
    uint64_t cpu_us = game ? armTicksToNs(g_fg.w_cpu_ticks) / 1000u / game : 0;
    uint64_t wait_us = stages ? armTicksToNs(stage_wait_ticks) / 1000u / stages : 0;
    /* Step 2 (or auto), or any push alone (frame_generation_delay): the
       pushes alone have a figure of their own. */
    char alone[64] = "";
    if (g_fg.step > 1u || g_fg.target_auto || g_fg.w_alone) {
        uint64_t a_us = g_fg.w_alone_timed
                            ? g_fg.w_alone_ticks * 625u / 384u / 1000u / g_fg.w_alone_timed
                            : 0;
        o2n_snprintf(alone, sizeof(alone), ", push alone %lu.%02lu ms (%u)",
                     (unsigned long)(a_us / 1000), (unsigned long)(a_us % 1000 / 10),
                     g_fg.w_alone_timed);
    }
    /* frame_generation_ahead: each frame generated ahead, from the GPU time
       of the lists (or list parts) that made them. With alternate, whether
       it was on in this summary's frames (it flips after this line). */
    char ahead[96] = "";
    const bool ahead_now = __atomic_load_n(&g_fg.ahead_on, __ATOMIC_RELAXED);
    if (ahead_now || g_fg.ahead_alt || g_fg.w_ahead_timed) {
        uint64_t h_us = g_fg.w_ahead_timed
                            ? g_fg.w_ahead_ticks * 625u / 384u / 1000u / g_fg.w_ahead_timed
                            : 0;
        o2n_snprintf(ahead, sizeof(ahead), "%s, ahead generate %lu.%02lu ms (%u)",
                     !g_fg.ahead_alt ? "" : ahead_now ? ", ahead on (alternate)"
                                                      : ", ahead off (alternate)",
                     (unsigned long)(h_us / 1000), (unsigned long)(h_us % 1000 / 10),
                     g_fg.w_ahead_timed);
    }
    /* The target: auto with its presents at each. */
    char target[128] = "";
    if (g_fg.target_auto) {
        o2n_snprintf(target, sizeof(target),
                     " auto (%lu presents at 60 fps, %lu at 30, %lu switches)",
                     (unsigned long)g_fg.w_at60, (unsigned long)g_fg.w_at30,
                     (unsigned long)g_fg.w_switch);
    } else if (g_fg.step > 1u) {
        o2n_strlcpy(target, " at 30 fps", sizeof(target));
    }
    O2N_INFO_LONG("frame pacing: frame generation%s%s: %lu of %lu presents with generated frames; "
             "shown %lu generated at 1/k, %lu later ones, %lu of the game's own; warm-up %lu, "
             "restarts %lu, %lu game presents shown without it; later presents waited %lu.%02lu ms for an image (%lu, %lu of them "
             "run by a flush); GPU time push + first generate %lu.%02lu ms (%u measured)%s, "
             "later generate %lu.%02lu ms (%u)%s; service thread %lu.%02lu ms a game frame",
             target, g_fg.failed ? " (off after an error)" : "",
             (unsigned long)paired,
             (unsigned long)frames, (unsigned long)g_fg.w_first, (unsigned long)g_fg.w_later,
             (unsigned long)g_fg.w_real, (unsigned long)g_fg.w_warm,
             (unsigned long)g_fg.w_restart, (unsigned long)g_fg.w_plain,
             (unsigned long)(wait_us / 1000),
             (unsigned long)(wait_us % 1000 / 10), (unsigned long)stages,
             (unsigned long)stages_flushed, (unsigned long)(f_us / 1000),
             (unsigned long)(f_us % 1000 / 10), g_fg.w_first_timed, alone, (unsigned long)(l_us / 1000),
             (unsigned long)(l_us % 1000 / 10), g_fg.w_later_timed, ahead,
             (unsigned long)(cpu_us / 1000), (unsigned long)(cpu_us % 1000 / 10));
    ui_window_log();
    O2nFgDisplay d, dg;
    fg_pictures();
    pace_window_log();
    o2n_fgd_take(&g_fg.disp, &d);
    o2n_fgd_take(&g_fg.disp_gpu, &dg);
    O2N_INFO_LONG("frame pacing:   display: %lu pictures modelled from %lu refresh times seen (%lu "
             "before the first); %lu refreshes showed the picture before again: the next one "
             "sent late %lu (the game's frame or a stage came late), sent in time but not done "
             "on the GPU %lu; late were a present's first picture %lu, a later made frame %lu, "
             "the game's own after made ones %lu",
             (unsigned long)d.pictures, (unsigned long)d.edges, (unsigned long)d.blind,
             (unsigned long)d.repeats, (unsigned long)d.sent_late, (unsigned long)d.gpu_late,
             (unsigned long)d.by_kind[O2N_FGD_FIRST], (unsigned long)d.by_kind[O2N_FGD_MADE],
             (unsigned long)d.by_kind[O2N_FGD_OWN]);
    /* Tenths of a ms. */
    const uint64_t lag_avg = g_fg.lag_n ? g_fg.lag_sum / g_fg.lag_n / 100000u : 0;
    const uint64_t lag_lo = g_fg.lag_n ? (uint64_t)g_fg.lag_min / 100000u : 0;
    const uint64_t lag_hi = g_fg.lag_max / 100000u;
    O2N_INFO_LONG("frame pacing:   display by the GPU's end of each picture's list: the service "
             "thread saw them done %lu.%lu ms later on average (%lu.%lu to %lu.%lu ms, %lu "
             "pictures; %lu without a usable GPU time); %lu refreshes showed the picture before "
             "again: sent late %lu, sent in time but not done on the GPU %lu; late were a "
             "present's first picture %lu, a later made frame %lu, the game's own %lu; first "
             "pictures by the time from their work done to their due refresh: late %lu, under "
             "2 ms %lu, 2-4 ms %lu, 4-8 ms %lu, 8 ms to a refresh %lu, a refresh or more %lu",
             (unsigned long)(lag_avg / 10), (unsigned long)(lag_avg % 10),
             (unsigned long)(lag_lo / 10), (unsigned long)(lag_lo % 10),
             (unsigned long)(lag_hi / 10), (unsigned long)(lag_hi % 10),
             (unsigned long)g_fg.lag_n, (unsigned long)g_fg.lag_bad, (unsigned long)dg.repeats,
             (unsigned long)dg.sent_late, (unsigned long)dg.gpu_late,
             (unsigned long)dg.by_kind[O2N_FGD_FIRST], (unsigned long)dg.by_kind[O2N_FGD_MADE],
             (unsigned long)dg.by_kind[O2N_FGD_OWN],
             (unsigned long)dg.first_margin[O2N_FGD_M_LATE],
             (unsigned long)dg.first_margin[O2N_FGD_M_2],
             (unsigned long)dg.first_margin[O2N_FGD_M_4],
             (unsigned long)dg.first_margin[O2N_FGD_M_8],
             (unsigned long)dg.first_margin[O2N_FGD_M_17],
             (unsigned long)dg.first_margin[O2N_FGD_M_MORE]);
    O2N_INFO_LONG("frame pacing:   by the GPU's end, those repeats by the late picture, sent "
             "late / sent in time and not done: a present's first picture %lu / %lu, a later "
             "made frame %lu / %lu, the game's own %lu / %lu; the first pictures not done, by "
             "what came last: the game's frame done after the due refresh %lu, less than 4 ms "
             "before it %lu, frame generation's start on that frame less than 4 ms before it "
             "or after %lu, the picture's send less than 4 ms before it %lu, all 4 to 8 ms "
             "before it %lu, all 8 ms or more before it %lu, no input times %lu",
             (unsigned long)dg.by_cause[O2N_FGD_FIRST][O2N_FGD_C_SENT],
             (unsigned long)dg.by_cause[O2N_FGD_FIRST][O2N_FGD_C_GPU],
             (unsigned long)dg.by_cause[O2N_FGD_MADE][O2N_FGD_C_SENT],
             (unsigned long)dg.by_cause[O2N_FGD_MADE][O2N_FGD_C_GPU],
             (unsigned long)dg.by_cause[O2N_FGD_OWN][O2N_FGD_C_SENT],
             (unsigned long)dg.by_cause[O2N_FGD_OWN][O2N_FGD_C_GPU],
             (unsigned long)dg.first_input[O2N_FGD_I_AFTER],
             (unsigned long)dg.first_input[O2N_FGD_I_TIGHT],
             (unsigned long)dg.first_input[O2N_FGD_I_START],
             (unsigned long)dg.first_input[O2N_FGD_I_SENT],
             (unsigned long)dg.first_input[O2N_FGD_I_WORK],
             (unsigned long)dg.first_input[O2N_FGD_I_FAR],
             (unsigned long)dg.first_input[O2N_FGD_I_NONE]);
    g_fg.lag_n = g_fg.lag_sum = g_fg.lag_max = g_fg.lag_bad = 0;
    g_fg.lag_min = 0;
    g_fg.w_first = g_fg.w_later = g_fg.w_real = g_fg.w_warm = g_fg.w_restart = g_fg.w_plain = 0;
    g_fg.w_alone = g_fg.w_at60 = g_fg.w_at30 = g_fg.w_switch = 0;
    g_fg.w_first_ticks = g_fg.w_later_ticks = g_fg.w_alone_ticks = g_fg.w_ahead_ticks = 0;
    g_fg.w_first_timed = g_fg.w_later_timed = g_fg.w_alone_timed = g_fg.w_ahead_timed = 0;
    g_fg.w_cpu_ticks = 0;
}

void o2n_fg_fini(void)
{
    fg_free();
    g_fg.tried = false;
}

#else /* !O2N_FG_BUILT */

/* Built without limitlessNX (third_party/limitlessnx, or Ounce2NX's uam:
   app/Makefile): frame generation stays off. */
bool o2n_nvn_set_frame_generation(uint32_t mode, uint32_t target, uint32_t flow_pct, void *pack,
                                  size_t pack_size, const char *pack_path)
{
    (void)pack_path;
    (void)target;
    (void)flow_pct;
    (void)pack_size;
    free(pack);
    if (mode != O2N_FG_OFF) {
        O2N_ERR("NVN: frame generation: this runtime was built without it (third_party/"
                "limitlessnx and Ounce2NX's uam, make shader-tools); frame_generation stays off");
    }
    return false;
}

void o2n_nvn_set_frame_generation_ahead(bool on, bool alternate)
{
    (void)on;
    (void)alternate;
}

void o2n_nvn_set_frame_generation_delay(bool on)
{
    (void)on;
}

void o2n_nvn_set_frame_generation_pace(bool on, bool alternate)
{
    (void)on;
    (void)alternate;
}

bool o2n_fg_pace(void)
{
    return false;
}

bool o2n_fg_pace_alternate(void)
{
    return false;
}

void o2n_fg_pace_flip(void)
{
}

void o2n_fg_pace_latch(void)
{
}

uint32_t o2n_fg_slots(uint32_t k)
{
    return k;
}

float o2n_fg_at(uint32_t s, uint32_t k, bool delay)
{
    (void)s;
    (void)k;
    (void)delay;
    return 0.0f;
}

uint64_t o2n_fg_worked(uint64_t a, uint64_t b)
{
    (void)a;
    (void)b;
    return 0;
}

bool o2n_fg_delay(void)
{
    return false;
}

bool o2n_fg_delay_copy(void)
{
    return false;
}

bool o2n_fg_on(void)
{
    return false;
}

bool o2n_fg_ready(uint32_t w, uint32_t h)
{
    (void)w;
    (void)h;
    return false;
}

DkCmdBuf o2n_fg_begin(uint32_t calls)
{
    (void)calls;
    return NULL;
}

void o2n_fg_end(void)
{
}

DkQueue o2n_fg_queue(void)
{
    return NULL;
}

uint32_t o2n_fg_step(uint32_t k)
{
    (void)k;
    return 1;
}

int32_t o2n_fg_interval(int32_t interval)
{
    return interval;
}

int32_t o2n_fg_fill(int32_t interval)
{
    return interval;
}

bool o2n_fg_makes(int32_t interval)
{
    (void)interval;
    return false;
}

void o2n_fg_made(int32_t interval, bool made)
{
    (void)interval;
    (void)made;
}

bool o2n_fg_auto(void)
{
    return false;
}

uint32_t o2n_fg_plan(uint32_t k)
{
    (void)k;
    return 1;
}

void o2n_fg_push_alone(DkCmdBuf cb)
{
    (void)cb;
}

bool o2n_fg_push(DkCmdBuf cb, DkFence *ready, const DkImageView *src, const DkImageRect *sr,
                 DkFence *copied, uint32_t ui, const NvnTexHost *win)
{
    (void)cb;
    (void)ready;
    (void)src;
    (void)sr;
    (void)copied;
    (void)ui;
    (void)win;
    return false;
}

void o2n_nvn_set_frame_generation_ui(bool on, bool alternate, const uint64_t *keys, uint32_t n)
{
    (void)on;
    (void)alternate;
    (void)keys;
    (void)n;
}

void o2n_nvn_set_frame_generation_ui_draws(const uint64_t *keys, uint32_t n)
{
    (void)keys;
    (void)n;
}

bool o2n_fg_ui_now(void)
{
    return false;
}

bool o2n_fg_ui_listed(uint64_t key)
{
    (void)key;
    return false;
}

bool o2n_fg_ui_draw_listed(uint64_t key)
{
    (void)key;
    return false;
}

void o2n_fg_ui_clean(DkCmdBuf cb, const NvnTexHost *t, bool draw)
{
    (void)cb;
    (void)t;
    (void)draw;
}

uint32_t o2n_fg_ui_take(void)
{
    return 0;
}

uint32_t o2n_fg_ui_peek(void)
{
    return 0;
}

void o2n_fg_ui_over(const NvnTexHost *t)
{
    (void)t;
}

bool o2n_fg_ui_plain(uint32_t tag, bool count)
{
    (void)tag;
    (void)count;
    return false;
}

bool o2n_fg_ui_alternate(void)
{
    return false;
}

void o2n_fg_ui_flip(void)
{
}

const DkImage *o2n_fg_generate(DkCmdBuf cb, float t, bool first)
{
    (void)cb;
    (void)t;
    (void)first;
    return NULL;
}

bool o2n_fg_ahead_on(void)
{
    return false;
}

bool o2n_fg_ahead_alternate(void)
{
    return false;
}

void o2n_fg_ahead_flip(void)
{
}

void o2n_nvn_cpu_boost(bool on)
{
    (void)on;
}

bool o2n_fg_paused(void)
{
    return false;
}

void o2n_fg_ahead(DkCmdBuf cb, uint32_t stages, uint32_t k, bool own)
{
    (void)cb;
    (void)stages;
    (void)k;
    (void)own;
}

const DkImage *o2n_fg_ahead_image(uint32_t s)
{
    (void)s;
    return NULL;
}

const DkImage *o2n_fg_real(void)
{
    return NULL;
}

uint32_t o2n_fg_width(void)
{
    return 0;
}

uint32_t o2n_fg_height(void)
{
    return 0;
}

void o2n_fg_failed(void)
{
}

void o2n_fg_plain(void)
{
}

void o2n_fg_sent(uint32_t hold, uint32_t kind, uint32_t slot)
{
    (void)hold;
    (void)kind;
    (void)slot;
}

uint32_t o2n_fg_input_mark(DkGpuAddr *game)
{
    (void)game;
    return 0;
}

void o2n_fg_input(uint32_t in)
{
    (void)in;
}

bool o2n_fg_watch(void)
{
    return false;
}

void o2n_fg_look(bool free, uint64_t t0)
{
    (void)free;
    (void)t0;
}

const char *o2n_fg_name(void)
{
    return "off";
}

uint32_t o2n_fg_gpu_us(void)
{
    return 0;
}

void o2n_fg_window_log(uint64_t frames, uint64_t stages_flushed, uint64_t stage_wait_ticks,
                       uint64_t stages)
{
    (void)frames;
    (void)stages_flushed;
    (void)stage_wait_ticks;
    (void)stages;
}

void o2n_fg_fini(void)
{
}

#endif
