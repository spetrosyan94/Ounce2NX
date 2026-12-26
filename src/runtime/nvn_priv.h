#pragma once

/*
 * The NVN layer's shared state: nvn.c (entry points, on game threads) and
 * nvn_dk.c (deko3d, on the graphics service thread).
 *
 * Game threads record commands and keep the in-place records. Everything
 * that needs libnx or IPC (device, queues, memory blocks, fences, the
 * swapchain, image creation, sampler descriptors, shader loading, replay)
 * runs on the service thread, through o2n_gfx_run.
 *
 * Tables are fixed arrays. A slot is 1-based in the game's record (0 = none)
 * and is taken and freed under g_nvn.lock.
 */

#include <deko3d.h>
#include <stdbool.h>
#include <stdint.h>

#include "o2n/gfx.h"
#include "o2n/gsfold.h"
#include "o2n/held.h"
#include "o2n/nvn_abi.h"
#include "o2n/nvn_cmd.h" /* IWYU pragma: export */
#include "o2n/pgate.h"
#include "o2n/spanset.h"
#include "o2n/spin.h"
#include "o2n/upscale.h"

/* A game can keep more than 2048 pools alive at once. */
#define NVN_MAX_POOLS O2N_NVN_MAX_POOLS
#define NVN_MAX_QUEUES 8
#define NVN_MAX_SYNCS 4096
#define NVN_MAX_WINDOWS 2
#define NVN_TEX_BLOCK 1024
#define NVN_TEX_BLOCKS 64 /* 65536 textures */
#define NVN_PROG_BLOCK 1024
#define NVN_PROG_BLOCKS 32 /* 32768 programs */

/* RPC deadline for ordinary service-thread work; waits poll in slices. */
#define NVN_RPC_MS 20000u
#define NVN_WAIT_SLICE_NS 2000000ull

/* --- recorded commands (nvn_cmd.h records) -------------------------------- */

enum {
    OP_RENDER_TARGETS = 1,
    OP_VIEWPORTS,
    OP_DEPTH_RANGES,
    OP_SCISSORS,
    OP_CLEAR_COLOR,
    OP_CLEAR_DS,
    OP_PROGRAM,
    OP_UBO,
    OP_SSBO,
    OP_TEXTURE,
    OP_IMAGE,
    OP_VBUF,
    OP_VATTRIB,
    OP_VSTREAM,
    OP_BLEND,
    OP_COLOR,
    OP_CHMASK,
    OP_DEPTH_STENCIL,
    OP_POLYGON,
    OP_MULTISAMPLE,
    OP_TEX_POOL,
    OP_SAMP_POOL,
    OP_DRAW,
    OP_DRAW_IDX,
    OP_DRAW_INDIRECT,
    OP_DRAW_IDX_INDIRECT,
    OP_DISPATCH,
    OP_BARRIER,
    OP_FENCE,
    OP_WAIT,
    OP_COPY_BUF,
    OP_COPY_B2T,
    OP_COPY_T2T,
    OP_PRIM_RESTART,
    OP_PATCH_SIZE,
    OP_POLY_OFFSET,
    OP_STENCIL,
    OP_RAST_DISCARD,
    OP_COUNTER,
    OP_DEPTH_BOUNDS,
    OP_TILED_CACHE, /* nvnCommandBufferSetTiledCacheAction / TileSize */
    OP_UNSUPPORTED, /* a command the replay cannot do: payload names it */
    OP_COPY_T2B,    /* nvnCommandBufferCopyTextureToBuffer */
    OP_STATE,       /* small dynamic state: RecWords, words[0] an ST_* */
    OP_CLEAR_TEX,   /* nvnCommandBufferClearTexture{,i,ui}: RecClearTex */
    OP_DISPATCH_INDIRECT, /* nvnCommandBufferDispatchComputeIndirect: RecBuffer addr */
    OP_UPDATE_UBO,  /* nvnCommandBufferUpdateUniformBuffer: RecUpdateUbo */
    OP_REPORT_VALUE, /* nvnCommandBufferReportValue: RecBuffer (slot = value, addr) */
    OP_RESOLVE,     /* nvnCommandBuffer{,Tiled}Downsample{,TextureView}: RecResolve */
    OP_EVENT,       /* nvnCommandBufferSignalEvent / WaitEvent: RecEvent */
    OP_CLEAR_BUF,   /* nvnCommandBufferClearBuffer: RecClearBuf */
    OP_MULTI_DRAW_COUNT, /* nvnCommandBufferMultiDraw{Arrays,Elements}IndirectCount */
    OP_SEP_TEXTURE, /* nvnCommandBufferBindSeparateTexture(s): RecHandle */
    OP_SEP_SAMPLER, /* nvnCommandBufferBindSeparateSampler(s): RecHandle */
    OP_DEFER,         /* NVN2 Bind*Deferred, Push*ConstantsDeferred: RecDefer */
    OP_PUSH_CONST,    /* nvnCommandBufferPush{Graphics,Compute}Constants: RecPush */
    OP_COUNT
};

/* gpu_timestamps (O2N_TS_*), for nvnDeviceGetTimestampInNanoseconds. */
uint32_t o2n_nvn_ts_mode(void);

typedef struct {
    uint32_t tex; /* texture slot, 0 none */
    uint32_t reserved;
    NvnView view;
} RecTarget;

typedef struct {
    uint32_t ncolor;
    uint32_t reserved;
    RecTarget depth;
    RecTarget color[8];
} RecRenderTargets;

typedef struct {
    uint32_t first, n;
    float v[];
} RecFloats;

typedef struct {
    uint32_t first, n;
    int32_t v[];
} RecInts;

typedef struct {
    uint32_t index, mask;
    uint32_t rgba[4];
} RecClearColor;

typedef struct {
    float depth;
    uint32_t depth_mask, stencil, stencil_mask;
} RecClearDs;

typedef struct {
    uint32_t prog; /* program slot */
    uint32_t stages;
} RecProgram;

typedef struct {
    uint32_t stage, slot;
    uint64_t addr;
    uint64_t size;
} RecBuffer;

typedef struct {
    uint32_t stage, slot;
    uint64_t handle;
} RecHandle;

/* A deferred bind or push (NVN2 Bind*Deferred, Push*ConstantsDeferred):
   the plain record it becomes follows (op, its payload). At each submit,
   defer_snapshot copies n bytes from the game's src into that payload at
   at. */
typedef struct {
    uint32_t op;
    uint16_t at, n;
    uint64_t src;
} RecDefer;

/* NVN2 push constants: a group of 8 blocks of 0x100 bytes for the graphics
   stages and one for compute, which their shaders read as constant bank 24
   (nvn_pack.h O2N_PACK_CBUF_PUSH): block b from byte b * 0x100. */
#define O2N_PUSH_BLOCK 0x100u
#define O2N_PUSH_GROUP 0x800u
typedef struct {
    uint16_t compute;
    uint16_t offset; /* in the group */
    uint32_t size;   /* a multiple of 4, like offset */
    uint8_t data[];
} RecPush;

typedef struct {
    uint32_t n, reserved;
    uint32_t words[];
} RecWords;

/* OP_UNSUPPORTED words[0]: what the replay cannot do (nvn_dk.c names them). */
enum {
    U_XFB_BEGIN = 1,
    U_XFB_END,
    U_XFB_BIND,
    U_XFB_DRAW,
    U_XFB_PAUSE,
    U_XFB_RESUME,
    U_DRAW_TEXTURE,
    U_SUBROUTINES,
    U_CONDITIONAL,
    U_COUNT
};

/* OP_STATE words[0]; the values follow (floats as their bits). */
enum {
    ST_ALPHA_REF = 1,   /* ref */
    ST_BLEND_COLOR,     /* r, g, b, a */
    ST_LINE_WIDTH,      /* width */
    ST_POINT_SIZE,      /* size */
    ST_SAMPLE_MASK,     /* mask */
    ST_CONSERVATIVE,    /* enable */
    ST_DILATE,          /* conservative raster dilate */
    ST_SUBPIXEL_BIAS,   /* x bits, y bits */
    ST_DEPTH_CLAMP,     /* enable */
    ST_TESS_OUTER,      /* 4 levels */
    ST_TESS_INNER,      /* 2 levels */
    ST_COVERAGE_TABLE,  /* 16 factors */
    ST_VIEWPORT_SWIZZLE, /* first, n, then a word per viewport: x, y, z, w bytes */
    ST_RENDER_ENABLE,   /* enable */
    ST_COMPUTE_ENABLE,  /* enable (NVN2) */
    ST_COPY_ENABLE,     /* enable (NVN2) */
    ST_DISCARD_COLOR,   /* target */
    ST_DISCARD_DS,
    ST_RESOLVE_DEPTH,
    ST_PROVOKING, /* mode: 0 first vertex, 1 last (NVN2) */
    ST_RENDER_COND, /* NVN mode (0 draw while equal, 1 while not), address low, high */
};

typedef struct {
    RecTarget dst;
    NvnCopyRegion r;
    uint32_t mask, reserved;
    uint32_t rgba[4]; /* raw words: floats, or integers for the i/ui variants */
} RecClearTex;

typedef struct {
    uint64_t ubo;
    uint32_t ubo_size, off, size, reserved;
    uint8_t data[];
} RecUpdateUbo;

typedef struct {
    RecTarget src, dst;
} RecResolve;

typedef struct {
    uint64_t gpu;   /* the event's 32-bit value */
    uint32_t wait;  /* 0 signal, 1 wait */
    uint32_t mode;  /* NVNeventSignalMode / NVNeventWaitMode */
    uint32_t loc;   /* NVNeventSignalLocation */
    uint32_t value;
} RecEvent;

typedef struct {
    uint64_t dst, size;
    uint32_t value, reserved;
} RecClearBuf;

typedef struct {
    uint32_t prim, type; /* type: NVNindexType, or ~0u for arrays */
    uint64_t ib, indirect, count;
    uint32_t max, stride;
} RecMultiDraw;

typedef struct {
    uint64_t addr;
    uint32_t n, reserved;
} RecPool;

typedef struct {
    uint32_t prim, first, count, base_instance, instances, reserved;
} RecDraw;

typedef struct {
    uint32_t prim, type, count, base_instance, instances;
    int32_t base_vertex;
    uint64_t ib;
} RecDrawIdx;

typedef struct {
    uint32_t prim, type;
    uint64_t ib, indirect;
} RecDrawIndirect;

typedef struct {
    uint64_t src, dst, size;
    uint32_t flags, reserved;
} RecCopyBuf;

typedef struct {
    uint64_t src;
    int64_t row, image;
    RecTarget dst;
    NvnCopyRegion r;
    uint32_t flags;
    /* gpu_copy_check: the source's CPU address, the bytes checked from its
       start, their hash when the copy was recorded and the pool they were
       found in (slot, serial). check_n 0: not hashed when recorded (the
       replay looks the source up itself). check_k: the bytes to check;
       check_presents: the presents the game had queued when it recorded the
       copy. */
    uint32_t check_slot, check_serial;
    uint64_t check_cpu, check_n, check_hash, check_k;
    uint32_t check_presents, check_pad;
} RecCopyB2T;

/* gpu_copy_check (a diagnostic, o2n_nvn_set_copy_check): each
   buffer-to-texture copy's source is hashed when the game records the copy,
   again when the service thread replays it, and as the GPU reads it (a copy
   of the same bytes into a block of the runtime's own, read once a fence
   after it passed). At most the first NVN_COPY_CHECK_MAX bytes. */
#define NVN_COPY_CHECK_MAX 0x10000u

/* How many presents the game had queued since it recorded a copy, by 0, 1,
   2 or more. */
#define NVN_COPY_LAGS 3u

typedef struct {
    uint64_t checked;     /* copies with a hash when recorded */
    uint64_t replay_only; /* copies the replay found and hashed itself */
    uint64_t lost;        /* copies neither the record nor the replay found */
    uint64_t no_pool;     /* not checked: no pool holds the source */
    uint64_t no_cpu;      /* not checked: the source's pool has no CPU access */
    uint64_t unreadable;  /* not checked: the source's memory is not readable now */
    uint64_t gone;        /* the source's pool gone or made again by the replay */
    uint64_t cpu_changed; /* the CPU's bytes changed between record and replay */
    uint64_t gpu_same;    /* the GPU read the bytes hashed when recorded */
    uint64_t gpu_other;   /* the GPU read other bytes */
    uint64_t no_probe;    /* every GPU probe was still waiting */
    /* Every copy at its replay, and every probe when its fence was seen
       passed (at most a present late), by the presents queued since the
       record: the game's upload buffers come round again after 2. */
    uint64_t lag_replay[NVN_COPY_LAGS], lag_gpu[NVN_COPY_LAGS];
} NvnCopyCheck;

extern uint32_t g_nvn_copy_check;
extern NvnCopyCheck g_nvn_cc;

/* gpu_frame_wait (o2n/gfx.h o2n_nvn_set_frame_wait). A Switch 2 GPU has long
   finished a frame by the time the game is two frames further on, and a game
   may count on that: Mewgenics writes its upload memory again two frames
   later and waits for nothing. Here the replay and a slower GPU can still be
   on that frame. At each present the service thread fences the work before
   it (before the present's own wait for the display) and publishes the
   fence's semaphore in slot present % NVN_FW_SLOTS, presents counted from 1
   on both sides; seq is odd while it writes; sem NULL: no fence (nothing to
   wait for). The game thread's next present checks the fence of the one
   before it. */
#define NVN_FW_SLOTS 4u

typedef struct {
    uint32_t seq, present;
    volatile uint32_t *sem;
    uint32_t val, pad;
    uint64_t at; /* the tick it was published at */
} NvnFrameFence;

/* gpu_present_wait = display (o2n/config.h; now, as alternate switches it):
   the presenting queue passes the fence of present n in g_nvn_rel (slot n %
   NVN_FW_SLOTS, presents counted as in NvnPost.presents_run) once the
   display has let go of the swapchain image that present goes into. The
   game's wait for a window texture ends there (nvn.c present_sync_wait).
   The waits for it after the present had run: how many, their ticks, and
   those given up. */
extern uint32_t g_nvn_present_display;
extern bool g_nvn_present_alternate; /* gpu_present_wait = alternate */
extern NvnFrameFence g_nvn_rel[NVN_FW_SLOTS];
extern uint64_t g_nvn_release_waits, g_nvn_release_ticks, g_nvn_release_lost;

typedef struct {
    uint64_t presents;     /* presents that checked the frame before */
    uint64_t not_done;     /* ... and found the GPU not done with it */
    uint64_t not_replayed; /* ... and its fence not made yet (the replay behind) */
    uint64_t gave_up;      /* waits that ended at the time limit */
    uint64_t wait_ticks, wait_max;
} NvnFrameWaitStats;

extern uint32_t g_nvn_fw_mode; /* 0 off, 1 count, 2 on */
extern NvnFrameFence g_nvn_fw[NVN_FW_SLOTS];
extern NvnFrameWaitStats g_nvn_fw_st;

/* The hash of n bytes of pool memory, read 8 bytes at a time (the pool may
   be uncached for the CPU). */
static inline uint64_t nvn_copy_hash(const uint8_t *p, uint64_t n)
{
    uint64_t h = 0xcbf29ce484222325ull, i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        __builtin_memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x100000001b3ull;
    }
    for (; i < n; i++) {
        h = (h ^ p[i]) * 0x100000001b3ull;
    }
    return h;
}

typedef struct {
    RecTarget src, dst;
    NvnCopyRegion sr, dr;
    uint32_t flags;
    uint32_t mark; /* REC_T2T_*: what made the copy */
} RecCopyT2T;
#define REC_T2T_COPY 0u /* the game's own copy */
#define REC_T2T_DLSS 1u /* the DLSS stand-in's (nvn.c): a runtime upscaler may take it */

typedef struct {
    RecTarget src;
    NvnCopyRegion r;
    uint32_t flags, reserved;
    uint64_t dst;
    int64_t row, image; /* the copy strides in bytes (0: packed) */
} RecCopyT2B;

/* --- host tables ------------------------------------------------------------ */

/* A memory block over part of a pool (service thread makes it; game threads
   read it through the pool's window index once published). The game's pools
   are larger than a Switch 1 has memory (3.5 GB, for one), and the
   GPU needs memory behind every byte it maps, so only the windows that
   textures, buffers and descriptor pools use get mapped. lo and hi are pool
   offsets, multiples of the window (NVN_RANGE_SHIFT) or the pool's end. */
#define NVN_RANGE_SHIFT 21 /* 2 MiB */
/* Shader code pools get no whole-pool block: the game's code never runs, so
   their address only names shaders (o2n_nvn_gpu_to_cpu reads the code
   through the CPU). It lies outside the GPU's 40-bit space, so it never
   aliases real GPU memory, and every address the game is told in such a pool
   (the pool's, its buffers') stays made up, since a shader's code address
   may be one of its buffers'. A Switch 2 title also keeps data there:
   buffers, texture and sampler descriptors, textures, events. The GPU
   refuses the made-up address, so that data gets partial blocks, and a
   made-up address is moved to them where it goes to the GPU (nvn.c
   data_addr). */
#define NVN_SHADER_POOL_GPU(slot) ((1ull << 40) + ((uint64_t)(slot) << 32))
#define NVN_SHADER_POOL_LO NVN_SHADER_POOL_GPU(1)
#define NVN_SHADER_POOL_HI NVN_SHADER_POOL_GPU((uint64_t)NVN_MAX_POOLS + 1)
/* NC_RANGE a[4]: a stand-in block when there is no memory; the partial
   blocks of a shader code pool instead of its made-up address. */
#define NVN_RANGE_STANDIN 1u
#define NVN_RANGE_DATA 2u
typedef struct NvnRange {
    uint64_t lo, hi;
    DkMemBlock mb;
    uint64_t gpu;
    bool image; /* has deko3d's image mappings (textures can use it) */
    struct NvnXImg *ximg; /* else image mappings of the runtime's own, at the first texture */
    struct NvnRange *next;
} NvnRange;

typedef struct {
    uint32_t used;
    uint32_t flags;
    uint8_t *cpu;
    uint64_t size;
    DkMemBlock mb;   /* whole-pool block: made only for nvnMemoryPoolGetBufferAddress */
    uint64_t gpu;
    uint32_t state;  /* 0 no block yet, 1 block (or a shader code pool's address), 2 failed */
    uint32_t serial;
    /* Partial blocks. win[i] is the largest block that covers window i, or
       NULL; ranges lists every block (for teardown). */
    NvnRange *ranges;
    NvnRange **win;
    uint32_t nwin;
    uint32_t nranges;
    uint64_t range_bytes;
    uint64_t win_bytes; /* windows with a block (range_bytes counts overlaps twice) */
    uint64_t *seen;     /* shader code pools: 256-byte units of keyed code (NC_SHADER_SEEN) */
    uint64_t dropped;   /* bytes given back from it with their data (keyed shader code, discard pool) */
    uint32_t prekeyed;  /* shader code pools: its shader file was looked for (nvn.c code_pool_prekey) */
    uint32_t sf_shader_kib; /* service thread, successful shader drops only */
    uint64_t lr;        /* the game's call that made it (memory status: the largest pools) */
    uint64_t vwin[2];   /* virtual pools: the 2 MiB windows asked for so far (first 128) */
    uint64_t vbig;      /* virtual pools: the largest range asked for at once */
    uint64_t gb_bytes;  /* bytes given back when it was made (o2n/giveback.h; service thread) */
    /* Pool offsets that span the levels textures left out (texture_size),
       given back with their data; 0, 0: none (service thread). */
    uint64_t cut_lo, cut_hi;
    uint32_t vpend;     /* virtual pools: runs mapped only at first use (nvn_vpool.c) */
    bool noimage;       /* the whole-pool block has no deko3d image mappings */
    struct NvnXImg *ximg; /* then image mappings of the runtime's own (first texture) */
    uint8_t vraw;       /* virtual pools: an address into it was handed out, so every
                           later run is mapped at once (nvn_vpool.c) */
    bool warned; /* a "no room" error was logged for this pool */
    bool cmdmem; /* the game gave part of it as command memory (game threads set it) */
    /* More than the bound targets, copies and texel writes the replay sees
       may write its memory (nvn_pool_mixed; nvn_dk.c ck_others): the game
       made a buffer or an event in it, may store into one of its textures
       as an image, has an address in it, mapped it into a virtual pool,
       writes it on the CPU or had another pool over its memory. */
    bool mixed;
    /* Service thread: counts the textures made and freed in it; the serial
       it is under watch with (NvnWatched); and whether a pool lies over its
       memory: 0 not looked at yet, 1 none does, 2 one does. */
    uint32_t tex_gen, watched;
    uint8_t lone;
    /* Virtual pools (nvn_vpool.c): the GPU range and its mapped runs, or,
       when the boot self-test found no working page mapping, the physical
       pool this one is aliased onto (alias: its slot; flags then lack
       NVN_POOL_VIRTUAL and cpu is that pool's memory + alias_off). */
    struct NvnVPool *vp;
    uint32_t alias;
    uint64_t alias_off;
} NvnPoolHost;

/* What the game puts in its pools (diagnostics: o2n_nvn_mem_status). Index:
   the pool's slot, or 0 for slots from NVN_CENSUS_POOLS on. The texture
   fields up to tex_high are written by the service thread (tex_init), the
   rest by game threads (atomic adds); cumulative, a reused slot adds up. */
#define NVN_CENSUS_POOLS 8
#define NVN_CENSUS_SIDES 6 /* largest side up to 256, 512, 1024, 2048, 4096, more */
typedef struct {
    uint64_t tex, tex_bytes, tex_mipped_bytes, tex_compressible_bytes;
    uint64_t side_bytes[NVN_CENSUS_SIDES];
    uint64_t tex_high; /* highest end offset of a texture's storage */
    uint64_t tex_freed, tex_freed_bytes;
    uint64_t buf, buf_bytes, buf_freed, buf_freed_bytes;
    uint64_t buf_high;
} NvnCensus;
extern NvnCensus g_nvn_census[NVN_CENSUS_POOLS];
/* Diagnostics (frame capture, pass readback, draw dump) and the render
   size stretch: the texture last registered at each texture id and image
   id, in any pool (nvn.c register_tex). Exact by id: a page of
   NVN_REG_PAGE entries is taken for each range of ids the game registers
   in (a game may register its loaded textures at low ids and its frame
   targets in a ring at high ids, so a table hashed by id would lose some).
   A handle's id has 20 bits. 20 bytes an entry: 2.5 MiB for textures,
   640 KiB for images. */
#define NVN_REG_IDS (1u << 20)
#define NVN_REG_PAGE_BITS 8u
#define NVN_REG_PAGE (1u << NVN_REG_PAGE_BITS)
#define NVN_REG_TEX_PAGES 512u /* 131072 texture ids (0x20000) */
#define NVN_REG_IMG_PAGES 128u /* 32768 image ids */
typedef struct {
    uint32_t slot; /* texture slot, 0 none */
    NvnView view;
} NvnRegEntry;
extern NvnRegEntry g_nvn_reg_tex[NVN_REG_TEX_PAGES * NVN_REG_PAGE];
extern NvnRegEntry g_nvn_reg_img[NVN_REG_IMG_PAGES * NVN_REG_PAGE];
/* Each id range's page in the table above, plus one; 0 none. */
extern uint16_t g_nvn_reg_tex_dir[NVN_REG_IDS >> NVN_REG_PAGE_BITS];
extern uint16_t g_nvn_reg_img_dir[NVN_REG_IDS >> NVN_REG_PAGE_BITS];
/* The texture last registered at a texture or image id, or NULL. */
static inline const NvnRegEntry *nvn_reg_find(bool image, uint32_t id)
{
    if (id >= NVN_REG_IDS) {
        return NULL;
    }
    uint32_t pg = __atomic_load_n(&(image ? g_nvn_reg_img_dir : g_nvn_reg_tex_dir)[id >>
                                                                                  NVN_REG_PAGE_BITS],
                                  __ATOMIC_ACQUIRE);
    if (!pg) {
        return NULL;
    }
    const NvnRegEntry *e = &(image ? g_nvn_reg_img : g_nvn_reg_tex)[(pg - 1) * NVN_REG_PAGE +
                                                                    (id & (NVN_REG_PAGE - 1))];
    return __atomic_load_n(&e->slot, __ATOMIC_ACQUIRE) ? e : NULL;
}
/* An image handle's registration. A game may never register an image
   (nvnTexturePoolRegisterImage) and name texture registrations in its
   image handles, so those are the fallback. */
static inline const NvnRegEntry *nvn_reg_find_image(uint32_t id)
{
    const NvnRegEntry *e = nvn_reg_find(true, id);
    return e ? e : nvn_reg_find(false, id);
}
/* The texture ids image handles have named so far (a bit for each id's low 16
   bits, only ever set): a shader may store into the texture registered at
   such an id, which makes its pool mixed. The replay notes the id and then
   looks at the texture (nvn_dk.c OP_IMAGE); a registration puts its texture
   there and then looks at the note (nvn.c register_tex). One of the two sees
   the other. */
extern uint32_t g_nvn_image_ids[(1u << 16) / 32];
/* Set by the game's first image registration (nvnTexturePoolRegisterImage):
   the frame capture follows the compute work after it. */
extern volatile uint32_t g_nvn_first_image;
/* Tells the replay of the first image registration (any thread, once):
   it then starts that capture or notes it at its next record. */
void o2n_nvn_rx_first_image(void);
/* Game threads' time in service calls (nvn.c rpc), in system ticks, for the
   frame pacing report (nvn_dk.c fp_present): [0] sync polls, queue finishes
   and presents (waits for the GPU or the display), [1] every other call,
   which waits for the service thread; and the longest single call since the
   last present. */
extern uint64_t g_nvn_wait_ticks[2], g_nvn_wait_max;
/* The frame hand-off (the frame pacing report): the sync game threads
   waited on longest in the last report's frames (its frame fence; window
   texture syncs left out), the waits on it, and how long after such a wait
   returned the next fence on it came (bins: under 1, 3, 6, 10, 20 ms, and
   20 or more), with the threads that waited and fenced. */
typedef struct {
    uint64_t waits, wait_ticks, fences, gap_ticks, bins[6];
    uint64_t feed_tid, wait_tid, wait_tls;
    /* Waits for a window texture (the sync nvnWindowAcquireTexture gave),
       by length in the same bins, their ticks, and the thread. */
    uint64_t win_bins[6], win_ticks, win_tid, win_tls;
    /* The game's frames as it times them itself, on the thread that waits
       for window textures: a frame begins when that wait and the fence wait
       after it are over. fr_cpu: to its next window wait (its CPU part);
       fr_gpu: to the newest GPU time the thread reads after those waits (the
       frame's end on the GPU; without one, to the end of the fence wait),
       both in ns. A game may pick 20 or 30 frames a second by the later of
       the two. fr_bins by that: under 30, 33.3, 36.7, 40, 50 ms, and 50 or
       more. */
    uint64_t fr_n, fr_cpu, fr_gpu, fr_bins[6];
} NvnFeedStat;
extern NvnFeedStat g_nvn_feed;
/* Picks the sync waited on longest since the last call (the one the
   hand-off figures follow from now on); its wait ticks in *ticks, 0 none. */
uint32_t o2n_nvn_feed_pick(uint64_t *ticks);

/* gpu_frame_ahead (o2n/config.h): on
   now (with alternate, the service thread turns it on and off); the frame
   sync it answers waits on (0: none yet), latched from the hand-off figures
   when the thread that waits on it also waits for window textures; a sync
   whose wait was answered ahead, which a service call that could change or
   read the GPU's work waits for first (0: none); and since the last frame
   pacing summary: waits answered ahead, waits that waited for the frame
   before, and service calls that waited for the GPU first, with their
   ticks. */
extern uint32_t g_nvn_sync_pub[NVN_MAX_QUEUES]; /* fences published per queue (sync_publish) */
extern uint32_t g_nvn_fa_on, g_nvn_fa_slot, g_nvn_fa_pending, g_nvn_fa_seq, g_nvn_fa_val;
extern volatile uint32_t *g_nvn_fa_sem;
extern uint64_t g_nvn_fa_answers, g_nvn_fa_prev_waits, g_nvn_fa_settles, g_nvn_fa_settle_ticks,
    g_nvn_fa_later;
/* The largest-textures list (nvn_dk.c top_add): textures of each kind freed
   since the kind took its place, counted by nvnTextureFinalize; a kind's
   generation changes when another kind replaces it. */
#define NVN_TOP_KINDS 64
extern uint32_t g_nvn_top_freed[NVN_TOP_KINDS], g_nvn_top_gen[NVN_TOP_KINDS];
extern uint64_t g_nvn_top_freed_bytes[NVN_TOP_KINDS];

/* Texel calls (nvnTextureWriteTexels / ReadTexels) by call site, texture and
   kind (bit 0 read, bit 1 block-linear: a GPU copy the call waits for; else
   a CPU copy). Game threads add (nvn.c texel_count); the frame pacing summary
   lists the busiest sites of its window, clears calls, texels and ns, and
   frees the sites with no call in the window. state: 0 free, 1 being filled,
   2 ready. A call with no free entry counts in g_nvn_texel_sites_full. */
#define NVN_TEXEL_SITES 32
typedef struct {
    uint32_t state;
    uint32_t slot, kind;
    uint32_t width, height, format; /* the texture */
    uint32_t rw, rh;                /* the last call's region */
    uint64_t lr;
    uint64_t calls, texels, ns; /* this window */
    uint64_t calls_all;
} NvnTexelSite;
extern NvnTexelSite g_nvn_texel_sites[NVN_TEXEL_SITES];
extern uint64_t g_nvn_texel_sites_full;

static inline NvnCensus *nvn_census(const NvnPool *p)
{
    uint32_t s = p && p->magic == NVN_POOL_MAGIC ? p->slot : 0;
    return &g_nvn_census[s < NVN_CENSUS_POOLS ? s : 0];
}

typedef struct {
    uint32_t used;
    uint32_t ok;      /* img is initialized */
    uint32_t format;  /* NVN */
    uint32_t pool;
    uint32_t width, height;
    bool buffer;      /* NVN_TARGET_BUFFER: a deko3d buffer image (TIC 1D buffer) */
    uint8_t raw;      /* a candidate for Switch 2 tiled CPU data (nvn.c raw_*) */
    uint8_t tbuf_bpp; /* a texel buffer's bytes per texel (0: unknown) */
    /* ReadTexels on the CPU (nvn.c bl_cpu_read): 0 not checked yet, 1 read
       on the CPU with blocks of 1 << bl_tile_h GOBs, 2 GPU copies only;
       bl_tries: checks that could not decide; bl_why: why not logged. */
    uint8_t bl_state, bl_tile_h, bl_tries, bl_why;
    /* The texture's own swizzle (has_swizzle) and depth-stencil mode, which
       its views start from (o2n_nvn_view). */
    uint8_t swizzle[4], has_swizzle, dsmode;
    uint8_t samples, target; /* the texture's (multisample resolves) */
    /* Levels left out (NvnTex cut, texture_size): img is the chain from that
       level on, and width and height are that level's. */
    uint8_t cut;
    /* img's first levels that got no data (nvn.c tex_skip: a game filled the
       texture from smaller ones, level for level): descriptors start below
       them. */
    uint8_t skip;
    /* Finalized by the game; img stays for commands it recorded before
       (o2n/texkeep.h, nvn_dk.c NC_TEX_FINI). */
    uint8_t fini;
    DkImage img;
    uint64_t gpu, bytes; /* the storage's GPU address and size (GPU fault reports) */
    uint64_t ibytes;     /* img's size: bytes less the levels left out (cut) */
    int64_t poff;        /* the storage's offset in its pool */
    uint16_t top_kind;   /* its kind in the largest-textures list, + 1 (0: none) */
    uint16_t top_gen;    /* that kind's generation when it was counted */
    uint16_t full_w, full_h; /* made smaller in place: the first size (NvnTex) */
    /* img's levels (from the cut on) and the layers a view counts in (cube
       faces for cube maps): target_view refuses a view past them. */
    uint8_t levels;
    uint32_t layers;
    /* Which texture this is: a number no other texture made in any slot
       has had (nvn_dk.c tex_init), so a record that names the slot can tell
       when the slot has been given to another texture since. */
    uint32_t gen;
    /* The queue that wrote it or bound it as a target (index + 1; 0 none
       yet), NVN_WQ_SEVERAL after a second one did; and whether no other
       texture of its pool lies over the same memory, found when the pool's
       tex_gen was alone_gen (nvn_dk.c wlog_tex, ck_others). */
    uint8_t wq;
    bool alone;
    uint32_t alone_gen;
} NvnTexHost;
#define NVN_WQ_SEVERAL 0xFFu

/* Marks a pool as mixed (above), until the game makes another pool in its
   slot. Any thread. */
static inline void nvn_pool_mixed(NvnPoolHost *h)
{
    if (h && !__atomic_load_n(&h->mixed, __ATOMIC_RELAXED)) {
        __atomic_store_n(&h->mixed, true, __ATOMIC_RELEASE);
    }
}

typedef struct {
    uint32_t used;
    /* 0 never fenced, 1 fence submitted, 2 signalled (a window texture's
       sync), 3 signalled once present present_at has run (a window
       texture's sync with gpu_present_wait = game; nvn.c
       nvnWindowAcquireTexture) */
    uint32_t state;
    uint32_t present_at; /* state 3: NvnPost.presents_run reaches it */
    DkFence fence;
    /* Fences of this sync queued by game threads, and of those the ones
       the service thread has run (queued queue work, NvnPost). */
    uint32_t posted, done;
    /* Set when a command buffer records a fence of this sync
       (nvnCommandBufferFenceSync), until the sync is made again: such a
       fence runs inside a queued submit and posted does not count it, so
       a wait on this sync is not answered ahead of queued work
       (nvn_dk.c o2n_nvn_serve_early). */
    uint32_t cmd_fenced;
    /* The GPU semaphore of the fence the service thread signalled last on
       a queue for this sync (NC_QUEUE_FENCE, NC_SYNC_SIGNAL): the sync has
       passed once the word at wsem reaches wval. A game thread that waits
       for the sync looks at the word itself (nvn.c sync_wait_here). wseq is
       odd while the service thread writes the pair; wsem NULL: none. */
    uint32_t wseq;
    uint32_t wval;
    volatile uint32_t *wsem;
    /* The pair of the fence before that one, written with it (gpu_frame_ahead:
       the frame before has passed). */
    uint32_t pval;
    volatile uint32_t *psem;
    /* g_nvn_sync_pub[wq] when the last fence was published on queue wq
       (pq: the queue of the fence before). gpu_frame_ahead answers a wait
       early only on the fence published last on its queue, after one on the
       same queue: a game that already waits on a fence two frames back, with
       another fenced after it, is never taken further ahead, and a fence
       passed on another queue says nothing about this one. */
    uint32_t wpub, wq, pq;
    /* Its last fence was queued by the present gate's thread in a frame
       that is shown (gpu_sync_ahead: nvn_dk.c sync_poll). */
    uint32_t ahead;
} NvnSyncHost;

/* What a translated shader binds, from the shader pack. */
#define NVN_SH_MAX_BIND 32
typedef struct {
    uint8_t binding, slot;
} NvnBind;

/* A texture binding whose handle comes from the driver's bank 2 tables
   (nvn_pack.h O2nPackC2Tex). */
typedef struct {
    uint8_t binding, kind;
    uint16_t tex, samp;
} NvnC2Tex;

typedef struct {
    DkShader shader;
    DkShader *alt; /* O2N_PACK_ALTS modules, NULL none (has_alt) */
    uint32_t dk_stage;
    uint32_t scratch; /* per_warp_scratch_sz of the module */
    uint64_t key;
    uint8_t ncbuf, ntex, nimg, nsbuf, nc2tex;
    NvnBind cbuf[16], tex[NVN_SH_MAX_BIND], img[8], sbuf[16];
    uint64_t c1_gpu; /* its own constants (bank 1), copied at load; 0 none */
    uint32_t c1_size;
    /* The NVN format of the texture bound at each image pair when it was
       last written to logs/shader-images.txt (nvn_dk.c note_image), 0 not
       yet. */
    uint16_t img_fmt[8];
    /* Texture bindings (bit = binding & 31) noted as bound to a pitch-linear
       texture in logs/shader-images.txt (nvn_dk.c note_pitch). */
    uint32_t pitch_noted;
    /* Uses whose bindings the diagnostics looked at, up to LOOK_FIRST
       (nvn_dk.c look_shader). */
    uint8_t looks;
    /* gpu_bisect (nvn_dk.c bisect_shader): 0 not looked up yet, 1 not
       listed, else 2 + its position in the list. */
    uint16_t bisect;
    /* gpu_skip (nvn_dk.c skip_shader): 0 not looked up yet, 1 not listed,
       2 listed. */
    uint8_t skip;
    /* frame_generation_ui (nvn_dk.c ui_after_dispatch, ui_after_draw): 0
       not looked up yet, 1 not listed, 2 a frame_generation_ui_shader, 3 a
       frame_generation_ui_draw. */
    uint8_t fg_ui;
    /* In the table of loaded shaders (nvn_dk.c sh_keep): programs with its
       key share it, and it is freed at a device reset only. */
    uint8_t kept;
    /* Bit i: alt[i] holds the module of the i-th O2N_PACK_ALT_NAMES pack
       open (nvn_dk.c alt_load). */
    uint8_t has_alt;
    /* The generic attributes (bit = location) the module's hardware header
       says it reads and writes (nvn_dk.c sh_attrs); gs_pt: a pass-through
       geometry shader (O2N_PACK_GS_PASSTHROUGH); gs_short: nvn_dk.c gs_check
       logged that a program needs more than it forwards. */
    uint32_t attr_in, attr_out;
    uint8_t gs_pt, gs_short;
    /* The hardware header's system values: a pixel shader's inputs (byte
       0x17: bit 0 primitive id, 1 layer, 2 viewport index); another
       stage's outputs (byte 0x35: the same bits, 3 point size) and clip
       distances (byte 0x48). For the geometry shader fold (nvn_dk.c
       fold_*). */
    uint8_t sv_in, sv_out, clip_out;
    /* A pass-through geometry shader's fold recipe (o2n/gsfold.h, the
       pack's shaders.gsfold), NULL none. */
    const O2nGsFold *fold;
    NvnC2Tex c2tex[]; /* nc2tex of them, allocated with the shader */
} NvnShader;

typedef struct {
    uint32_t used;
    uint32_t n;
    uint64_t key[NVN_STAGES];
    uint8_t keyed[NVN_STAGES];
    uint32_t state;   /* 0 not loaded, 1 loaded, 2 incomplete (a stage missing) */
    uint32_t dk_mask; /* DkStageFlag mask of the loaded stages */
    NvnShader *sh[NVN_STAGES];
    /* Each stage's own constants in the game's code (the c1 segment, control
       +0x40..+0x44): CPU address and size, set by nvnProgramSetShaders. Valid
       only while the code is there: the copy the service thread made when the
       shader was first seen (NC_SHADER_SEEN, before the code pages are given
       back) is used first. */
    uint64_t c1[NVN_STAGES];
    uint32_t c1n[NVN_STAGES];
    /* With present_gate_keep (nvn_dk.c keep_draw): 0 not looked up since
       the load, 1 a shader of it is listed, 2 none is. Service thread. */
    uint8_t pg_keep;
} NvnProgHost;

#define NVN_DIRTY_GFX 1u
#define NVN_DIRTY_COMPUTE 2u
#define NVN_VSTATE_NONE 0xFFu

/* NvnReplayState.bench: a frame bench's run (nvn_dk.c fb_*), the frame it
   will repeat being replayed, a run whose scissors are one pixel. */
enum { NVN_BENCH_RUN = 1, NVN_BENCH_KEEP = 2, NVN_BENCH_SCISSOR = 4, NVN_BENCH_NEXT = 8 };

/* Replay state of one queue: NVN state persists across command buffers. */
typedef struct {
    uint64_t ubo[6][16][2];  /* per NVN stage: game slot -> addr, size */
    uint64_t ssbo[6][16][2];
    uint64_t tex[6][32];
    uint64_t img[6][8];
    /* Per NVN stage: separate texture and sampler handles
       (nvnCommandBufferBindSeparateTexture/Sampler), which the driver keeps
       in bank 2 (nvn_dk.c c2_word). */
    uint32_t septex[6][128], sepsamp[6][128];
    /* Per NVN graphics stage: the bank 2 bytes [c2_lo, c2_hi) the binds
       changed since that stage's part of the queue's block was last brought
       up to date (nvn_dk.c c2_stage); empty when c2_lo >= c2_hi. */
    uint16_t c2_lo[6], c2_hi[6];
    /* Per deko3d graphics stage: the program slot bound there (NVN binds a
       program for the stages of a mask, so each stage can come from another
       program), 0 none. */
    uint32_t gprog[DkStage_MaxGraphics];
    uint32_t cprog;          /* bound compute program slot (its own bind point) */
    uint32_t dirty;          /* NVN_DIRTY_*: bindings to redo before the next draw/dispatch */
    uint64_t tex_pool[2];    /* last texture/sampler descriptor sets: addr, count (for */
    uint64_t samp_pool[2];   /* a dispatch on the big-scratch queue) */
    DkViewport vp[16];
    DkRasterizerState rast;
    uint32_t rast_discard;
    uint8_t stencil_mask[2], stencil_ref[2], stencil_vmask[2];
    /* Per deko3d graphics stage: its shader needs more scratch than the queue. */
    uint8_t gover[DkStage_MaxGraphics];
    /* A graphics stage was bound since the last draw: nvn_dk.c gs_check runs
       at the next one. */
    uint8_t gs_check;
    /* The bound graphics programs passed draw_ready's check, with no bind
       since and no program loaded, failed or freed since (g_prog_gen). */
    uint8_t gready;
    uint32_t gready_gen;
    /* The bound vertex and pixel shaders' keys, found with gready: frame
       pacing counts each draw with them. */
    uint64_t gkey_vs, gkey_ps;
    /* Each graphics stage's shader in its bound program (NULL none), found
       with gready: emit_bindings binds what they read. */
    NvnShader *gsh[DkStage_MaxGraphics];
    /* Per deko3d graphics stage (a bit each): its bindings are sent again at
       the next draw (nvn_dk.c emit_bindings), after a bind for that stage, a
       program bound there or a program loaded or freed (every stage). The
       other stages keep what this queue's commands last bound for them. */
    uint8_t gdirty;
    /* Per deko3d graphics stage: its shader reads raw global memory, whose
       binding follows the raw tables (nvn_dk.c raw_stage), found with gready;
       raw_seen: the tables' build those stages were last bound with. */
    uint8_t graw;
    uint32_t raw_seen;
    /* Per deko3d graphics stage: its shader reads a storage buffer the game
       bound no address for (sbuf_missing bit 0: any of them). */
    uint8_t gsbuf_miss;
    /* The vertex buffers and attribute state bound (deko3d's words), for
       nvn_dk.c vtx_check: a draw whose attributes read a buffer slot with
       no buffer. */
    uint64_t vbuf_addr[16];
    uint32_t sf_vbytes[16];
    uint32_t vattr[32];
    uint32_t nvattr;
    /* vtx_check found these good: checked again only after an attribute
       state or a vertex buffer bind at address 0. */
    uint8_t vtx_ok;
    /* The vertex attribute and stream states this submit's commands last
       sent, as the game gave them, and how many (NVN_VSTATE_NONE: none
       yet): a record that repeats them is left out (nvn_dk.c OP_VATTRIB,
       OP_VSTREAM). */
    uint32_t vattr_sent[32], vstream_sent[32];
    uint8_t vattr_nsent, vstream_nsent;
    /* Per deko3d graphics stage (a bit each): this submit's commands have
       bound the shaders' support buffer at its binding 0 (nvn_dk.c
       emit_bindings). */
    uint8_t support_sent;
    /* The driver's constant bank 0 for this queue's graphics stages (nvn_dk.c
       c0_stage): the queue's block (0: none), and what the commands recorded
       so far put in it: each stage's storage buffer table (valid when
       c0_valid) and the vertex stage's base instance. */
    uint64_t c0_gpu;
    uint32_t c0_rows[DkStage_MaxGraphics][16][4];
    uint8_t c0_valid[DkStage_MaxGraphics];
    uint32_t c0_base_instance;
    /* gpu_tiled_cache (nvn_dk.c tc_apply): the game's last tiled cache
       request (0 none yet, 1 enable, 2 disable), what the queue last sent the
       GPU (0 nothing, 1 enable, 2 disable), and the window (tc_gen) that was
       sent for. */
    uint8_t tc_req, tc_hw;
    uint32_t tc_gen;
    /* Colour targets whose base layer the queue set to a 3D slice (bit per
       target; nvn_dk.c rt_bind). */
    uint8_t rt_layer;
    /* Compute's push constant group as pushed (RecPush); the graphics
       stages' is in the queue's bank 0 block (nvn_dk.c push_stage). */
    uint8_t push_cs[O2N_PUSH_GROUP];
    /* Flags every record looks at, in one word: when rare is 0 (and no
       clear is armed) a record skips their checks (nvn_dk.c replay_rec).
       render / compute / copy off: SetRenderEnable and the NVN2 compute and
       copy enables disabled them (1: skip them). The others are described
       below: unshown and pgate before pass_drop, fold_live and gs_off with
       the geometry shader fold's fields. bench: NVN_BENCH_*, a frame bench
       (nvn_dk.c fb_rec looks at each record). */
    union {
        uint64_t rare;
        struct {
            uint8_t render_off, compute_off, copy_off, unshown, pgate, fold_live, gs_off;
            uint8_t bench;
        };
    };
    /* Dynamic state the replay applies itself: depth clamp (ORed into each
       rasterizer state). */
    uint8_t depth_clamp;
    /* SetRenderEnableConditional: the 3D engine's condition mode (3 or 4;
       0 none) and its counters' address, set again at each list's start
       and taken off at its end (nvn_dk.c replay_list). */
    uint8_t cond_mode;
    uint64_t cond_addr;
    /* NVN2 SetProvokingVertexMode: 0 as the polygon state says, 1 the first
       vertex, 2 the last (nvn_dk.c rast_bind). */
    uint8_t provoking;
    /* unshown (in rare, above): the submit being replayed belongs to a frame
       the present gate does not show (NVN_SUBMIT_UNSHOWN): the work the
       shown frames repeat is left out (nvn_dk.c unshown_drops).
       pgate (in rare): set at each submit (nvn_dk.c submit), whether the
       present gate is on (it never changes after the setup). */
    /* For that: the bound targets' key, the pass key (the targets and
       viewport 0's origin), the frame its mark or decision is for (the
       shown frame being made; with bit 31, the last shown frame, for a frame
       not shown) and the decision. */
    uint8_t pass_drop;
    uint32_t pass_gen;
    uint64_t rt_key, pass_key;
    /* The bound render targets and scissor 0, put back after a texture
       clear (nvn_dk.c clear_texture). */
    uint8_t have_rt, have_sc0;
    RecRenderTargets last_rt;
    /* The gen of each of last_rt's textures when they were bound (0: the
       depth target, then the colour targets): the put-back after a texture
       clear leaves out a target whose slot holds another texture now. */
    uint32_t last_rt_gen[9];
    DkScissor sc0;
    /* For the geometry shader fold (nvn_dk.c fold_*): every scissor as the
       game set it (deko3d's first ones are 0 to 0xFFFF), the viewports it
       set (bit = index), and the layers of the bound targets (the fewest
       of any of them; 0 none bound). */
    DkScissor sc[16];
    uint16_t vp_set;
    uint16_t rt_layers;
    uint32_t vp_swz[16]; /* each viewport's swizzle as ST_VIEWPORT_SWIZZLE words */
    /* The draw being sent: 0 as it is, else its copies (each one's
       viewport and layer). fold_live (in rare): viewport 0, scissor 0 or
       the layer register hold a copy's values (then fold_hw_vp: whose
       viewport and scissor, fold_hw_layer: the register's value); gs_off
       (in rare): the fold left the geometry stage empty. */
    uint8_t fold_n, fold_hw_vp;
    uint8_t fold_vp[16];
    uint16_t fold_layer[16];
    uint32_t fold_hw_layer;
    /* The bound depth/stencil state (have_ds: one was bound since the
       queue was made) and whether the depth bounds test is on, for
       nvn_dk.c scene_stretch_find. */
    uint8_t have_ds, depth_bounds;
    DkDepthStencilState ds;
    /* Set by nvn_dk.c emit_bindings: a bound shader reads a storage buffer
       the game bound no address for (bit 0 graphics, bit 1 compute). */
    uint8_t sbuf_missing;
    /* A draw or render-target clear since the last game barrier that waits
       for them and invalidates the texture cache (nvn_dk.c
       OP_RENDER_TARGETS: gpu_target_barrier). */
    uint8_t rt_written;
    /* A draw went into last_rt that nvn_dk.c ck_drawn has not seen yet. */
    uint8_t rt_drawn;
    /* The colour state's logic op and the channel masks (4 bits a target)
       the queue's commands set last (nvn_dk.c ck_repeat). */
    uint8_t logic_op;
    uint32_t chmask;
    /* Of last_rt, what is really bound (nvn_dk.c rt_bind): the first rt_n
       colour targets, the depth target (rt_ds), and the common size of
       these, past which the GPU writes nothing. */
    uint8_t rt_n, rt_ds;
    uint32_t clip_w, clip_h;
    /* State a frame not shown set and the GPU has not got yet (nvn_dk.c
       held_send): empty outside such a submit. */
    O2nHeld held;
} NvnReplayState;

typedef struct {
    uint32_t used;
    uint32_t flags;
    DkQueue q;
    DkCmdBuf cb;
    NvnReplayState rs;
    uint64_t submits, records, draws, skipped_draws;
    uint32_t scratch; /* per-warp scratch of the deko3d queue */
    bool main;        /* the queue with the pack's graphics scratch (nvn_dk.c) */
    uint32_t in_error; /* the deko3d queue was in its error state at a submit
                          (nvnQueueGetError reads it on a game thread) */
    /* A diagnostic (nvn_dk.c compute_order): compute work was sent on this queue
       since its last barrier that waits for it, and the bits of the game
       barriers since that work. Service thread. */
    bool cs_open;
    uint32_t cs_bits;
    uint64_t cs_keys[8]; /* the open stretch's distinct compute shaders (the first 8) */
    uint8_t cs_nkeys;
    /* nvn_dk.c gpu_serialize: the list being made waits for an event (bit
       0), the last list sent did (bit 1). Another queue's later list may
       signal it, so the service thread does not wait for this queue. */
    uint8_t ev_wait;
} NvnQueueHost;

/* Swapchain images at most: as many as the game's window has textures
   (NVN games ask for 2 or 3), so a game that renders ahead of the display
   (triple buffering) can; 4 with gpu_swapchain_images = 4 (the Switch 1
   NVN driver allows 4 textures in a window). */
#define NVN_SC_IMAGES_MAX 4

typedef struct {
    uint32_t used;
    int32_t ntex;
    uint32_t tex[NVN_WINDOW_TEXTURES]; /* texture slots */
    int32_t next;
    int32_t interval;
    int32_t crop[4];
    DkSwapchain sc;
    DkMemBlock mem;
    DkImage images[NVN_SC_IMAGES_MAX];
    uint32_t nimg;       /* swapchain images: the game's texture count, 2..NVN_SC_IMAGES_MAX */
    int32_t sc_interval; /* the swap interval the swapchain has */
    uint32_t img_w, img_h; /* the swapchain images' size */
    uint32_t width, height; /* the part of them shown: the crop, the present's target */
    uint64_t presents;
    /* Each texture's last queued present: NvnPost.presents_posted with it
       (0: none since the window was made). gpu_present_wait (nvn.c). */
    uint32_t present_seq[NVN_WINDOW_TEXTURES];
    /* The crop and present interval of the present shown last (service
       thread): the game's at its nvnQueuePresentTexture, so a present that
       runs later shows the frame as the game presented it. */
    int32_t shown_crop[4];
    int32_t shown_interval;
} NvnWinHost;

/* Pools with a texture that holds a clear the replay may leave out, and their
   memory (nvn_dk.c pool_watch, on the service thread). A pool the game makes
   or finalizes over one of them marks it as mixed (nvn.c pool_over): a walk
   over every pool, thousands in some games, then finds the rest once. */
#define NVN_WATCHED 64u
typedef struct {
    uint32_t slot, serial; /* the pool's; slot 0: a free entry */
    uint64_t lo, hi;       /* [lo, hi) on the CPU */
} NvnWatched;

typedef struct {
    O2nSpin lock;
    bool device_up;             /* the deko3d device exists */
    uint32_t origin, depth;     /* NVN modes the device was made with */
    DkDevice dev;
    void *native_window;        /* the runtime's NWindow */
    NvnPoolHost pools[NVN_MAX_POOLS];
    uint32_t pools_top;         /* the highest pool slot taken so far */
    NvnWatched watched[NVN_WATCHED];
    NvnQueueHost queues[NVN_MAX_QUEUES];
    NvnSyncHost syncs[NVN_MAX_SYNCS];
    NvnWinHost wins[NVN_MAX_WINDOWS];
    NvnTexHost *tex[NVN_TEX_BLOCKS];
    NvnProgHost *prog[NVN_PROG_BLOCKS];
    /* counters, for the log */
    uint64_t pool_bytes;        /* bytes of game memory made into memory blocks */
    uint32_t pools_made, textures, programs, programs_missing;
    uint32_t unsupported[OP_COUNT];
} NvnState;

extern NvnState g_nvn;

/* Slots are taken lowest first, so every pool in use is at or below the
   highest slot taken so far: loops over the pool table stop there. */
static inline uint32_t nvn_pools_top(void)
{
    return __atomic_load_n(&g_nvn.pools_top, __ATOMIC_ACQUIRE);
}

/* A 1x1 white texture and a sampler (linear, clamped to the edge), made with
   the device: written into the driver-reserved descriptors of every pool and
   in place of textures that have no image, so the GPU never reads an empty
   descriptor. A handle for texel fetches names sampler 0, one of them:
   fetches ignore it, and a replacement shader may filter the texture. */
extern DkImageDescriptor g_nvn_dummy_tex;
extern DkSamplerDescriptor g_nvn_dummy_samp;
extern bool g_nvn_dummy_ok;
#define NVN_RESERVED_DESCRIPTORS 256 /* device info 0x11 / 0x12 */
/* The support buffer (binding 0 of every stage), past the translator's part:
   a word that is 1 when sampler 0 is that sampler (docs/profile.md, "Shader
   swaps"). */
#define NVN_SUPPORT_FILTERS 0x800u

static inline NvnTexHost *nvn_tex_host(uint32_t slot)
{
    if (slot == 0 || slot > NVN_TEX_BLOCK * NVN_TEX_BLOCKS) {
        return 0;
    }
    NvnTexHost *b = __atomic_load_n(&g_nvn.tex[(slot - 1) / NVN_TEX_BLOCK], __ATOMIC_ACQUIRE);
    return b ? &b[(slot - 1) % NVN_TEX_BLOCK] : 0;
}

static inline NvnProgHost *nvn_prog_host(uint32_t slot)
{
    if (slot == 0 || slot > NVN_PROG_BLOCK * NVN_PROG_BLOCKS) {
        return 0;
    }
    NvnProgHost *b = __atomic_load_n(&g_nvn.prog[(slot - 1) / NVN_PROG_BLOCK], __ATOMIC_ACQUIRE);
    return b ? &b[(slot - 1) % NVN_PROG_BLOCK] : 0;
}

/* --- service-thread operations (nvn_dk.c), called through o2n_gfx_run ------ */

/* NC_SUBMIT flags. UNSHOWN: a submit made during a frame the present gate
   does not show (nvn.c): its replay leaves out the drawing (nvn_dk.c
   unshown_drops). */
#define NVN_SUBMIT_UNSHOWN 0x1u

/* The present gate (nvn.c): frames per shown frame, which the service
   thread sets from the shown frames' timing; whether game.ini has one; the
   frames the latest present ended (0: no gate). */
extern uint32_t g_pg_k, g_pg_kmax;
/* present_gate_keep (boot): the compute shaders frames not shown run; with
   any, those frames run nothing else but copies, sync and state. */
extern uint64_t g_pg_keep[O2N_PGATE_KEEP_MAX];
extern uint32_t g_pg_nkeep;
/* The gate's frames so far: not shown because the game would not show them,
   and shown though the game would not (o2n/pgate.h). Any thread (a log). */
void nvn_pgate_cycle(uint64_t *waited, uint64_t *forced);
/* The scene GPU time hook (nvn.c): the figure and the present it timed,
   the presents so far, the fps limit, its reads and holds (over, under). */
extern uint64_t g_sgt_ns, g_sgt_of, g_sgt_now, g_sgt_reads, g_sgt_holds[2];
extern uint32_t g_sgt_fps;
extern uint32_t g_sgt_aim; /* scene_aim, 50..100 (nvn.c) */
extern uint64_t g_live_word, g_live_moves[2]; /* the live scene size (nvn.c) */
extern uint32_t g_live_on;
bool nvn_pgate_on(void);
uint32_t nvn_pgate_group(void);
/* NC_PRESENT a[3]: bits 0..7 the refreshes the present is held for at least
   (the present gate's group it ends; 0: none), bits 8..15 the steps of a
   frame of several steps (frame_steps; 0: not such a frame, the hold is
   then a gate group). */
#define NVN_PRESENT_PACK(hold, steps) ((uint64_t)(hold) | (uint64_t)(steps) << 8)
#define NVN_PRESENT_HOLD(a) ((uint32_t)(a) & 0xFFu)
#define NVN_PRESENT_STEPS(a) ((uint32_t)((a) >> 8) & 0xFFu)
/* frame_steps (nvn.c): whether game.ini has the line; the frames so far by
   their steps, the gaps, and the least and most steps. Any thread (a log). */
bool nvn_steps_on(void);
void nvn_steps_counts(uint64_t by_k[O2N_PGATE_KMAX + 1], uint64_t *gaps, uint32_t *k_min,
                      uint32_t *k_max);
/* Frames of one step since the last call, by where the profile's code says
   they come from (up to max places, most seen first not promised), those
   with no place, those past the table, and frames that could take several
   steps but the present gate began as not shown. Returns the places
   written. The frame pacing report. */
uint32_t nvn_steps_where_take(uint32_t *where, uint32_t *n, uint32_t max, uint32_t *none,
                              uint32_t *other, uint32_t *skipped);
/* The frame trace (nvn.c, diagnostics; nothing while no round runs): the
   service thread's side. NVN_FT_SV_ACQUIRE: a present's swapchain image
   came (a: microseconds the acquire waited, b: the image); NVN_FT_SV_REPLAY:
   the replay of a submit ended (a: lists, b: microseconds it took). Then
   what that replay's time held (microseconds; NVN_FT_NUS packs a count in
   the top 8 bits): NVN_FT_SV_CPU (a: the service thread's CPU time, b: its
   waits for command memory), NVN_FT_SV_GPU (a: its hand-offs to the GPU,
   b: the GPU blocks it made), NVN_FT_SV_LOAD (a: its shader loads, b: their
   reads of the shader pack). NVN_FT_SV_FRAME: a presented frame's GPU
   timestamps were read (a: its GPU busy time, b: the time since its
   present). NVN_FT_SV_FENCE and NVN_FT_SV_QWAIT: queue b got the fence of
   sync a, or a wait for it. nvn_ft_active: a round is being recorded;
   nvn_ft_start: the round's number (from 1) and the tick its times count
   from. */
enum {
    NVN_FT_SV_ACQUIRE = 1,
    NVN_FT_SV_REPLAY = 2,
    NVN_FT_SV_CPU = 3,
    NVN_FT_SV_GPU = 4,
    NVN_FT_SV_LOAD = 5,
    NVN_FT_SV_FRAME = 6,
    NVN_FT_SV_FENCE = 7,
    NVN_FT_SV_QWAIT = 8,
};
#define NVN_FT_NUS(n, us)                                                                    \
    ((uint32_t)((n) < 255u ? (n) : 255u) << 24 | (uint32_t)((us) < 0xFFFFFFu ? (us) : 0xFFFFFFu))
void nvn_ft_service(uint32_t what, uint32_t a, uint32_t b);
bool nvn_ft_active(void);
uint32_t nvn_ft_start(uint64_t *tick);

/* NC_TEX_INIT: the game's callers above the driver call it passes (p[1]). */
#define NVN_TEX_CALLERS 4

typedef struct {
    uint32_t op;
    uint32_t result;
    uint64_t a[6];
    const void *p[4];
    void *out[2];
} NvnCall;

/* A shader keyed ahead (NC_SHADER_POOL): its code's CPU address, the code
   area's length, where its own constants start in it, its key. */
typedef struct {
    uint64_t cpu;
    uint32_t ncode, c1a;
    uint64_t key;
} NvnPrekey;

/* Queued queue work: submits,
   fences, queue waits and presents return to the game once queued; the
   service thread runs them in order (nvn_dk.c o2n_nvn_post_step) while the
   game goes on. Game threads add under lock (nvn.c post); the service thread
   alone moves tail. A submit's handle list and its control lists are copied
   into ctl: NVN lets a game reuse control memory once its submit returns
   (a game may keep it on a thread's stack). The copied handles then name
   the copied lists. */
#define NVN_POST_SLOTS 64u /* a power of two */
/* Handles a queued submit may have: a game may submit every command buffer
   it recorded for a frame in one call, up to 255 of them. */
#define NVN_POST_HANDLES 256u
/* Control entries for the copies; a power of two. A control list longer
   than half of it makes its submit synchronous (nvn.c post), and a frame's
   list can be long: 65536 (512 KiB). */
#define NVN_POST_CTL 65536u
/* Presents queued and not yet run at most: a game that paces itself only by
   presenting waits here, as it would for a window texture on the console. */
#define NVN_POST_PRESENTS_AHEAD 2u
typedef struct {
    NvnCall c;
    const uint64_t *handles; /* a submit's handles (in ctl), naming the copies */
    uint32_t ctl_end;        /* ctl_head after this entry's copies */
    /* gpu_present_wait = game: the present that must have run before this
       entry (0: none). Work the thread that took a window texture queued
       before its present ran (nvn.c post; nvn_dk.c pending presents). */
    uint32_t need;
} NvnPostEntry;
typedef struct {
    uint32_t lock;  /* game threads: 0 free, 1 held, 2 held with waiters */
    uint32_t on;    /* gpu_async_submit and the service thread up */
    uint32_t head;  /* entries added (game threads, under lock) */
    uint32_t tail;  /* entries run (service thread) */
    uint64_t posts[5];        /* entries added: submits, fences, queue waits, presents,
                                 texture and sync finalizes */
    uint32_t presents_posted; /* presents queued (game threads, under lock) */
    uint32_t presents_run;    /* presents run (service thread; waited on) */
    uint32_t presents_made;   /* 1: the one queued last should get frames made
                                 (o2n_fg_makes; game threads, under lock) */
    uint32_t presents_most;   /* most queued and not run at once since the last summary */
    uint64_t present_waits;   /* presents that waited for an earlier one to run */
    uint64_t sync_calls;      /* calls made synchronously that could have queued */
    uint64_t sync_long;       /* of those, submits with a control list too long to copy */
    uint64_t sync_broken;     /* ... with a control list that does not read as one */
    uint64_t sync_ring;       /* ... whose copies did not fit the copy ring */
    uint32_t long_most;       /* the longest control list copied (pieces) */
    uint64_t full_waits;      /* adds that waited for room (entries or copies) */
    uint32_t ctl_head;        /* control entries copied (game threads, under lock) */
    uint32_t ctl_tail;        /* control entries no longer read (service thread) */
    NvnPostEntry e[NVN_POST_SLOTS];
    uint64_t ctl[NVN_POST_CTL]; /* the submits' handle lists and control
                                   lists, each in one run; a control list is
                                   its pieces and an end entry (nvn.c post) */
} NvnPost;
extern NvnPost g_nvn_post;
/* gpu_present_wait = game or display (nvn.c), and the game's waits for a
   window texture so far (count, CPU ticks; the frame pacing report). */
extern bool g_nvn_present_game;
extern uint64_t g_nvn_acquire_waits, g_nvn_acquire_wait_ticks;
/* GPU timestamp conversions asked for by game threads whose sync wait ended
   without a service call (nvn.c sync_wait_here): asks so far, and the
   newest ask the service thread has answered (o2n_nvn_ts_serve). */
extern uint32_t g_nvn_ts_want, g_nvn_ts_done;

/* 1 while the service thread runs a frame again (nvn_dk.c fb_run): no wait
   for a sync ends, so the game leaves that frame's buffers as they are. */
extern uint32_t g_nvn_sync_hold;
/* The CPU address and value of the GPU semaphore a queue fence waits for
   (third_party/deko3d/o2n_dk_fence.cpp); false for other fences. */
bool o2n_dk_fence_semaphore(const DkFence *f, volatile uint32_t **sem, uint32_t *value);

/* The GPU memory blocks the runtime gave the game, tagged with their pool's
   slot: whole-pool blocks (and a shader code pool's address, a virtual
   pool's range) and every partial block (nvn.c, game_buf_addr). Each keeps
   the pool offset its block starts at, in 4 KiB units (NVN_SPAN_OFF_NONE:
   none fits), for the CPU address of GPU memory (nvn_dk.c gpu_cpu_span).
   The service thread writes it (o2n_nvn_gpu_span_add/drop), game threads
   read it. */
#define NVN_SPAN_OFF_NONE UINT32_MAX
extern O2nSpanSet g_nvn_gpu_spans;
void o2n_nvn_gpu_span_add(uint32_t slot, uint64_t gpu, uint64_t size, uint64_t off);
void o2n_nvn_gpu_span_drop(uint32_t slot);
/* Buffer addresses in 2 MiB the game's pool memory shares (game threads add
   up; the frame pacing report reads them): looked up, found by the index's
   binary search or by the walk over every pool, and the ticks they took. */
extern uint64_t g_nvn_addr_slow, g_nvn_addr_walks, g_nvn_addr_ticks;

enum {
    NC_DEVICE = 1,      /* make the deko3d device (origin, depth in a[0], a[1]) */
    NC_POOL_BLOCK,      /* a[0] pool slot: make its memory block (a[1] 1: destroy it,
                           2: give back what was never written, o2n/giveback.h) */
    NC_QUEUE_INIT,      /* a[0] queue slot, a[1] flags */
    NC_QUEUE_FINI,
    NC_SUBMIT,          /* a[0] queue slot, a[1] n, a[2] NVN_SUBMIT_*, p[0] handles */
    NC_QUEUE_FENCE,     /* a[0] queue, a[1] sync slot */
    NC_QUEUE_WAIT,      /* a[0] queue, a[1] sync slot */
    NC_QUEUE_FINISH,    /* a[0] queue, a[1] 0 first call / 1 again; result 1: not yet */
    NC_SYNC_POLL,       /* a[0] sync slot, a[1] timeout ns, a[2] 1: from the present gate's
                           thread in a frame that is not shown; result: NVN_SYNC_* */
    NC_TEX_INIT,        /* p[0] NvnTex (filled by the caller), a[3] the game's return
                           address; out: slot in a[0] */
    NC_TEX_FINI,        /* a[0] slot */
    NC_SAMPLER_DESC,    /* p[0] NvnSamplerParams, out[0] DkSamplerDescriptor */
    NC_WIN_INIT,        /* a[0] window slot */
    NC_WIN_FINI,
    NC_PRESENT,         /* a[0] queue, a[1] window, a[2] index */
    NC_PROG_FREE,       /* a[0] program slot */
    NC_PROG_BLOCK,      /* a[0] block of the program table to make */
    NC_DEVICE_RESET,    /* close the device if no queue, window or pool block is left */
    NC_GUARD_TEST,      /* self-test: provoke a deko3d error; result 0 if the guard caught it */
    NC_TEXELS,          /* a[1] texture slot, a[2] 1 read; p[0] view or NULL, p[1] region,
                           p[2] rows to write, out[0] rows read (packed); a read with
                           a[3] a CPU address, a[4] a length: those bytes copied to
                           out[1] right after the GPU copy */
    NC_RANGE,           /* a[0] pool slot, a[1] offset, a[2] size: GPU address of that
                           range in a[3] (a partial block made if needed), 0 on failure */
    NC_SYNC_SIGNAL,     /* a[0] sync slot: fence it on the first live queue */
    NC_SHADER_SEEN,     /* a[0] CPU address, a[1] size: shader code that is keyed (and its
                           key cached); a[4] 1: what only such code fills may be given
                           back (lazy memory; the game's own with own-memory reclaims) */
    NC_SHADER_POOL,     /* a[0] n, a[1] pool slot, p[0] NvnPrekey[n]: shaders keyed ahead
                           (nvn.c code_pool_prekey): their constants kept, their code given
                           back as NC_SHADER_SEEN does; a[2] out: bytes given back */
    NC_CS_TEST,         /* self-test: run the compute shader tests on the card
                           (nvn_cstest.c); result: the number that failed */
    NC_GPU_BENCH,       /* self-test: time draw commands on the GPU (nvn_bench.c); its
                           result is its log lines */
    NC_VMAP,            /* a[0] virtual pool slot, a[1] n, p[0] NvnVmapReq[n]: map and
                           unmap pages (nvnMemoryPoolMapVirtual) */
    NC_SYNC_FINI,       /* a[0] sync slot: free it (queued after the work that uses it) */
};

/* gpu_block_reuse (o2n/blockkeep.h). Any thread: whether a kept block
   overlaps [addr, addr + size) (a torn read counts as one). */
bool o2n_nvn_kept_overlap(uint64_t addr, uint64_t size);
/* The kept blocks' memory (the reclaim leaves it alone); any thread. */
void o2n_nvn_kept_spans(void (*fn)(void *ctx, uint64_t addr, uint64_t size), void *ctx);

/* --- virtual memory pools (nvn_vpool.c; service thread unless noted) ------ */

/* A mapping request with the physical pool as a slot (0: unmap). */
typedef struct {
    uint32_t pslot;
    int32_t storage_class;
    int64_t poff, voff;
    uint64_t size;
} NvnVmapReq;

/* The GPU range of virtual pool slot (pool_block for a virtual pool). */
uint32_t o2n_nvn_vpool_reserve(uint32_t slot);
/* nvnMemoryPoolMapVirtual: n requests, in order. */
uint32_t o2n_nvn_vmap(uint32_t slot, const NvnVmapReq *q, uint32_t n);
/* Pool slot is finalized: its own mappings and its pages in other pools are
   unmapped, its range freed. */
void o2n_nvn_vpool_destroy(uint32_t slot);
/* A texture's image at offset off of virtual pool slot; false if it cannot
   be made. */
bool o2n_nvn_vtex(DkImage *img, const DkImageLayout *l, uint32_t slot, uint64_t off);
/* Whether o2n_nvn_vtex for a depth texture with layout l at off in virtual
   pool slot would leave every page's kind as it is: each page under it is
   mapped in the pool's depth range and has the texture's kind there
   already (a texture made again where one of its kind was). Its set-up
   then changes nothing queued work draws through (nvn_dk.c
   tex_init_rekinds). */
bool o2n_nvn_vtex_kind_kept(const DkImageLayout *l, uint32_t slot, uint64_t off);
/* Boot self-test verdicts (nvn_selftest.c): 0 not run, 1 works, 2 failed
   (the mechanism stays off), 3 being tested. */
extern uint8_t g_nvn_gb_test;   /* give-back (o2n/giveback.h), runs mapped at first use */
extern uint8_t g_nvn_ximg_test; /* image mappings of the runtime's own */
/* A depth texture in those that does not start on a 64 KiB page. */
extern uint8_t g_nvn_ximg_offpage;
/* The self-test: memory blocks are made without deko3d's image mappings. */
extern uint8_t g_nvn_force_noimage;
/* Game pools get plain deko3d blocks and image mappings of the runtime's
   own (nvn_vpool.c): when the self-test forces it, or once image mappings of
   the runtime's own passed it. */
bool o2n_nvn_own_images(void);
/* A pool's GPU memory blocks keep the CPU's caches (gpu_cached_pools,
   nvn.c). */
bool o2n_nvn_pool_cpu_cached(uint32_t flags);
void o2n_nvn_cached_pool_left(void);
/* A pool is mapped past the GPU's L2 cache (NVN_POOL_GPU_UNCACHED and
   gpu_uncached_pools uncached, nvn_dk.c). */
bool o2n_nvn_pool_gpu_uncached(uint32_t flags);

/* Image mappings of the runtime's own over a block that has no deko3d image
   mappings (nvn_vpool.c; service thread): block mb over [cpu, cpu + size) of
   a pool with these flags, NULL on failure (logged). An image at off in it
   (pitch: at pitch_gpu + off) is pointed at them. Destroyed before mb. */
struct NvnXImg;
struct NvnXImg *o2n_nvn_ximg_create(uint32_t slot, DkMemBlock mb, uint8_t *cpu, uint64_t size,
                                    uint32_t flags);
void o2n_nvn_ximg_destroy(struct NvnXImg *x);
const char *o2n_nvn_ximg_find(const struct NvnXImg *x, uint64_t addr, uint64_t *off, bool near);
/* Logs the page kind changes in depth mappings over GPU address addr's
   page, newest first (the GPU fault report). */
void o2n_nvn_kind_log(uint64_t addr);
/* Submits so far, all queues (nvn_dk.c). */
uint64_t o2n_nvn_submits_all(void);
/* Notes a GPU range that goes (a pool's block, slot; an image mapping of
   the runtime's, slot 0; any other deko3d block, UINT32_MAX from the wrap
   of dkMemBlockDestroy) for the GPU fault report (nvn_dk.c). Any thread. */
void o2n_nvn_gone_note(uint32_t slot, uint64_t gpu, uint64_t size);
/* Notes a GPU range the runtime maps (what: O2N_SPACE_*; slot: its pool,
   0 if none) for the GPU fault report's list of what was mapped and
   unmapped near the faulting address (nvn_dk.c). Any thread. */
enum { O2N_SPACE_BLOCK, O2N_SPACE_XGENERIC, O2N_SPACE_XDEPTH };
void o2n_nvn_space_note(uint32_t what, uint32_t slot, uint64_t gpu, uint64_t size);
bool o2n_nvn_ximg_tex(DkImage *img, const DkImageLayout *l, uint32_t slot, struct NvnXImg *x,
                      uint64_t pitch_gpu, uint64_t off);
/* Maps the runs of virtual pool slot under [off, off + size) that wait for
   their first use (service thread). */
uint32_t o2n_nvn_vpool_ensure(uint32_t slot, uint64_t off, uint64_t size);
/* Bytes of [addr, addr + size) of a pool's memory not committed now: lazy
   memory never mapped, or given back (o2n/giveback.h). */
uint64_t o2n_nvn_uncommitted(uint64_t addr, uint64_t size);
/* The deko3d device is closed. */
void o2n_nvn_vpool_device_reset(void);
/* nvn_dk.c: makes lazily mapped memory of pool h real before the GPU maps it. */
uint32_t o2n_nvn_commit(NvnPoolHost *h, uint32_t slot, uint64_t addr, uint64_t size);
/* Mapped runs in all virtual pools (any thread reads it). */
extern uint32_t g_nvn_vp_runs;
/* The boot self-test's verdict on page mapping (launcher thread writes it
   before the game starts): 0 not tested (mapping is tried), 1 works, 2 does
   not (a virtual pool then gets memory only by aliasing a physical pool). */
extern uint8_t g_nvn_vp_mode;
/* Its verdict on giving a depth texture in a virtual pool its page kind
   (the pool's depth range): 0 not tested (it is done), 1 works, 2 does not
   (the texture keeps the kind of the game's mapping), 3 the self-test runs
   (a texture that cannot get its kind fails). */
extern uint8_t g_nvn_vp_rekind;

uint32_t o2n_nvn_service(void *call);
/* Service thread only: a guarded dkMemBlockCreate (NULL on a deko3d error),
   the count of deko3d errors so far, and the compute shader tests. */
DkMemBlock o2n_nvn_memblock(const DkMemBlockMaker *mm);
uint32_t o2n_nvn_dk_errors(void);
uint32_t o2n_nvn_cstest(DkDevice dev);
/* layers_only: only the layer probes the geometry shader fold needs
   (o2n_nvn_bench_layer_register_ok), no timing; for a boot without
   Diagnostics whose game folds draws (o2n_nvn_gs_fold_wanted). */
void o2n_nvn_bench(DkDevice dev, bool layers_only);
/* What a change between two draws costs while a long pixel shader runs
   (nvn_drawbench.c): log lines only. */
void o2n_nvn_draw_bench(DkDevice dev);
/* What a vertex shader's inputs cost (nvn_vtxbench.c): log lines only. */
void o2n_nvn_vertex_bench(DkDevice dev);
/* Whether gpu_gs_fold is on or alternate in this boot and the pack's
   shaders.gsfold holds at least one recipe. */
bool o2n_nvn_gs_fold_wanted(void);
/* gpu_passthrough_test is on (nvn_bench.c). */
bool o2n_nvn_passthrough_test(void);
/* Whether this boot's bench found that the layer register (0x573) puts
   plain draws into the layers it names, alone, next to Zcull and after it
   is put back (its layer probes); false when the probes did not run
   (Diagnostics off and gpu_gs_fold off) or a probe was wrong. Service
   thread. */
bool o2n_nvn_bench_layer_register_ok(void);
/* Present upscalers (nvn_upscale.c, o2n/upscale.h), service thread.
   o2n_up_wants: mode is on, the crop src is smaller than dst and the
   window texture's NVN format is one the passes read (and no set-up or
   self-check failed). o2n_up_present: records and submits the passes on
   the upscale queue, which first waits for *before; *done is signalled
   when the target holds the picture. False: nothing was submitted (the
   caller blits). The first call sets up the queue and runs the self-check.
   o2n_up_failed: a deko3d error in o2n_up_present; the blit from then on.
   o2n_up_fini: with the device. */
bool o2n_up_wants(uint32_t mode, O2nUpRect src, O2nUpRect dst, uint32_t nvn_format);
bool o2n_up_present(uint32_t mode, const DkFence *before, const DkImage *src,
                    uint32_t src_nvn_format, uint32_t tex_w, uint32_t tex_h, O2nUpRect crop,
                    const DkImage *target, uint32_t target_w, uint32_t target_h, O2nUpRect dst,
                    DkFence *done);

/* The view format that reads a window texture's bytes as they are: the
   plain form of an sRGB window format (NVN), None (the image's own) for
   any other. The console's display shows a window's bytes unconverted, so
   the present must not decode sRGB on the way (the 2D engine's copy and a
   sampler would). */
static inline DkImageFormat nvn_window_raw_format(uint32_t nvn_format)
{
    switch (nvn_format) {
    case 0x37:
        return DkImageFormat_RGBX8_Unorm;
    case 0x38:
        return DkImageFormat_RGBA8_Unorm;
    case 0x9B:
        return DkImageFormat_BGRX8_Unorm;
    case 0x9C:
        return DkImageFormat_BGRA8_Unorm;
    default:
        return DkImageFormat_None;
    }
}
void o2n_up_failed(void);
/* Frame generation (frame_generation, nvn_fg.c), service thread; the
   present path is nvn_dk.c's (present_fg). o2n_fg_on: set, and no error turned it off.
   o2n_fg_ready: the generator exists, made for w x h frames at the first
   call. o2n_fg_begin: takes a command list on the frame generation queue
   (o2n_fg_queue) for one present, with room for calls generator calls
   (push and generate); o2n_fg_end submits it. o2n_fg_push: waits for
   *ready (the game queue's fence after the frame), copies the crop sr of
   src into the generator's input, signals *copied and pushes the frame;
   false while there is no pair of frames yet (the first after a start).
   o2n_fg_step: the refreshes each shown picture of a present of interval
   k stays up, by frame_generation_target (o2n/fgsched.h): 1 (60 fps) or 2
   (30); with auto (o2n_fg_auto) by k, o2n_fgs_step_auto. o2n_fg_makes:
   whether a present of this interval is expected to get frames made: one
   above the step does, unless the last such present was shown without (a
   map or a menu, the CPU boost), as o2n_fg_made (service thread) noted at
   each present. Any thread.
   o2n_fg_interval: the interval a present of this one counts as: for 1, a
   game without a frame rate of its own, at target 60 or auto the refreshes
   its presents fill now (o2n/fgfill.h; 1: no frames made); else itself.
   Any thread. o2n_fg_fill: the same for the present that runs now, once
   for each: it may fill one refresh more.
   o2n_fg_plan (step 2, auto, frame_generation_delay or _pace only, before
   the push and before a swapchain image is taken): the slots of this
   present of interval k that show a picture (bit j: slot j), from the
   refresh count since the generator's restart (o2n_fgs_slots), or with
   frame_generation_pace from the game's frame time (o2n_fgp_plan); it
   decides now whether the push starts the generator again, and the push
   keeps that decision. Slot 0 alone when the
   push will have no pair. o2n_fg_push_alone: a push whose present shows
   no frame at slot 0 (step 2): the end of its timing, in place of the
   first generate.
   o2n_fg_generate: the frame at t between the last two (first: the first
   of this game frame, timed with the push).
   o2n_fg_ahead_on: frame_generation_ahead is set and frame generation on.
   o2n_fg_ahead_alternate: it is alternate; o2n_fg_ahead_flip turns it on
   or off (the frame pacing summary).
   o2n_fg_ahead: the frames of stages (bit s: stage s, o2n_fgs_ahead) of
   the present of interval k just pushed, at (s + 1) / k, or at the planned
   places with frame_generation_pace (o2n_fg_at), each image held for its
   stage; own: in a list of their own (after a picture of the present),
   else in the push's list after o2n_fg_push_alone.
   o2n_fg_ahead_image: the image held for stage s, which then holds none;
   NULL when there is none or a generate since wrote over it (logged once).
   o2n_fg_real: the game's frame of the last push. o2n_fg_failed: a deko3d error, off from now on.
   o2n_fg_delay: frame_generation_delay is set and frame generation on (then
   o2n_fg_plan runs at step 1 too). o2n_fg_delay_copy: with it or
   frame_generation_pace, after o2n_fg_plan and before the push, slot 0
   shows the game's frame of the last push (the plan has a pair and there
   is that frame).
   o2n_fg_pace: frame_generation_pace is in use and frame generation on:
   o2n_fg_plan then gives the slots of o2n/fgpace.h.
   o2n_fg_pace_alternate: it is alternate; o2n_fg_pace_flip turns it on or
   off (the frame pacing summary), from the next o2n_fg_pace_latch, which
   comes before a present's plan, once the present before is through.
   o2n_fg_slots: the slots a present of interval k can have (k, or
   O2N_FGP_SLOTS with the pace). o2n_fg_at: where slot s's picture stands
   between the game's last two frames (0 to 1).
   o2n_fg_worked: the part of a time span on the GPU (its ticks) in which
   frame generation's last lists ran.
   o2n_fg_plain: a game present shown without frame generation; the next
   push starts again, so no frame is made between frames with that one
   shown between them. o2n_fg_name: the network's name. o2n_fg_gpu_us:
   the GPU span of its work per game frame (first timestamp to last, with
   the game's work that ran between) since the last call, in us; 0 with
   none timed.
   o2n_fg_window_log: the frame pacing report's line, with the later
   stages' counts from nvn_dk.c. o2n_fg_fini: with the device. The mode
   comes from o2n_nvn_set_frame_generation (o2n/gfx.h). */
bool o2n_fg_on(void);
bool o2n_fg_ready(uint32_t w, uint32_t h);
DkCmdBuf o2n_fg_begin(uint32_t calls);
void o2n_fg_end(void);
DkQueue o2n_fg_queue(void);
uint32_t o2n_fg_step(uint32_t k);
int32_t o2n_fg_interval(int32_t interval);
int32_t o2n_fg_fill(int32_t interval);
bool o2n_fg_makes(int32_t interval);
void o2n_fg_made(int32_t interval, bool made);
bool o2n_fg_auto(void);
uint32_t o2n_fg_plan(uint32_t k);
bool o2n_fg_push(DkCmdBuf cb, DkFence *ready, const DkImageView *src, const DkImageRect *sr,
                 DkFence *copied, uint32_t ui, const NvnTexHost *win);
void o2n_fg_push_alone(DkCmdBuf cb);
const DkImage *o2n_fg_generate(DkCmdBuf cb, float t, bool first);
bool o2n_fg_ahead_on(void);
/* The game's CPU boost is on: no frames are generated (o2n_nvn_cpu_boost). */
bool o2n_fg_paused(void);
bool o2n_fg_ahead_alternate(void);
void o2n_fg_ahead_flip(void);
void o2n_fg_ahead(DkCmdBuf cb, uint32_t stages, uint32_t k, bool own);
const DkImage *o2n_fg_ahead_image(uint32_t s);
const DkImage *o2n_fg_real(void);
bool o2n_fg_delay(void);
bool o2n_fg_delay_copy(void);
bool o2n_fg_pace(void);
bool o2n_fg_pace_alternate(void);
void o2n_fg_pace_flip(void);
void o2n_fg_pace_latch(void);
uint32_t o2n_fg_slots(uint32_t k);
float o2n_fg_at(uint32_t s, uint32_t k, bool delay);
uint64_t o2n_fg_worked(uint64_t a, uint64_t b);
uint32_t o2n_fg_width(void);
uint32_t o2n_fg_height(void);
void o2n_fg_failed(void);
void o2n_fg_plain(void);
/* The display (o2n/fgdisplay.h). o2n_fg_sent: the list just ended presents
   the picture of slot slot (after dkQueuePresentImage), up hold
   refreshes, of kind O2N_FGD_*. o2n_fg_watch: pictures whose GPU work is done go to the
   model; true while one is still on the GPU (the service thread then
   looks again soon). o2n_fg_look: a look at the window's buffer event
   that began at t0 (ns) found an image free or not; a look that waited,
   or one under a millisecond after a look that found none, gives a
   refresh time. o2n_fg_input_mark: an input slot for the next push (0:
   none), and in *game the address where the game's queue writes a
   timestamp before the fence that push waits for; o2n_fg_input: that slot
   for the next push. A first picture after the push gets its input times
   in the model (o2n_fgd_input). */
void o2n_fg_sent(uint32_t hold, uint32_t kind, uint32_t slot);
uint32_t o2n_fg_input_mark(DkGpuAddr *game);
void o2n_fg_input(uint32_t in);
void o2n_fg_look(bool free, uint64_t t0);
const char *o2n_fg_name(void);
uint32_t o2n_fg_gpu_us(void);
void o2n_fg_window_log(uint64_t frames, uint64_t stages_flushed, uint64_t stage_wait_ticks,
                       uint64_t stages);
void o2n_fg_fini(void);
/* frame_generation_ui (nvn_fg.c): UI masks for limitlessNX.
   o2n_fg_ui_now: the masks are on now (frame generation running, not
   paused). o2n_fg_ui_listed: a dispatch of compute shader key (its pack
   key, after shader_swap) finishes the scene.
   o2n_fg_ui_clean: after such a dispatch, in the game queue's list cb
   (the dispatch done and its writes seen: the caller's barrier), copies
   texture t, its image 0, into a copy of the picture before the UI; the
   copy waits for the last compare that read the same copy. Each later
   dispatch before the next present takes the same copy again.
   o2n_fg_ui_take: at a present, in queue order: the copy since the last
   present (its number, 0: none), which no later present gets;
   o2n_fg_ui_peek the same without taking it.
   o2n_fg_ui_clean with draw: just after a frame_generation_ui_draw's draw
   (o2n_fg_ui_draw_listed: its pixel shader key), its colour target t,
   into copies of its size and format; in a frame with a copy, only of the
   same picture with no other draw onto it since (o2n_fg_ui_over: a draw
   onto t while a copy is taken).
   o2n_fg_ui_plain: a present with copy tag is shown without made frames:
   the masks are on and it has no copy (none of the listed shaders ran in
   its frame: a map or menu drawn another way, whose UI no mask finds);
   count: count it for the frame pacing summary (once a present).
   o2n_fg_push's ui is that number for its frame, win the window texture
   it copies from: with both, after *copied it compares its copy of the
   frame with the picture's into limitlessNX's mask (fgui_csh.glsl) and
   pushes the frame with it, else without one.
   o2n_fg_ui_alternate: frame_generation_ui = alternate; o2n_fg_ui_flip
   turns the masks on or off (the frame pacing summary). */
bool o2n_fg_ui_now(void);
bool o2n_fg_ui_listed(uint64_t key);
bool o2n_fg_ui_draw_listed(uint64_t key);
void o2n_fg_ui_clean(DkCmdBuf cb, const NvnTexHost *t, bool draw);
uint32_t o2n_fg_ui_take(void);
uint32_t o2n_fg_ui_peek(void);
void o2n_fg_ui_over(const NvnTexHost *t);
bool o2n_fg_ui_plain(uint32_t tag, bool count);
bool o2n_fg_ui_alternate(void);
void o2n_fg_ui_flip(void);

/* Scene upscaler (scene_upscale, nvn_dk.c scene_stretch) and FXAA
   (scene_fxaa: FXAA on the scene first, then the upscale, mode O2N_UP_NONE
   a bilinear pass), service thread. o2n_up_scene_ready: mode (with fxaa)
   can upscale into a w x h target of NVN format nvn_format (RGBA8 or its
   sRGB form); the first call sets up the queue and runs the self-check.
   o2n_up_scene: after *before, upscales the part of img (w x h) that
   viewport rectangle vr drew to all of img, and signals *done; false:
   nothing was submitted. */
bool o2n_up_scene_ready(uint32_t mode, bool fxaa, uint32_t nvn_format, uint32_t w, uint32_t h);
bool o2n_up_scene(uint32_t mode, bool fxaa, const DkFence *before, const DkImage *img,
                  uint32_t w, uint32_t h, O2nUpRect vr, DkFence *done);
/* The DLSS stand-in's upscale (scene_upscale, nvn_dk.c dlss_upscale) and
   FXAA (scene_fxaa: FXAA on the input first, then the upscale, mode
   O2N_UP_NONE a bilinear pass; at 1:1 FXAA alone), service thread.
   o2n_up_dlss_ready: mode (with fxaa) can upscale from NVN format
   in_format to out_format into an output of at most w x h (RGBA8 and its
   sRGB form to either, or RGBA16F and RG11B10F to either: linear light,
   through the tone map), with FXAA's result for an input of up to
   fx_w x fx_h (0: 1:1, none needed); the first call sets up the queue and
   runs the self-check, the first float one the float check. o2n_up_dlss:
   after *before, upscales the rectangle crop of in (in_w x in_h) onto the
   rectangle dst of out (out_w x out_h, no smaller than crop), both in
   memory coordinates (first row first), and signals *done; false: nothing
   was submitted. */
bool o2n_up_dlss_ready(uint32_t mode, bool fxaa, uint32_t in_format, uint32_t out_format,
                       uint32_t w, uint32_t h, uint32_t fx_w, uint32_t fx_h);
bool o2n_up_dlss(uint32_t mode, bool fxaa, const DkFence *before, const DkImage *in,
                 uint32_t in_format, uint32_t in_w, uint32_t in_h, O2nUpRect crop,
                 const DkImage *out, uint32_t out_format, uint32_t out_w, uint32_t out_h,
                 O2nUpRect dst, DkFence *done);
void o2n_up_fini(void);
/* The frame pacing summary's line on the upscales since the last one
   (none: no line), over its frames. Service thread. */
void o2n_up_window_log(uint64_t frames);
/* Fills an image layout from a texture record; false if deko3d cannot make it.
   Pure (deko3d's image code calls nothing): game threads use it. */
bool o2n_nvn_layout(const NvnTex *t, DkImageLayout *out);
/* The image of a texture with levels left out (NvnTex cut): its chain from
   level cut on, laid out as those levels lie in the whole chain. */
bool o2n_nvn_layout_cut(const NvnTex *t, DkImageLayout *out);
/* The Texture size setting (o2n_nvn_set_texture_size): 0 for full detail. */
uint32_t o2n_nvn_texture_size(void);
/* The boot self-test of textures with levels left out (nvn_selftest.c
   cut_test): 0 not run (no cuts), 1 passed, 2 failed (no cuts), 3 running
   (its own memory is cut, never given back). */
extern uint8_t g_nvn_cut_test;
/* Its pass in a pool the CPU may touch (data converted at init from the cut
   on): 1 passed; else such textures keep their full size. */
extern uint8_t g_nvn_cut_cpu_test;
/* Block size in pixels of an NVN format: 1x1 unless block-compressed. */
void o2n_nvn_block_size(uint32_t format, uint32_t *bw, uint32_t *bh);
/* Service thread, at each submit: converts the Switch 2 tiled data that
   arrived in CPU-inaccessible texture storage after nvnTextureInitialize
   (nvn.c). */
void o2n_nvn_nocpu_sweep(void);
/* Service thread, pool_block of a finalized pool after its GPU blocks are
   gone: its converted ranges go back to the Switch 2's order (nvn.c). */
void o2n_nvn_nocpu_pool_gone(uint32_t slot);
/* Whether the chunk at addr was given back (o2n/giveback.h; any thread,
   atomics only). */
bool o2n_nvn_gb_out(uint64_t addr);
/* The CPU address of a GPU address inside a pool that has a memory block, or
   NULL (nvn.c; any thread). */
const uint8_t *o2n_nvn_gpu_to_cpu(uint64_t gpu, uint64_t size);
/* The pool (1-based slot) whose GPU block holds gpu: 0 none, -1 not known
   from the index of GPU blocks (nvn.c; any thread). */
int o2n_nvn_gpu_pool(uint64_t gpu);
/* The data finalized pools left (nvn_dk.c, o2n/giveback.h O2nGbKeep) and
   memory given back with its data (keyed shader code, and kept data a
   reclaim needed). Whether the service thread notes a pool's data when the
   pool is finalized (any thread): */
bool o2n_nvn_fin_drop_wanted(uint32_t flags, const void *mem, uint64_t size);
/* nvnMemoryPoolInitialize: counts and logs a pool made over such data still
   kept, over such data a reclaim gave back, or over memory given back with
   its data that nothing wrote since (game threads; atomics only). */
void o2n_nvn_drop_check(uint32_t slot, uint32_t flags, const void *mem, uint64_t size);
/* nvnTextureInitialize: bytes of the texture's storage at p that read zero
   now in chunks where a reclaim gave back the data a finalized pool left
   (game threads; atomics only). */
uint64_t o2n_nvn_lost_zero(const uint8_t *p, uint64_t size);
/* Whether keyed shader code at [addr, addr + size) was given back and not
   written since, and whether memory at addr may be given back with its data
   later (shader code, the levels a texture leaves out; game threads). */
bool o2n_nvn_code_gone(uint64_t addr, uint64_t size);
bool o2n_nvn_may_drop(uint64_t addr);
/* The shader key table: entries used, and inserts that found no room
   (nvn.c). */
void o2n_nvn_shader_cache_stats(uint32_t *used, uint32_t *full);
/* An image view from a texture slot and an NVN view (NULL: whole texture). */
bool o2n_nvn_view(uint32_t tex, const NvnView *v, DkImageView *out);

