#pragma once

/*
 * Graphics: the game's SDK graphics API, implemented on the Switch 1 stack.
 *
 * gfx.c holds the hooks the game calls. They run on game threads, so they use
 * no libnx state (see GAME_THREAD_OBJS in app/Makefile). Work that needs libnx
 * (nvdrv, vi, binder) is handed to the graphics service thread
 * (gfx_service.c) through a one-request mailbox and waited for.
 *
 * nv and nn::vi run for real on the application's own Switch 1 layer; NVN is
 * implemented in nvn.c and nvn_dk.c.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "o2n/hook.h"

/* Operations of the service thread. */
enum {
    O2N_GFX_OP_NONE = 0,
    /* Present solid frames of colour arg0 (0xRRGGBB), brightening over
       arg1 milliseconds, on the current layer. Returns the first failing
       result. */
    O2N_GFX_OP_SHOW,
    /* Create the game's layer through the game's own ISelfController and
       make it the current layer (once; later calls return 0). */
    O2N_GFX_OP_OPEN_LAYER,
    /* Call arg0 (O2nGfxFn) with arg1 on the service thread and return its
       result: the NVN layer's work that needs libnx (gfx_nvn*.c). */
    O2N_GFX_OP_RUN,
};

typedef uint32_t (*O2nGfxFn)(void *ctx);

#define O2N_GFX_SHOW_TIMEOUT_MS 5000u
#define O2N_GFX_OPEN_TIMEOUT_MS 5000u

typedef struct {
    bool ready;      /* service thread up and the framebuffer configured */
    void *window;    /* NWindow of the game's layer, once open */
    uint32_t frames; /* frames presented so far (service thread) */
    bool overlay;        /* overlay setting: status strip over the game's picture */
    uint32_t fps_limit;  /* fps_limit setting: presents a second at most, 0 = off */
    uint32_t docked_output; /* docked_output setting: 1080 or 720 */
    /* Present upscaler (o2n/upscale.h O2N_UP_*; upscaling setting, games
       without their own): 0 the 2D engine's bilinear stretch. */
    uint32_t upscale;
    /* Scene upscaler (o2n/upscale.h O2N_UP_*; upscaling setting, games with
       scene_upscale): runs in place of the game's stretch of its scene to
       the picture (nvn_dk.c scene_stretch). 0: the game's own stretch. */
    uint32_t scene_upscale;
    /* scene_fxaa: the runtime's FXAA on the scene before its upscale, in
       the DLSS stand-in (nvn_dk.c dlss_upscale) and in place of the game's
       stretch (nvn_dk.c scene_stretch). */
    bool scene_fxaa;
    /* scene_upscale = window: the scene upscaler and scene_fxaa take the
       game's own filtered copy of its picture into its window too
       (nvn_dk.c window_stretch). */
    bool window_copy;
    bool diagnostics;   /* diagnostics setting: rendering dumps on fixed frames */
    bool draw_timing;    /* draw_timing setting: GPU time by draw in sampled frames */
    bool draw_dump_sticks; /* draw_dump_sticks setting: both sticks start a draw dump */
    uint64_t record_buf; /* video_capture: the recording buffer set aside at boot, 0 if none */
    uint64_t limit_ticks; /* fps_limit: ticks the presenting thread slept so far */
    /* present_pacing: ticks the presenting thread slept after presents so
       far (in limit_ticks too), the presents it slept after, its sleep now
       (microseconds) and how many times it halved the sleep so far. */
    uint64_t pace_ticks, pace_presents;
    uint32_t pace_now_us, pace_backoffs;
    /* The service thread's last wait for a swapchain image in a game
       present (ticks), and how many such waits there were so far (nvn_dk.c
       present_frame; present pacing reads them). */
    uint64_t acq_wait;
    uint32_t acq_seq;
    uint64_t present_cpu; /* CPU ticks the presenting thread ran between its presents so far */
    /* With the present gate: CPU ticks the gate's thread ran from the start
       of each shown frame (the gate's hook) to its present, so far. A frame
       not shown runs the game's step too, so a group's present-to-present
       time holds k steps and one draw; this is one step and its draw. */
    uint64_t present_show_cpu;
    uint64_t present_tid; /* the thread ID of the game thread that presents */
    bool nvn_window;     /* NVN presents on the game layer (service thread) */
} O2nGfxRuntime;

void o2n_gfx_enable_audio(uint64_t destroy_event);
void o2n_gfx_vi_present(uint32_t number, uint64_t ticks);
extern O2nGfxRuntime g_o2n_gfx;

/* The SDK functions the runtime replaces (gfx.c). */
extern const O2nHookDef g_o2n_gfx_hooks[];
extern const uint32_t g_o2n_gfx_hook_count;

/* Runs op on the service thread and returns its result. Safe on game threads.
   Fails without the service thread. If op has not finished after timeout_ms
   (libnx waits for display buffers without a timeout), presenting is marked
   stuck: this and every later call fail with a timeout result instead of
   blocking. */
uint32_t o2n_gfx_call(uint32_t op, uint64_t arg0, uint64_t arg1, uint32_t timeout_ms);
/* o2n_gfx_call(O2N_GFX_OP_RUN, fn, ctx). ctx must stay valid until it
   returns; after a timeout the service thread may still use it. */
uint32_t o2n_gfx_run(O2nGfxFn fn, void *ctx, uint32_t timeout_ms);
/* Service thread (O2nGfxFn): the display's vsync event handle to *(uint32_t
   *)out, got once from vi (gfx_service.c). */
uint32_t o2n_gfx_vsync_handle(void *out);
/* Boot: the SDK's nn::os::AttachReadableHandleToSystemEvent (0: none). */
void o2n_gfx_set_attach_event(uint64_t fn);
#define O2N_SDK_ATTACH_EVENT                                                                       \
    "_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE"

/* Service thread side of the mailbox (gfx.c). o2n_gfx_peek: the waiting
   request's operation, arguments and number (requests so far), or
   O2N_GFX_OP_NONE; it stays waiting until o2n_gfx_serve_done answers it.
   The doorbell: o2n_gfx_bell before looking for work, then
   o2n_gfx_wait_bell(seen) sleeps until a request or queued work rings it
   (false: timeout_ns passed, UINT64_MAX for none). o2n_gfx_kick rings it
   (any thread, raw SVCs only). */
uint32_t o2n_gfx_peek(uint64_t arg[2], uint32_t *seq);
void o2n_gfx_serve_done(uint32_t result);
/* How long the waiting request's caller still waits for its answer before it
   takes presenting for stuck; UINT64_MAX when none waits. */
uint64_t o2n_gfx_call_left_ns(void);
uint32_t o2n_gfx_bell(void);
bool o2n_gfx_wait_bell(uint32_t seen, uint64_t timeout_ns);
void o2n_gfx_kick(void);

/* Queued NVN work (nvn.c posts, nvn_dk.c runs), service thread only. o2n_nvn_post_step runs the
   oldest queued call and returns false if there was none.
   o2n_nvn_serve_early answers the waiting request ahead of queued work when
   nothing queued can change its answer (a sync wait whose fence has run and
   whose answer is known now; a pool range's GPU address; a texture's
   set-up) and returns true if it did.
   o2n_nvn_request_ready: the waiting request may be served now: the work
   queued before the service thread first saw it has run (work queued later
   does not hold it up). */
bool o2n_nvn_post_step(void);
bool o2n_nvn_serve_early(void);
/* The game window has a free image, or gets one within ns (true also when
   that cannot be told). Service thread. */
bool o2n_gfx_image_wait(uint64_t ns);
/* Queued NVN work has not all run. Any thread (nvn.c). */
bool o2n_nvn_post_busy(void);
/* gpu_present_wait = game: a queued present waits for a swapchain image
   while later work runs (nvn_dk.c); o2n_nvn_post_step runs it once one is
   free. Service thread. */
bool o2n_nvn_presents_pending(void);
/* Frame generation's pictures done on the GPU go to its display model;
   true while one is still on the GPU (nvn_fg.c). */
bool o2n_fg_watch(void);
bool o2n_nvn_request_ready(void);
/* Converts the GPU timestamps a game thread asked for after a sync wait
   that ended without a service call (nvn.c), and wakes it. Service thread:
   at the top of its loop and wherever it answers requests ahead of queued
   work (o2n_nvn_serve_early). */
void o2n_nvn_ts_serve(void);

/* gfx_service.c, on the launcher's thread before game entry, while the applet
   and sm are still open: nv references, the resource user ID, a framebuffer
   on libnx's default window (the boot layer) and the service thread. Returns
   false (and logs) on failure; the game then runs without graphics and the
   hooks report errors. */
bool o2n_gfx_service_start(void);
/* The runtime heap the graphics start takes, in this order: the GPU
   driver's transfer memory (*tmem), then the boot framebuffers in one
   block (*fb, as libnx's framebufferCreate sizes them). Returns both. */
uint64_t o2n_gfx_start_heap(uint64_t *tmem, uint64_t *fb);
/* Takes both blocks of o2n_gfx_start_heap from the runtime heap now, while
   one free block holds them, and keeps them for the graphics start: libnx
   asks for each in one allocation, and later boot steps (a DLC's tables)
   split the heap's free space. False when they do not fit now. */
bool o2n_gfx_keep_heap(void);
/* Whether o2n_gfx_keep_heap holds them. */
bool o2n_gfx_heap_kept(void);

/* Service thread: the game layer's NWindow for an NVN swapchain. Opens the
   layer if needed and closes the runtime's framebuffer on it (solid colour
   frames stop working on that layer). NULL if there is no game layer. */
void *o2n_gfx_take_window(void);
/* The runtime's function for an NVN name (nvn.c), or NULL. */
void *o2n_nvn_lookup(const char *name);
unsigned o2n_nvn_implemented(void);
/* The game's folder on the card (for the shader pack); boot, before entry. */
void o2n_nvn_set_game_dir(const char *dir);
/* That folder ("" before boot set it). */
const char *o2n_nvn_game_dir(void);
/* Where the shader pack, its fix pack and the sbuf and gsfold tables are
   read from instead (a packed title's files, o2n_boot_set_files); NULL or
   "": the game's folder. Written files (shaders-warm.txt, the draw dump's
   request, modules) stay in the game's folder. Boot, before entry. */
void o2n_nvn_set_assets_dir(const char *dir);
/* The NVN layer's boot self-test (launcher thread, graphics service up). */
void o2n_nvn_selftest(void);
/* Opens the clock sessions the frame pacing summaries read (clkrst). At
   boot, while the runtime's sm session is open; logs the clocks. */
void o2n_nvn_clocks_open(void);

/* Movie frames in native-texture mode (movie.c, game threads). The client
   hands its NVNtexture object and an NVNsync.
   o2n_nvn_movie_texture: size and NVN format of a texture the runtime
   made; false if p is not one.
   o2n_nvn_movie_write: rows of 4-byte pixels, packed at w × 4 bytes, into
   the top-left w × h of the texture; 0 on success (the copy has finished).
   o2n_nvn_movie_signal: signals the sync after that write; 0 on success. */
bool o2n_nvn_movie_texture(const void *p, int *w, int *h, uint32_t *format);
uint32_t o2n_nvn_movie_write(const void *p, const void *rgba, int w, int h);
uint32_t o2n_nvn_movie_signal(void *sync);

/* Packaged-texture diagnostic (nvn.c): re-checks the tracked textures'
   storage and logs a summary if anything changed (always when final).
   Supervisor thread: at each status tick and once at the stop. copy: the
   safe read (o2n_safe_copy) when it works (o2n_commit_safe_reads), else
   NULL: the watched textures are not read (nvn.o runs on game threads and
   may not call it itself). */
void o2n_nvn_pkg_status(bool final, int (*copy)(void *dst, const void *src, size_t n));

/* With diagnostics on: the k-th place the game reads back what the GPU wrote
   (nvnMemoryPoolInvalidateMappedRange): its address, how often, and how
   often the first word was 0. False: no such place. Any thread. */
bool o2n_nvn_readback(uint32_t k, uint64_t *site, uint64_t *calls, uint64_t *zero);

/* Memory census (nvn_dk.c): per NVN pool in lazy memory, the mapped MiB, the
   GPU windows, the share of all-zero pages in a sample, and what the game
   made there (textures by size, buffers); then the rest of lazy memory.
   Supervisor thread: at each status tick and once at the stop. */
void o2n_nvn_mem_status(bool final);
/* For a memory reclaim: fn(ctx, addr, size) for the CPU memory of every NVN
   memory pool. Any thread; reads the pool table without the service (pool
   set-up and teardown are rare, and a reclaim checks every page with the
   kernel). No locks, no faults: it runs while the game's threads are paused.
   fn is called at most O2N_NVN_MAX_POOLS times. */
#define O2N_NVN_MAX_POOLS 8192 /* NVN memory pools alive at once */
void o2n_nvn_pool_spans(void (*fn)(void *ctx, uint64_t addr, uint64_t size), void *ctx);
/* For RAM compression (o2n/zram.h), with o2n_nvn_gpu_pools_on: fn(ctx,
   addr, size) for the CPU memory of NVN pools the GPU may read: the 2 MiB
   windows of a pool that have a GPU memory block, every pool whose memory
   the GPU may see otherwise (a whole-pool block, physical, virtual or
   aliased, shader code, command memory, not page aligned), and the range a
   block is being made over (o2n_nvn_gpu_held). Without
   o2n_nvn_gpu_pools_on: o2n_nvn_pool_spans. Supervisor; no locks, no
   faults. */
void o2n_nvn_gpu_spans(void (*fn)(void *ctx, uint64_t addr, uint64_t size), void *ctx);
/* Whether [addr, addr + size) overlaps what o2n_nvn_gpu_spans reports; *pool
   set if it overlaps an NVN pool's memory at all. The service thread
   publishes the range of a block it makes before it maps that memory
   (gpu_commit) and keeps it published until the next one, after the
   block's window is in the pool: a supervisor that marked a chunk busy and
   then fenced either sees that range here, or the service thread's map
   sees the chunk busy and waits for it (o2n_commit_range, zram.c zin). */
bool o2n_nvn_gpu_held(uint64_t addr, uint64_t size, bool *pool);
void o2n_nvn_gpu_pools_on(bool on);

/* present_gate (o2n/pgate.h, o2n/config.h). Setup: boot, before the game,
   with the fps_limit setting, the line's max<k> (0: none) and the
   present_gate_keep keys (n 0: frames not shown keep what the last shown
   frames did not all do, nvn_dk.c). The gate: one game frame begins on the
   thread that presents; the low byte of *reg (the game's own choice) becomes
   1 when it is shown, 0 when not (the probe veneer of the gate's
   instruction, o2n/gamelog.h). */
void o2n_nvn_pgate_setup(uint32_t fps_limit, uint32_t k_max, const uint64_t *keep, uint32_t n);
void o2n_nvn_present_gate(uint64_t *reg);

/* frame_steps (o2n/pgate.h, o2n/config.h). Setup: boot, before the game,
   with the fps_limit setting and the line's max<k> (0: none). The hook: a
   frame in which the game runs several of its steps begins on the thread
   that presents; *reg becomes its steps, or 0 when the present gate began
   that frame as not shown (the frame stays the gate's). The present that
   ends a frame of steps is held for the refreshes fps_limit asks for (the
   probe veneer of the line's instruction, o2n/gamelog.h). With *reg >> 32
   at O2N_STEPS_ASK_NOW (any thread) *reg becomes the steps of the frame in
   progress; at O2N_STEPS_ASK_ONE a frame of one step begins and *reg
   becomes 0. */
void o2n_nvn_frame_steps_setup(uint32_t fps_limit, uint32_t k_max);
void o2n_nvn_frame_steps(uint64_t *reg);

/* gpu_swapchain_images: screen images of each game window, 2..4; 0 as many
   as the window has textures (2 or 3). Boot, before the game makes its
   windows. */
void o2n_nvn_set_swapchain_images(uint32_t n);

/* present_pacing (o2n/config.h; nvn.c present_pace): set at boot. */
void o2n_nvn_set_present_pacing(bool on);
bool o2n_nvn_present_pacing(void);

/* scene_gpu_time (o2n/config.h). Setup: boot, before the game, with the
   frame rate dynamic resolution aims for (the fps limit, or with the present
   gate the rate of its least k; 0: dynamic resolution is off, the hook
   leaves the register alone) and the line's hold (NULL or counts of 0:
   none). The hook (the probe veneer of the line's instruction,
   o2n/gamelog.h, on the game thread that runs the controller): *reg becomes
   the GPU time in nanoseconds of the last shown frame the runtime timed
   (with the present gate: all of its group's frames), times that rate / 60:
   a frame that fills its budget reads as one full refresh.
   Unchanged before the first timed frame. With a hold: when the
   controller's count (as the hold describes it) says it acts, *reg is the
   hold figure until the frames presented after that are timed (nvn.c).
   aim: scene_aim (o2n/config.h), 50..100: the figure is times 100 / aim,
   so a frame that fills that share of its budget reads as a full one. */
typedef struct {
    uint32_t over, under, hold; /* per mille of a 60 Hz refresh */
    uint32_t over_n, under_n;   /* frames in a row */
} O2nSceneGpuHold;
void o2n_nvn_scene_gpu_time_setup(uint32_t fps_limit, uint32_t aim, const O2nSceneGpuHold *hold);
void o2n_nvn_scene_gpu_time(uint64_t *reg);

/* The live scene size (scene_size live.lo/live.hi, o2n/livesize.h): the
   address of the 64-bit word the profile's code reads (any time: boot
   builds it into the live words before the setup), and the setup (boot,
   before the game): render size rw x rh, floor fw x fh, steps of sw x sh,
   dynamic: dynamic resolution moves the size (the scene GPU time figure must
   run too: o2n_nvn_scene_gpu_time_setup with the rate aimed for). Without
   it the word holds 0x0. */
uint64_t o2n_nvn_live_addr(void);
void o2n_nvn_live_setup(uint32_t rw, uint32_t rh, uint32_t fw, uint32_t fh, uint32_t sw,
                        uint32_t sh, bool dynamic);

/* nvn_discard_pool (o2n/config.h): the pool slot whose textures that are not
   render targets are discarded, 0 for none. Boot, before the game. */
void o2n_nvn_set_discard_pool(uint32_t slot);

/* gpu_barrier_l2 (o2n/config.h, O2N_BARRIER_L2_*). Boot, before the game. */
void o2n_nvn_set_barrier_l2(uint32_t mode);

/* gpu_bind_cache (o2n/config.h, O2N_BIND_CACHE_*). Boot, before the game. */
void o2n_nvn_set_bind_cache(uint32_t mode);

/* gpu_gs_fold (o2n/config.h, O2N_GS_FOLD_*). Boot, before the game. */
void o2n_nvn_set_gs_fold(uint32_t mode);
/* gpu_subtiling (o2n/config.h): the value for every pixel shader loaded from
   here on, 0: each module's own. Boot, before the game. */
void o2n_nvn_set_subtiling(uint32_t value);


/* gpu_async_submit (o2n/config.h): queued queue work on or off. Boot, before
   the game, with the service thread up. */
void o2n_nvn_set_async_submit(bool on);

/* gpu_render_condition (o2n/config.h, O2N_RENDER_COND_*). Boot, before the
   game. */
void o2n_nvn_set_render_cond(uint32_t mode);

/* gpu_sync_ahead (o2n/config.h, O2N_SYNC_AHEAD_*). Boot, before the game. */
void o2n_nvn_set_sync_ahead(uint32_t mode);
/* gpu_frame_ahead (o2n/config.h, O2N_FRAME_AHEAD_*). Boot, before the game. */
void o2n_nvn_set_frame_ahead(uint32_t mode);

/* gpu_clear_skip (o2n/config.h, O2N_CLEAR_SKIP_*). Boot, before the game. */
void o2n_nvn_set_clear_skip(uint32_t mode);

/* gpu_tiled_cache (o2n/config.h, O2N_TILED_CACHE_*). Boot, before the game. */
void o2n_nvn_set_tiled_cache(uint32_t mode);
/* gpu_cached_pools (o2n/config.h, O2N_CACHED_POOLS_*). Boot, before the game. */
void o2n_nvn_set_cached_pools(uint32_t mode);
/* gpu_uncached_pools (o2n/config.h, O2N_CACHED_POOLS_*). Boot, before the game. */
void o2n_nvn_set_uncached_pools(uint32_t mode);
/* gpu_map_headroom_mib (boot). */
void o2n_nvn_set_map_headroom(uint32_t mib);
/* gpu_map_quick (o2n/gpumap.h): small GPU maps that fit above the 4 MiB
   floor are made at once instead of waiting for the headroom. */
void o2n_nvn_set_map_quick(bool on);
/* gpu_map_first (o2n/gpumap.h): a GPU map that waits for memory holds the
   game's own maps back meanwhile, at most half the time. */
void o2n_nvn_set_map_first(bool on);
/* gpu_map_first holds opened so far, and of them those opened past the
   hold time (o2n/gpumap.h o2n_gpu_first_force). */
uint32_t o2n_nvn_map_first_windows(void);
uint32_t o2n_nvn_map_first_forced(void);
/* GPU maps of new memory so far that waited 20 ms or more (and their waits
   in all, ms), and those refused for want of room. */
void o2n_nvn_map_waits(uint32_t *slow, uint64_t *slow_ms, uint32_t *refused);
/* shader_prefetch_mib (o2n/config.h): 0 keeps 512 entries and 8 MiB. */
void o2n_nvn_set_shader_prefetch(uint32_t mib);

/* gpu_ordered_dither (o2n/config.h, O2N_DITHER_*). Boot, before the game. */
void o2n_nvn_set_dither(uint32_t mode);
/* gpu_timestamps (o2n/config.h, O2N_TS_*). Boot, before the game. */
void o2n_nvn_set_timestamps(uint32_t mode);
/* Shader swaps in effect (game.ini shader_swap lines whose option is on):
   the game's shader with key from[i] is loaded as the pack's module to[i]. */
void o2n_nvn_set_shader_swaps(const uint64_t *from, const uint64_t *to, uint32_t n);
/* Pixel shaders loaded without their depth output (game.ini
   shader_depth_off lines whose option is on, o2n/config.h). Boot, before
   the game. */
void o2n_nvn_set_shader_depth_off(const uint64_t *keys, uint32_t n);
/* gpu_bisect (o2n/bisect.h): the listed shaders and the phase length. Boot,
   before the game. */
void o2n_nvn_set_bisect(const uint64_t *keys, uint32_t n, uint32_t phase_ms);
/* gpu_skip: draws and compute dispatches that use one of these shaders are
   left out (a diagnostic). Boot, before the first draw. */
#define O2N_SKIP_MAX 64u
/* Waits up to ms while the replay thread writes a GPU fault report, so a
   game that stops on the failed GPU work does not cut it off. */
void o2n_nvn_fault_report_wait(uint32_t ms);
void o2n_nvn_set_skip(const uint64_t *keys, uint32_t n);
/* gpu_marks: a GPU timestamp before each draw and dispatch, so a GPU fault
   report names the last one the GPU passed (a diagnostic). Boot. */
void o2n_nvn_set_marks(bool on);
/* gpu_readback (a diagnostic, default off): with diagnostics, the pass
   readback and the periodic diagnostic frames (texel copies of the
   runtime's own at the end of each pass, frame capture, screen dump). Boot. */
void o2n_nvn_set_readback(bool on);
/* gpu_copy_check (a diagnostic, default off): each buffer-to-texture copy's
   source is hashed when the game records the copy, when the runtime replays
   it and as the GPU reads it (nvn_priv.h NvnCopyCheck). Boot. */
void o2n_nvn_set_copy_check(bool on);
/* gpu_frame_wait (0 off, 1 count, 2 on; o2n/config.h): at each present the
   service thread fences the frame's work; the game's next present checks
   that fence and, with on, waits for it. Boot. */
void o2n_nvn_set_frame_wait(uint32_t mode);
/* gpu_block_reuse (o2n/blockkeep.h): the GPU blocks of finalized pools are
   kept for a pool made again over the same memory. Boot. */
void o2n_nvn_set_block_reuse(bool on);
/* An O2nGfxFn for o2n_gfx_run, ctx a uint64_t[2] {address, size}: the kept
   blocks over that memory go (the gate, before an SVC that names it). */
uint32_t o2n_nvn_kept_drop(void *ctx);
/* The memory reclaim needs memory urgently: every kept block goes at the
   service thread's next present. Any thread. */
void o2n_nvn_kept_flush_ask(void);
/* gpu_passthrough_test (a diagnostic, default off): the boot GPU bench runs
   (also without diagnostics) and draws through a hardware pass-through
   geometry shader too (nvn_bench.c). Boot. */
void o2n_nvn_set_passthrough_test(bool on);
/* gpu_present_wait (O2N_PRESENT_WAIT_*, o2n/config.h; default service).
   game: a present without a free swapchain image waits while later work runs
   (nvn_dk.c pending presents), and the game waits for its window texture
   instead (nvn.c nvnWindowAcquireTexture). display: it waits there until the
   GPU has finished the frame of its last present and the display has let go
   of the image that goes into. alternate: the two in turn, a frame pacing
   summary each. Boot. */
void o2n_nvn_set_present_wait(uint32_t mode);
/* frame_generation (O2nFrameGen, o2n/config.h): frames made between the
   game's own (nvn_fg.c), for presents of interval 2 to 4. Needs
   o2n_nvn_set_present_wait other than service. target:
   frame_generation_target, the frames a second shown (60, or 30: presents of
   interval 3 and 4 only, or O2N_FG_TARGET_AUTO: each present by its
   interval, o2n/fgsched.h; another value counts as 60). flow_pct: the flow scale in
   percent, 25 to 100 (0: the generator's default). pack: the network pack's bytes
   (NULL when it is missing), from malloc: the call takes it, keeps it while
   frame generation is on and frees it otherwise; pack_path: where it was
   read, for the log (O2N_FG_PACK_PATH or O2N_PACKED_FG_PACK). Returns
   whether frame generation is on; when it is not, it logged why. Boot. */
bool o2n_nvn_set_frame_generation(uint32_t mode, uint32_t target, uint32_t flow_pct, void *pack,
                                  size_t pack_size, const char *pack_path);
/* frame_generation_ahead (o2n/config.h): a present's later made frames are
   generated right after its first picture is presented, not each just
   before its own present (nvn_fg.c o2n_fg_ahead); alternate: on and off
   at every frame pacing summary, starting on. Boot, after
   o2n_nvn_set_frame_generation. */
void o2n_nvn_set_frame_generation_ahead(bool on, bool alternate);
/* frame_generation_delay (o2n/config.h): every shown picture one refresh
   later (nvn_dk.c present_fg). Boot, after o2n_nvn_set_frame_generation. */
void o2n_nvn_set_frame_generation_delay(bool on);
/* frame_generation_pace (o2n/config.h): the pictures follow the game's
   real frame time (o2n/fgpace.h); alternate: on and off at every frame
   pacing summary, starting on. Boot, after o2n_nvn_set_frame_generation. */
void o2n_nvn_set_frame_generation_pace(bool on, bool alternate);
/* frame_generation_ui (o2n/config.h): the picture is copied after each
   dispatch of one of the n compute shaders keys (pack keys, a shader_swap
   replacement's own), and limitlessNX gets a UI mask of each game frame
   (nvn_fg.c o2n_fg_ui_clean); alternate: on and off at every frame pacing
   summary, starting on. Boot, after o2n_nvn_set_frame_generation. */
void o2n_nvn_set_frame_generation_ui(bool on, bool alternate, const uint64_t *keys, uint32_t n);
/* frame_generation_ui_draw (o2n/config.h): the picture is copied just
   after a draw of one of the n pixel shader keys on a target of the
   copies' size and format, in a frame with a copy only if nothing else was
   drawn onto it since (nvn_dk.c ui_after_draw). Boot, with
   o2n_nvn_set_frame_generation_ui. */
void o2n_nvn_set_frame_generation_ui_draws(const uint64_t *keys, uint32_t n);
/* The game asked for its CPU boost (on: SetCpuBoostMode FastLoad, which on
   a Switch 1 lowers the GPU to 77 MHz while it loads) or for it off
   (o2n_ipc_set_boost_hook). Frame generation pauses while it is on: the
   game's own frames are shown, and it starts again with a warm-up. Any
   thread. */
void o2n_nvn_cpu_boost(bool on);
/* gpu_serialize (a diagnostic): 1 wait for the GPU after each list sent, 2
   before queued calls other than queue work, 3 before each list for the
   other queues, 4 as 3 with only a fence for an idle queue, 5 before each
   list for the queue's own earlier work. Never for a queue whose last
   list waits for an event: another queue's later list may signal it. Boot. */
void o2n_nvn_set_serialize(uint32_t mode);
/* gpu_zcull (a diagnostic): 0 every game queue gets a zcull context, 1 the
   first only, 2 none. Boot, before the game makes its queues. */
void o2n_nvn_set_zcull(uint32_t mode);
/* gpu_target_barrier (O2N_TARGET_BARRIER_*, o2n/config.h): off leaves out
   the barrier at a change of render targets after draws the game put no
   barrier behind; alternate switches it at every frame pacing summary. Boot. */
void o2n_nvn_set_target_barrier(uint32_t mode);
/* gpu_l2_wait: bit 1 SetReference before each L2 cache flush in a list,
   as the Switch 1 driver sends it at a game barrier; bit 2 also at each
   list's end and before a lone fence, ahead of deko3d's L2 flush after
   every queue flush. Boot. */
void o2n_nvn_set_l2_wait(uint32_t mode);
/* gpu_list_split off: a game submit's replay is not handed to the GPU in
   timed parts (the split past half the command ring stays). Boot. */
void o2n_nvn_set_list_split(bool on);
/* gpu_kick_split (o2n/config.h). Boot, before the game. */
void o2n_nvn_set_kick_split(bool on);
/* gpu_dry_fence, gpu_replay_rare (o2n/config.h). Boot, before the game. */
void o2n_nvn_set_dry_fence(bool on);
void o2n_nvn_set_replay_rare(bool on);
/* The run watchdog (boot.c): calls in a row (one each 500 ms) in which the
   GPU passed no sent list, and the report it logs then (queue progress,
   gpu_marks). */
uint32_t o2n_nvn_gpu_stall_ticks(void);
void o2n_nvn_gpu_brief(char *out, size_t n);
void o2n_nvn_hang_report(void);
/* After that report at a GPU stall, on a thread of its own (it may stop in a
   deko3d error): what the driver says of each queue's last submission,
   whether the GPU still runs a fence on a queue nothing else uses (made
   with diagnostics on), and the queue progress after that fence's cache
   flush. Once a device. */
void o2n_nvn_stall_probe(void);
/* Each queue's GPU channel error state, for the heartbeat. */
void o2n_nvn_channel_brief(char *out, size_t n);

/* texture_size (o2n/config.h O2nConfig): the longest texture side drawn, 0
   for full detail. Boot, before the game runs. */
void o2n_nvn_set_texture_size(uint32_t size);
/* gpu_max_anisotropy (o2n/config.h): 0 for the game's own. Boot. */
void o2n_nvn_set_max_anisotropy(uint32_t max);

/* Stall report (nvn_dk.c), run on the graphics service thread through
   o2n_gfx_run: logs the NVN service calls since the last report, each
   queue's GPU progress and the syncs the GPU has not passed. Waits at most
   1 us per fence. */
uint32_t o2n_nvn_health(void *ctx);
/* At the game's stop: each NVN queue's GPU channel error state, and a
   failed channel's fault. Any thread. */
void o2n_nvn_stop_gpu_report(void);
/* Frame pacing (nvn_dk.c), run on the graphics service thread through
   o2n_gfx_run when the game goes to the background: logs the summary of the
   frames since the last one (at least 60), which a game closed from HOME
   would otherwise never log. */
uint32_t o2n_nvn_window_flush(void *ctx);
/* Overlay (nvn_dk.c), graphics service thread, between requests: when the
   game has not presented for a second, presents its last picture again with
   the status strip and a stall banner. Cheap when there is nothing to do. */
void o2n_nvn_idle(void);
/* The graphics service thread's handle (0 before it starts). */
uint32_t o2n_gfx_service_handle(void);

/* The GPU driver's memory for this process (gfx_service.c): the transfer
   memory nvdrv got at its Initialize. nvdrv's GetStatus (command 6) answers
   0x20 bytes of status, whose first four words the Switch 1 SDK passes on in
   nv::GetGraphicsMemoryInfo (their meaning is not known; sizes gets them),
   and an nv error: O2N_NV_OUT_OF_MEMORY when that memory is used up.
   Returns the IPC result. Any thread. */
#define O2N_NV_OUT_OF_MEMORY 0x1000u
uint32_t o2n_nv_status(uint32_t sizes[4], uint32_t *nv_error);
/* "24 MiB, GetStatus a/b/c/d KiB" for the log. */
void o2n_nv_status_text(char *buf, size_t cap);
/* After a GPU memory block or nvmap call failed: true if GetStatus says the
   GPU driver's memory is used up. Then the game stops (O2N_STOP_GPU_MEMORY,
   once, with the log line naming what), as the Switch 1 SDK stops a game;
   carrying on makes the GPU driver's own process stop, which takes the
   whole system down. */
bool o2n_nv_out_of_memory(const char *what);
/* True while a caller holds the service mailbox, queued NVN work has not
   all run (a request now would wait for it), or the service is stuck; *op
   is the last operation posted. Any thread. */
bool o2n_gfx_busy(uint32_t *op);
/* A service operation overran its deadline: graphics calls fail from now on. */
bool o2n_gfx_stuck(void);
/* Raises the calling thread one priority step while it waits, as a caller
   of the service thread does (gfx.c boost_caller): woken, it does not queue
   behind a busy thread of its own priority on its core. Returns the
   priority o2n_gfx_unboost puts back, or -1. Game threads (raw SVCs). */
int32_t o2n_gfx_boost(void);
void o2n_gfx_unboost(int32_t prio);

/* caller_priority (o2n/config.h): whether a game thread that waited for the
   service thread gets its own priority back. Boot, before the game. */
void o2n_gfx_set_caller_priority(bool own);

/* asm (hook_asm.s): the shared entries of unimplemented hooks and NVN
   functions. Both take the index in w17. */
void o2n_hook_missing_entry(void);
#define O2N_NVN_STUBS 1024
#define O2N_NVN_STUB_BYTES 8
extern const uint8_t o2n_nvn_missing_stubs[];
