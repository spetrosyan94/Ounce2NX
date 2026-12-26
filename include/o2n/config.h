#pragma once

/*
 * Per-game files under sdmc:/switch/ounce2nx/games/<folder>/:
 *   game.ini      which installed title boots this folder (written by
 *                 scripts/sdftp.py push-game from the game profile)
 *   settings.ini  the game's settings (edited with the settings app)
 *
 * Only settings that change behaviour exist here. Every field has a line
 * in config/settings.ini.example.
 */

#include <stdbool.h>
#include <stdint.h>

#include "o2n/patch.h"
#include "o2n/peek.h"
#include "o2n/pgate.h"

#define O2N_PATH_MAX 512
#define O2N_NAME_MAX 128
/* romfs_hide lines in game.ini: how many, and the longest path (bytes with
   the terminator). */
#define O2N_ROMFS_HIDE_MAX 16
#define O2N_GAME_LOG_MAX 4
#define O2N_PROBE_MAX 8
/* Probe veneers: the probes, the present gate (present_gate), the scene
   GPU time (scene_gpu_time) and the frame steps (frame_steps). */
#define O2N_PROBE_SLOTS (O2N_PROBE_MAX + 3)
/* Option sets (game.ini "option" lines): how many, and the longest name and
   label (bytes with the terminator). */
#define O2N_OPTION_MAX 48
#define O2N_OPTION_NAME_MAX 16
#define O2N_OPTION_LABEL_MAX 64
#define O2N_OPTION_NOTE_MAX 96
#define O2N_ROMFS_HIDE_LEN 160
/* exefs_hide lines in game.ini: at most one per subsdk module. */
#define O2N_EXEFS_HIDE_MAX 10

#define O2N_SD_ROOT "sdmc:/switch/ounce2nx"
#define O2N_GAMES_DIR O2N_SD_ROOT "/games"
/* Frame generation's network: made on a PC from the player's own
   Lossless.dll (third_party/limitlessnx/tools/lsfg_convert.py). */
#define O2N_FG_PACK_PATH O2N_SD_ROOT "/limitlessnx-network.pack"
/* Larger than any pack (one is about 475 KiB): read no more of a file. */
#define O2N_FG_PACK_MAX (4u << 20)
/* frame_generation_target = auto, as O2nConfig and O2nGameInfo hold it (60
   and 30 are held as they are). */
#define O2N_FG_TARGET_AUTO 1u
/* frame_generation_ui_shader lines a game.ini may have. */
#define O2N_FG_UI_SHADERS 8u
/* frame_generation_ui_draw lines a game.ini may have. */
#define O2N_FG_UI_DRAWS 8u
/* Shared logs: a title that did not find its folder, and titles built
   before each game had its own (O2N_GAME_LOG_DIR). */
#define O2N_LOG_DIR O2N_SD_ROOT "/logs"
/* In a game's folder: its logs and captures (o2n_log_dir). */
#define O2N_GAME_LOG_DIR "logs"
/* In a game's folder: starts the draw dump when present ("after M frames
   N", nvn_dk.c). */
#define O2N_DRAWDUMP_NAME "drawdump.txt"
/* In a game's folder: a frame bench's request (o2n/framebench.h). */
#define O2N_FRAMEBENCH_NAME "framebench.txt"
/* In a game's folder: each module the game loads with nn::ro, kept once as
   <build ID>.nro for the PC shader extractor (src/runtime/ro.c,
   scripts/sdftp.py pull-modules). */
#define O2N_MODULE_DIR "modules"
/* Compute shader tests run by the NVN self-test when present (nvn_cstest.c). */
#define O2N_CSTEST_DIR O2N_SD_ROOT "/cstest"
/* The draw dump request of titles built before O2N_DRAWDUMP_NAME, still
   read when the game's folder has none. */
#define O2N_DRAWDUMP_FILE O2N_SD_ROOT "/drawdump.txt"
#define O2N_SETTINGS_NAME "settings.ini"
#define O2N_GAME_INFO_NAME "game.ini"
/* In a game's folder: the shaders earlier boots loaded (nvn_dk.c). */
#define O2N_WARM_NAME "shaders-warm.txt"

#define O2N_CONFIG_VERSION 3
/* retry_stop: consecutive failures of one IPC command after which the game
   is stopped; 0 (the default) is off. */
#define O2N_RETRY_STOP_DEFAULT 0
#define O2N_RETRY_STOP_MAX 100000
/* fps_limit: presents a second, 0 (off) or O2N_FPS_LIMIT_MIN..MAX. */
#define O2N_FPS_LIMIT_MIN 20u
#define O2N_FPS_LIMIT_MAX 60u
/* texture_size: the longest side, in pixels, a texture is drawn at; 0
   (full) or one of these. Larger textures with a mip chain are drawn from
   their first level that fits, and the memory of the levels above it is
   given back (nvn.c tex_cut). */
#define O2N_TEXTURE_SIZE_COUNT 5u
extern const uint32_t o2n_texture_sizes[O2N_TEXTURE_SIZE_COUNT]; /* 2048, 1024, 512, 256, 128 */
/* The recording buffer an application hands am (libnx, switchbrew: 0x6000000). */
#define O2N_VIDEO_CAPTURE_BYTES 0x6000000ull

typedef enum {
    O2N_TRACE_OFF = 0,   /* nothing per call */
    O2N_TRACE_FIRST = 1, /* the first few calls of each kind, then a count */
    O2N_TRACE_ALL = 2,   /* every call (slow, large logs) */
} O2nTraceMode;

typedef enum {
    O2N_STOP_SELFTEST = 0, /* run the self-test only */
    O2N_STOP_MAP = 1,      /* load, rewrite and map the game, then unmap */
    O2N_STOP_RUN = 2,      /* enter the game */
} O2nBootStop;

typedef struct {
    int version;
    int log_level;        /* O2nLogLevel */
    O2nTraceMode svc_trace;
    O2nTraceMode ipc_trace;
    O2nBootStop boot_stop;
    uint32_t retry_stop;  /* 0 = never stop a retry loop */
    bool overlay;         /* status strip over the game's picture (frames, activity, log) */
    /* The title's start screen before the game, where + or - opens the
       settings app (src/game/main.c). */
    bool start_screen;
    /* Video recording (holding Capture): the runtime gives am
       O2N_VIDEO_CAPTURE_BYTES of transfer memory at boot. Needs the title's
       NACP VideoCapture = 1, which pack-game writes. */
    bool video_capture;
    uint32_t fps_limit;   /* presents a second at most; 0 = the game's own pace */
    /* The render resolution (render = <w>x<h>), in both modes: one of the
       game's render sizes (o2n_render_sizes); another value means the
       largest offered size not above it. Default 1280x720, or the
       profile's (O2nGameInfo render_w/h). render_set: it came from the file
       (or the settings app); until then o2n_config_game_defaults takes the
       profile's. */
    uint16_t render_w, render_h;
    bool render_set;
    /* upscaling = none|<value>: the member "<group>:<value>" of the game's
       upscale group, which upscales the scene to O2N_OUTPUT_WIDTH x HEIGHT;
       empty (none): the picture is the render size, stretched to the
       screen by the runtime. A value the game does not declare is none. */
    char upscaling[O2N_OPTION_NAME_MAX];
    /* upscaling came from the file (or the settings app); until then
       o2n_config_game_defaults takes the profile's default member. */
    bool upscaling_set;
    /* dynamic = on|off: lower the scene, as far as the floor
       (dynamic_floor = <w>x<h>, a render size below the render resolution),
       to hold the fps limit. Default on, floor 640x360, or the profile's
       floor (O2nGameInfo floor_w/h). floor_set: the floor came from the file
       (or the settings app); until then o2n_config_game_defaults takes the
       profile's. dynamic_set: the same for dynamic (O2nGameInfo
       dynamic_off). */
    bool dynamic;
    bool dynamic_set;
    uint8_t sf_width;
    uint8_t sf_drs;
    uint8_t sf_fsr;
    uint8_t sf_fg;
    uint8_t sf_shadow;

    uint16_t floor_w, floor_h;
    bool floor_set;
    /* texture_size = full|2048|1024|512: the largest texture side drawn
       (0: full detail). texture_size_set: it came from the file (or the
       settings app); until then o2n_config_game_defaults takes the
       profile's (O2nGameInfo texture_size). */
    uint32_t texture_size;
    bool texture_size_set;
    /* ram_compression = on|off: compress cold heap memory when the process
       runs short (o2n/zram.h). ram_compression_set: it came from the file
       (or the settings app); until then the profile's (O2nGameInfo). */
    bool ram_compression;
    bool ram_compression_set;
    /* fourth_core = off|on|service (0 off, 1 on, 2 service, as O2nGameInfo
       fourth_core): what of the game's process runs on the console's core 3
       (the 4th CPU core row). fourth_core_set: it came from the file (or the
       settings app); until then the profile's (O2nGameInfo). */
    uint32_t fourth_core;
    bool fourth_core_set;
    /* frame_generation = off|quality|performance (O2nFrameGen): frames made
       between the game's own, for a game whose game.ini offers it
       (O2nGameInfo frame_generation_offered). frame_generation_set: it came
       from the file (or the settings app); until then the profile's, where
       the network is there (o2n_config_framegen), and the file gets no
       line. */
    uint32_t frame_generation;
    bool frame_generation_set;
    /* frame_generation_target = 60|30|auto: the frames a second frame
       generation shows (o2n/fgsched.h). 60 (the default): presents of
       interval 2 to 4 get frames made, a new picture at every refresh. 30:
       presents of interval 3 and 4 get them, a new picture every second
       refresh; those of interval 2 are shown as they are. auto
       (O2N_FG_TARGET_AUTO): each present by its interval, 60 for interval
       2 (a game at 30), 30 for 3 and 4 (at 20 or 15). Another value is
       ignored.
       frame_generation_target_set: it came from the file (or the settings
       app); until then the profile's (O2nGameInfo frame_generation_target),
       60 without one. */
    uint32_t frame_generation_target;
    bool frame_generation_target_set;
    /* console_mode = auto|handheld|docked (O2nConsoleMode): the console mode
       the game is told, by am's GetOperationMode, GetPerformanceMode and
       GetDefaultDisplayResolution answers (ipc.c). handheld and docked hold
       at all times, also after the console is docked or taken out; auto
       passes the console's own answers. Default handheld. */
    uint32_t console_mode;
    /* performance_profile = 0x<configuration>: one of o2n_perf_profiles,
       what the runtime asks apm for in handheld mode (boot.c).
       perf_profile_set: it came from the file (or the settings app); until
       then o2n_config_game_defaults takes the profile's (O2nGameInfo
       perf_profile). */
    uint32_t perf_profile;
    bool perf_profile_set;
    /* language = console|<code>: the language the game is told
       (GetDesiredLanguage, ipc.c), a language code such as pt-BR; empty
       (console) passes the console's answer. language_set: it came from the
       file (or the settings app); until then o2n_config_game_defaults takes
       game.ini's (O2nGameInfo language). */
    char language[8];
    bool language_set;
    /* The picture sent when docked: 720 (the default; the console scales
       1280x720 to the TV) or 1080 (the runtime stretches it to
       O2N_OUTPUT_DOCKED_WIDTH x HEIGHT). Handheld is always 1280x720. Not
       in the settings app. */
    uint32_t docked_output;
    /* The rendering diagnostics: pass summaries, command captures, pass
       readback (rb-N.bin) and screen dumps (screen-N.bmp) on fixed and
       periodic frames. Each one stops the game for seconds while the files
       are written, so they are off unless turned on. */
    bool diagnostics;
    /* GPU time by draw: one frame in a few is timed draw by draw for the
       frame pacing summary (o2n/passtime.h). Those frames run slower, so it
       is off unless turned on. */
    bool draw_timing;
    /* Both sticks pressed in at once start a draw dump of 2 frames (nvn_dk.c,
       "on sticks frames N"; once per start). Off unless turned on. */
    bool draw_dump_sticks;
    /* The player's choice for the game's option sets (O2nGameInfo option),
       by name: "option = <name> on|off" lines. An option without a line
       here takes its default from game.ini. */
    char option_name[O2N_OPTION_MAX][O2N_OPTION_NAME_MAX];
    bool option_on[O2N_OPTION_MAX];
    uint32_t option_count;
} O2nConfig;

void o2n_config_defaults(O2nConfig *cfg);
/* Missing file: defaults, returns true. Unknown keys are ignored. */
bool o2n_config_load(O2nConfig *cfg, const char *path);
/* Writes cfg into the file at path. Its comments and unknown keys stay, and
   a key with a _set flag has a line only when that is set. False when it
   cannot be read or written: the file is then as it was. */
bool o2n_config_save(const O2nConfig *cfg, const char *path);
/* The same, but a key the file does not have gets a line only when it differs
   from def: a default that changes later then reaches the player. */
bool o2n_config_save_changed(const O2nConfig *cfg, const O2nConfig *def, const char *path);
/* A save cut off between its last two steps leaves only the new file, beside
   path: puts it in its place. One left over beside the file is deleted. */
void o2n_config_repair(const char *path);
/* Sets the player's choice for option `name` (adds it if new; false when the
   table is full or the name is invalid). */
bool o2n_config_set_option(O2nConfig *cfg, const char *name, bool on);

typedef enum {
    O2N_MEMORY_LAZY = 0, /* heap mapped on first touch (o2n/commit.h); default */
    O2N_MEMORY_REAL = 1, /* the game gets real heap memory, as much as is free */
} O2nMemoryMode;

/* frame_generation (the settings file and game.ini): frames made between
   the game's own, with limitlessNX's quality or performance network (the
   runtime's nvn_fg.c). */
typedef enum {
    O2N_FG_OFF = 0,
    O2N_FG_QUALITY = 1,
    O2N_FG_PERFORMANCE = 2,
} O2nFrameGen;

/* console_mode (the settings file): the console mode the game is told. */
typedef enum {
    O2N_CONSOLE_AUTO = 0,     /* the console's own answers */
    O2N_CONSOLE_HANDHELD = 1, /* handheld at all times, also when docked */
    O2N_CONSOLE_DOCKED = 2,   /* docked at all times, also in handheld */
} O2nConsoleMode;

/* The apm performance configurations the runtime can ask for in handheld
   mode (boot.c), by the system's own names (switchbrew,
   PerformanceConfiguration). The first is the default: a game.ini without
   a performance_profile line takes it. */
typedef struct {
    uint32_t id;
    const char *name;
} O2nPerfProfile;
#define O2N_PERF_PROFILE_COUNT 4
extern const O2nPerfProfile o2n_perf_profiles[O2N_PERF_PROFILE_COUNT];
/* id's index in o2n_perf_profiles, or -1. */
int o2n_perf_profile_index(uint32_t id);

/* Lazy memory defaults. The heap size is a runtime choice: the reference
   emulator gives Switch 2 titles about 9.5 GiB of heap. */
#define O2N_LAZY_HEAP_MIB_DEFAULT 9728u
#define O2N_LAZY_HEAP_MIB_MIN 512u
#define O2N_LAZY_HEAP_MIB_MAX 30720u
#define O2N_LAZY_CHUNK_KIB_DEFAULT 64u

/* A named option set from game.ini:
     option = <name> on|off <label>
   <name>: letters, digits and '_', at most O2N_OPTION_NAME_MAX - 1 bytes;
   on|off: the default; <label>: what the settings app shows. Patch lines
   "patch = @<name> ..." after it belong to the set and apply only when it is
   on (o2n/patch.h). The game's code changes are per game (the profile); the
   mechanism is not.
   A name "<group>:<value>" makes the set one choice of a group, such as
   render sizes: at most one member is on (none: the game's own code), at
   most one is on by default, and the settings app shows the group as one
   row. */
typedef struct {
    char name[O2N_OPTION_NAME_MAX];
    char label[O2N_OPTION_LABEL_MAX];
    bool default_on;
    /* note = <name> <text>: what the settings app says under the row while
       this choice is on (an option without a size). Empty without one. */
    char note[O2N_OPTION_NOTE_MAX];
} O2nOption;

/* Scene size (game.ini "size_step" and "scene_size" lines): the game's own
   sites take words built from the player's render settings (O2nConfig
   render_w/h, upscaling, dynamic, floor_w/h; o2n_scene_choice):
     size_step = <width>x<height>
     scene_size = <module>+0x<offset> 0x<old word> 0x<new word> <value> [note]
   The picture (the game's window size, its UI and the size its buffers are
   made for) is O2N_OUTPUT_WIDTH x HEIGHT with an upscaler, else the render
   size (always the render size with upscale_always); the scene is drawn at
   the render size and upscaled to the picture.
   <value> is fixed (the new word as written), or handheld.w, handheld.h,
   docked.w, docked.h: the picture's width or height (both modes take the
   same picture). A new word that is a movz gets that size as its 16-bit
   immediate; with a trailing f (handheld.wf, docked.hf, ...) the immediate
   becomes the top half of the size as a float, which must be exact. A new
   word of 0 is a data word (a size table entry): the word becomes the size,
   or its float bits with f. A value can end with -<rank>/<ranks> (rank 0 to
   ranks, ranks 1 to O2N_SCENE_RANK_MAX): it starts at the render size, and
   with dynamic resolution lies rank/ranks of the way down to the floor, in
   whole size steps. Dynamic resolution aims for the fps limit (O2nConfig
   fps_limit): without a limit, or without a floor below the render size,
   every rank is the render size. <value> dyn is the new word as written and
   fps (fpsf) the limit as a movz immediate or data word (as a float);
   floor.lo and floor.hi the low and high 16 bits of the floor over the
   picture as a float (the floor width / the picture width), as the
   immediate of a movz or movk at shift 0 (lo) or 16 (hi). These apply only
   with dynamic resolution, else the game's word stays. live.lo and
   live.hi (data words, always written) are the low and high 32 bits of the
   address of the runtime's live scene size (o2n/livesize.h): 8 bytes, the
   width in the low 32 bits and the height in the high, the render size
   that dynamic resolution moves toward the floor from frame to frame. The
   render sizes below 1280x720 need size_step: each lies a whole number of
   steps below 1280x720, the same number across and down. The old
   "size = ..." lines are refused (size_old_line). */
#define O2N_SCENE_SITE_MAX 128
/* The words boot checks and applies: the profile's patches and its scene
   size words, each up to its own limit. */
#define O2N_PATCH_USE_MAX (O2N_PATCH_MAX + O2N_SCENE_SITE_MAX)
/* The picture the runtime presents in handheld mode (the screen), and also
   when docked with docked_output = 720 (the default). The boot layer's
   framebuffers have this size, and it is the largest render size. */
#define O2N_OUTPUT_WIDTH 1280u
#define O2N_OUTPUT_HEIGHT 720u
/* The picture when docked with docked_output = 1080. */
#define O2N_OUTPUT_DOCKED_WIDTH 1920u
#define O2N_OUTPUT_DOCKED_HEIGHT 1080u
#define O2N_SCENE_RANK_MAX 32
enum {
    O2N_SCENE_FIXED = 0,
    O2N_SCENE_HANDHELD = 1,
    O2N_SCENE_DOCKED = 2,
    O2N_SCENE_DYN = 3, /* the word as written, only with dynamic resolution */
    O2N_SCENE_FPS = 4, /* the fps limit, only with dynamic resolution */
    O2N_SCENE_FLOOR = 5, /* the floor over the render size as a float (half: 0 its
                            low 16 bits, 1 its high), only with dynamic resolution */
    O2N_SCENE_LIVE = 6,  /* the address of the live scene size (half: 0 its low 32
                            bits, 1 its high), a data word, always */
    O2N_SCENE_INTERVAL = 7, /* the least present interval the fps limit asks for
                               (60 / fps_limit rounded up, 1 without a limit),
                               always */
    O2N_SCENE_LIMIT = 8,    /* the fps limit itself (60 without one), always */
};
typedef struct {
    O2nPatch site;    /* new_word: the word, the movz to fill in, or 0: a data word */
    uint8_t mode;     /* O2N_SCENE_* */
    uint8_t height;   /* 0 width, 1 height */
    uint8_t as_float; /* the immediate (or data word) is the size as a float */
    uint8_t rank;     /* steps of ranks toward the floor; 0 of 0: the size */
    uint8_t ranks;
    uint8_t half;     /* O2N_SCENE_FLOOR: 0 the float's low 16 bits, 1 the high;
                         O2N_SCENE_LIVE: 0 the address's low 32 bits, 1 the high */
} O2nSceneSite;
/* The sizes in effect (o2n_scene_choice). */
typedef struct {
    bool on;               /* the game has scene_size sites: they apply */
    uint16_t rw, rh;       /* the render size: where the scene starts */
    uint16_t pw, ph;       /* the picture: O2N_OUTPUT_WIDTH x HEIGHT with an
                              upscaler, else the render size (always the
                              render size with upscale_always) */
    uint16_t fw, fh;       /* the floor with dynamic resolution, else the render size */
    bool upscaler;         /* upscaling names a member of the upscale group */
    uint16_t cap;          /* size steps from the picture down to the render size */
    uint16_t steps;        /* size steps from the picture down to the floor (the
                              cap without dynamic resolution) */
    uint16_t fps;          /* the fps limit (0 off): the frame rate to aim for */
    uint8_t aim;           /* scene_aim (100 without the line) */
    float fps_budget;      /* what fps lines get: fps * 100 / aim */
    bool dyn;              /* dynamic resolution: on, an fps limit and a floor
                              below the render size */
} O2nSceneChoice;
/* The render sizes a game can offer, largest first (o2n_render_sizes). */
#define O2N_RENDER_SIZE_MAX 12
typedef struct {
    uint16_t w, h;
} O2nSize;

enum { O2N_BARRIER_L2_OFF = 0, O2N_BARRIER_L2_ON = 1, O2N_BARRIER_L2_ALTERNATE = 2 };
enum { O2N_BIND_CACHE_OFF = 0, O2N_BIND_CACHE_ON = 1, O2N_BIND_CACHE_ALTERNATE = 2 };
enum {
    O2N_PRESENT_WAIT_SERVICE = 0,
    O2N_PRESENT_WAIT_GAME = 1,
    O2N_PRESENT_WAIT_DISPLAY = 2,
    O2N_PRESENT_WAIT_ALTERNATE = 3,
};
enum { O2N_GS_FOLD_OFF = 0, O2N_GS_FOLD_ON = 1, O2N_GS_FOLD_ALTERNATE = 2 };
enum { O2N_LOCK_SPIN_OFF = 0, O2N_LOCK_SPIN_ON = 1, O2N_LOCK_SPIN_ALTERNATE = 2 };
enum {
    O2N_NVN_ASK_DRIVER = 0,
    O2N_NVN_ASK_REMEMBER = 1,
    O2N_NVN_ASK_SPILL = 2,
    O2N_NVN_ASK_ALTERNATE = 3
};
enum { O2N_TILED_CACHE_OFF = 0, O2N_TILED_CACHE_ON = 1, O2N_TILED_CACHE_ALTERNATE = 2 };
enum { O2N_CLEAR_SKIP_ON = 0, O2N_CLEAR_SKIP_OFF = 1, O2N_CLEAR_SKIP_ALTERNATE = 2 };
enum { O2N_TARGET_BARRIER_ON = 0, O2N_TARGET_BARRIER_OFF = 1, O2N_TARGET_BARRIER_ALTERNATE = 2 };
enum { O2N_SYNC_AHEAD_OFF = 0, O2N_SYNC_AHEAD_ON = 1, O2N_SYNC_AHEAD_ALTERNATE = 2 };
enum { O2N_FRAME_AHEAD_OFF = 0, O2N_FRAME_AHEAD_ON = 1, O2N_FRAME_AHEAD_ALTERNATE = 2 };
enum { O2N_RENDER_COND_ON = 0, O2N_RENDER_COND_OFF = 1, O2N_RENDER_COND_ALTERNATE = 2 };
enum { O2N_CACHED_POOLS_UNCACHED = 0, O2N_CACHED_POOLS_CACHED = 1 };
enum { O2N_DITHER_KEEP = 0, O2N_DITHER_FLAT = 1 };
enum { O2N_TS_NS = 0, O2N_TS_RAW = 1 };

/* A shader swap from game.ini:
     shader_swap = [@<option>] <key> <key> [note]
   Keys are pack keys (o2n/nvn_pack.h), 16 hex digits. While the option is on
   (always without one), the game's shader with the first key is loaded as
   the pack's module with the second key: a replacement written for that
   game, with the same bindings, built into the pack (or the fix pack) under
   its own key. Which shaders and what replaces them are per game (the
   profile); the mechanism is not. */
#define O2N_SHADER_SWAP_MAX 128
typedef struct {
    uint64_t from, to;
    uint8_t option; /* index into option + 1; 0: always */
} O2nShaderSwap;

/* A pixel shader whose own depth output is left out, from game.ini:
     shader_depth_off = [@<option>] <key> [note]
   While the option is on (always without one), the pack's module for the
   game's shader with that key is loaded as if it did not write depth: each
   pixel keeps the depth of its triangle, and the GPU can test depth before
   it runs the shader (it cannot for a shader that writes depth). The module
   is changed where uam builds it differently for such a shader: the program
   header's depth output bit, the ZCULL test mask and the 0x0d8 parameter.
   The shader still computes its depth; the GPU does not read it. Which
   shaders is per game (the profile); the mechanism is not. */
#define O2N_SHADER_DEPTH_OFF_MAX 64
typedef struct {
    uint64_t key;
    uint8_t option; /* index into option + 1; 0: always */
} O2nShaderDepthOff;

typedef struct {
    uint64_t title_id; /* the installed title that boots this folder */
    char name[O2N_NAME_MAX];
    /* Option sets, in file order. A malformed, duplicate or excess option
       line, or a patch naming a set not declared above it, sets
       option_bad_line (1-based); the boot then refuses. */
    O2nOption option[O2N_OPTION_MAX];
    uint32_t option_count;
    uint32_t option_bad_line;
    /* Word patches from the game profile (o2n/patch.h). */
    O2nPatch patch[O2N_PATCH_MAX];
    uint32_t patch_count;
    /* Patch lines that did not parse or did not fit: the boot refuses. */
    uint32_t patch_bad;
    uint32_t patch_bad_line; /* first such line (1-based) */
    /* Code lines (o2n/patch.h): words for the cave. The first line that did
       not parse, did not fit or set a word twice; the boot refuses. */
    O2nCode code;
    uint32_t code_bad_line;
    /* Scene size lines (O2nSceneSite above). A malformed or excess line
       sets scene_bad_line; the boot refuses. */
    O2nSceneSite scene_site[O2N_SCENE_SITE_MAX];
    uint32_t scene_site_count;
    uint16_t scene_step_w, scene_step_h; /* size_step; 0 without the line */
    /* scene_aim = <percent>, 50..100 (0 without the line: 100): the share
       of each frame the game's own resolution controller may fill. Its
       budget (fps lines, scene_gpu_time) is the frame at the fps limit
       times this share, so it steps down before frames run late. A bad or
       second line sets scene_bad_line. */
    uint8_t scene_aim;
    uint32_t scene_bad_line;
    /* The first "size = ..." line (1-based): render sizes are settings now
       (O2nConfig render_w/h), so the boot refuses a game.ini with one. */
    uint32_t size_old_line;
    /* Memory: from the profile's memory, lazy_heap_mib and lazy_chunk_kib.
       An invalid value keeps the default and sets mem_bad_line. */
    O2nMemoryMode memory;
    uint32_t lazy_heap_mib;  /* O2N_LAZY_HEAP_MIB_MIN..MAX */
    uint32_t lazy_chunk_kib; /* a power of two, 4..2048 */
    /* lazy_alias = on | off (default on): the lazy heap as code-memory
       aliases (o2n/heapalias.h). */
    bool lazy_alias;
    /* zram_pools = on | off (default on): RAM compression may take the
       memory of NVN pools where the GPU has no memory block (the CPU's
       memory of the pool only; o2n_nvn_gpu_held). off: every pool's memory
       stays. */
    bool zram_pools;
    /* gpu_map_headroom_mib (0..1024, default 128): memory kept free for the
       game's heap when the runtime maps lazy memory for the GPU; a map that
       would cut into it is refused (what uses it reads the stand-in). */
    uint32_t map_headroom_mib;
    /* gpu_map_quick = off | on (default off): a GPU map of new lazy memory
       at most a quarter of map_headroom_mib that fits above the 4 MiB floor
       is made at once instead of after the service thread's pass and 100 ms
       of waits for the headroom (o2n/gpumap.h). A bad value sets
       mem_bad_line. */
    bool map_quick;
    /* gpu_map_first = off | on (default off): a GPU map of new lazy memory
       that must wait for memory holds the game's own maps of lazy memory
       back until it is made, at most half the time (o2n/gpumap.h). A bad
       value sets mem_bad_line. */
    bool map_first;
    /* zram_hot_backoff = off | on (default off): RAM compression keeps a
       chunk the game brings back again out for longer each time, chunk by
       chunk (o2n/zheat.h), instead of letting every hot chunk go again
       together each ZRAM_HOT_LAPS laps. A bad value sets mem_bad_line. */
    bool zram_hot_backoff;
    /* zram_parallel = on | off (default on): with the heap as aliases, chunks
       RAM compression took are brought back outside the exception entry, on
       several threads at a time (o2n/zram.h O2nZramOut). A bad value sets
       mem_bad_line. */
    bool zram_parallel;
    /* shader_prefetch_mib (0..64, default 0): how much the shader prefetch
       keeps read ahead (nvn_dk.c); 0 is its own 8 MiB in at most 512
       entries. */
    uint32_t shader_prefetch_mib;
    /* reclaim_urgent_below_mib (0..1024, default 0): under this free, a
       reclaim pass no thread waits for runs in the urgent form; 0: only a
       pass for a thread waiting for memory or a failed map does
       (o2n/rpace.h). */
    uint32_t reclaim_urgent_below_mib;
    /* memory_wait_wake = off | on (default off): a game thread whose map
       failed for want of memory is woken as soon as a reclaim gives memory
       back, instead of sleeping 5 ms between tries. A bad value sets
       mem_bad_line. */
    bool memory_wait_wake;
    /* The first line of a key the runtime no longer takes (1-based, 0 if
       none) and which key it is (o2n_config_gone names it and says why):
       the boot refuses it. */
    uint32_t gone_line;
    uint32_t gone_key;
    uint32_t mem_bad_line;   /* first invalid memory line (1-based), 0 if none */
    /* performance_profile = 0x<configuration>: one of o2n_perf_profiles,
       the default of the game's Performance profile row (O2nConfig
       perf_profile); the first of them without the line. Another value
       keeps that and sets perf_profile_bad_line. A handheld_clocks line
       (older desktop apps) is ignored, as every unknown key is. */
    uint32_t perf_profile;
    uint32_t perf_profile_bad_line;
    /* RomFS paths left out of the served image (romfs_hide lines), for files
       the console has no way to use (e.g. movies without a decoder for their
       codec): the game finds them missing and takes its own path for that.
       Relative to the romfs folder, '/'-separated, no leading or trailing
       '/'; a directory leaves out everything under it. An invalid or excess
       line sets romfs_hide_bad_line (1-based); the boot then refuses. */
    char romfs_hide[O2N_ROMFS_HIDE_MAX][O2N_ROMFS_HIDE_LEN];
    uint32_t romfs_hide_count;
    uint32_t romfs_hide_bad_line;
    /* ExeFS modules left out of the load (exefs_hide lines): a subsdk the
       game links but never calls on this console, such as a Vulkan or
       OpenGL driver when the profile turns the game to NVN. Its code takes
       no memory and no place in the module layout; an import only it
       defines stays unbound, and the game stops if it ever calls one. Only
       subsdk0..subsdk9; anything else, a repeat or an excess line sets
       exefs_hide_bad_line (1-based) and the boot refuses. */
    char exefs_hide[O2N_EXEFS_HIDE_MAX][12];
    uint32_t exefs_hide_count;
    uint32_t exefs_hide_bad_line;
    /* The language the game is told it is to use (IApplicationFunctions
       21, GetDesiredLanguage), in place of the console's: a language code
       such as "en-US". Empty: the console's answer. The default of the
       settings' language (O2nConfig language). An invalid value sets
       language_bad_line; the boot then refuses. */
    char language[8];
    uint32_t language_bad_line;
    /* Memory the stall report shows for a waiting thread (o2n/peek.h). An
       invalid or excess line sets stall_dump_bad_line; the boot refuses. */
    O2nPeek stall_dump[O2N_PEEK_MAX];
    uint32_t stall_dump_count;
    uint32_t stall_dump_bad_line;
    /* stall_samples = <s1> <s2>: the seconds after the game's first frame
       at which the stall report samples a game that keeps presenting, in
       place of 60 and 150; 5 <= s1 < s2 <= 3600. 0 0: the defaults. An
       invalid line sets stall_samples_bad_line; the boot refuses. */
    uint32_t stall_sample_s[2];
    uint32_t stall_samples_bad_line;
    /* nvn_discard_pool = <slot>: a diagnostic. In the NVN memory pool with
       that slot (1..7), textures that are not render targets get no GPU
       memory (they are not drawn; storage images included, since games set
       the image flag on loaded textures too), and when memory runs low the
       pool's lazy memory outside GPU blocks is given back, so loading cannot
       run out on that pool. 0: off. An invalid line sets
       nvn_discard_bad_line; the boot refuses. */
    uint32_t nvn_discard_pool;
    uint32_t nvn_discard_bad_line;
    /* gpu_barrier_l2 = off | on | alternate: whether a game barrier that
       invalidates texture or shader caches also flushes and invalidates the
       GPU's L2 cache (O2N_BARRIER_L2_*). off, the default, is what the
       Switch 1 driver does: only barriers that ask for it (bit 0x100) flush
       the L2. deko3d also does it after every queue flush, and the runtime
       flushes after every submit. alternate switches with every frame
       pacing summary (600 frames), to compare the two. An invalid line sets
       barrier_l2_bad_line; the boot refuses. */
    uint32_t barrier_l2;
    uint32_t barrier_l2_bad_line;
    /* gpu_bind_cache = off | on | alternate: whether a draw sends only the
       graphics bindings (uniform and storage buffers, textures, images)
       that changed since its queue last sent them, adjacent slots in one
       call (O2N_BIND_CACHE_*), instead of all of them. alternate switches
       with every frame pacing summary, like gpu_barrier_l2. An invalid line
       sets bind_cache_bad_line; the boot refuses. */
    uint32_t bind_cache;
    uint32_t bind_cache_bad_line;
    /* gpu_gs_fold = off | on | alternate: whether a draw through a
       pass-through geometry shader whose viewport mask and layer come only
       from uniform buffers is sent once for each viewport it goes to, with
       no geometry stage (O2N_GS_FOLD_*, o2n/gsfold.h; the shaders listed in
       the pack's shaders.gsfold). On by default. alternate switches with
       every frame pacing summary, like gpu_barrier_l2. An invalid line sets
       gs_fold_bad_line; the boot refuses. */
    uint32_t gs_fold;
    uint32_t gs_fold_bad_line;
    /* gpu_subtiling = shader | 0xNNNNNNNN: the GPU's
       SET_SUBTILING_PERF_KNOB_A for every pixel shader (o2n/dksh_edit.h),
       how much of its memory one subtile of pixel work may take. 0, shader
       (the default): the value each module has. An invalid line sets
       subtiling_bad_line; the boot refuses. */
    uint32_t subtiling;
    uint32_t subtiling_bad_line;
    /* lock_spin = off | on | alternate: whether the call gate, before the
       kernel's wait for a game lock (svcArbitrateLock), checks the lock word
       for a few microseconds in case its owner frees it (O2N_LOCK_SPIN_*,
       o2n/lockspin.h). Off by default. alternate switches with every frame
       pacing summary, after the gpu_ switches. An invalid line sets
       lock_spin_bad_line; the boot refuses. */
    uint32_t lock_spin;
    uint32_t lock_spin_bad_line;
    /* nvn_command_ask = driver | remember | spill | alternate: what the
       recorder asks a game's command memory callback for (O2N_NVN_ASK_*,
       o2n/nvn_cmd.h). driver (the default): what the Switch 2 driver asks.
       remember: the first ask after the game sets up a command buffer again
       is for what its last round wrote. spill: a command buffer the game
       finalized and set up again goes on in the runtime's own memory
       instead of asking. alternate: spill and driver in turns, switching
       with every frame pacing summary. An invalid line sets
       nvn_command_ask_bad_line; the boot refuses. */
    uint32_t nvn_command_ask;
    uint32_t nvn_command_ask_bad_line;
    /* nvn_command_min = 512 | 1024 | 2048 | 4096 | 8192 | 16384: the
       device's least command memory (COMMAND_BUFFER_MIN_COMMAND_SIZE) and
       the least the recorder asks a game's command memory callback for, in
       bytes (0 when not set: 512, the Switch 2 driver's). A game that sets
       its command buffers up from that size gets larger first blocks and
       calls its callback less. An invalid line sets
       nvn_command_min_bad_line; the boot refuses. */
    uint32_t nvn_command_min;
    uint32_t nvn_command_min_bad_line;
    /* present_pacing = off | on: whether the game thread that presents
       sleeps after each present, so that its next frame begins later and
       its picture reaches the display with less wait (nvn.c present_pace).
       Off by default. An invalid line sets present_pacing_bad_line; the
       boot refuses. */
    bool present_pacing;
    uint32_t present_pacing_bad_line;
    /* gpu_swapchain_images = game | 2 | 3 | 4 (0 game, the default: as many
       screen images as the game's window has textures, 2 or 3; else that
       many): with fewer, a finished picture waits less in line before it is
       shown, and a late frame shows the last picture once more sooner; with
       more, the present waits less often for the display to give an image
       back. A bad value sets swapchain_images_bad_line; the boot refuses. */
    uint32_t swapchain_images;
    uint32_t swapchain_images_bad_line;
    /* gpu_clear_skip = on | off | alternate: whether a clear that repeats
       the last one exactly (same targets, values and masks, a scissor
       inside the earlier one, nothing that writes memory in between, one
       submit) is left out (O2N_CLEAR_SKIP_*, o2n/clearskip.h), and one that
       an earlier submit sent, when nothing wrote the target since. On by
       default. alternate switches with every frame pacing summary, like
       gpu_barrier_l2. An invalid line sets clear_skip_bad_line; the boot
       refuses. */
    uint32_t clear_skip;
    uint32_t clear_skip_bad_line;
    /* gpu_async_submit = on | off: whether the game's submits, queue fences,
       queue waits and presents return once queued, the graphics service
       thread running them in order while the game goes on (on, the default,
       0), or each waits until the service thread has run it (off, 1).
       An invalid line sets
       async_submit_bad_line; the boot refuses. */
    uint32_t async_submit_off;
    uint32_t async_submit_bad_line;
    /* gpu_sync_ahead = off | on | alternate: whether a sync wait the present
       gate's thread makes in a frame that is not shown, for a fence a shown
       frame queued, is answered once the service thread has run that
       fence, before the GPU has passed it (O2N_SYNC_AHEAD_*): the game
       prepares the frame that is not shown while the GPU still draws the
       shown one. Only for a game whose frames that are not shown write
       nothing the GPU still reads. Off by default. alternate switches with every
       frame pacing summary, like gpu_barrier_l2. An invalid line sets
       sync_ahead_bad_line; the boot refuses. */
    uint32_t sync_ahead;
    uint32_t sync_ahead_bad_line;
    /* gpu_frame_ahead = off | on | alternate: whether the game's wait for
       its frame fence (the sync waited on longest, by the thread that
       waits for window textures) is answered once the service thread has
       handed that frame's work to the GPU and the GPU has passed the
       frame before (O2N_FRAME_AHEAD_*): the game builds its next frame
       while the GPU draws this one, never more than one frame ahead. Only
       for a game that keeps the data of two frames apart. Off by default. alternate
       switches with every frame pacing summary. An invalid line sets
       frame_ahead_bad_line; the boot refuses. */
    uint32_t frame_ahead;
    uint32_t frame_ahead_bad_line;
    /* gpu_render_condition = on | off | alternate: whether the game's
       conditional rendering (nvnCommandBufferSetRenderEnableConditional:
       its occlusion tests) reaches the GPU (O2N_RENDER_COND_*). On by
       default. Off draws everything, as when the call was not supported:
       to tell whether a picture fault comes from the condition.
       alternate switches with every frame pacing summary, like
       gpu_barrier_l2. An invalid line sets render_cond_bad_line; the boot
       refuses. */
    uint32_t render_cond;
    uint32_t render_cond_bad_line;
    /* gpu_tiled_cache = off | on | alternate: whether the game's
       nvnCommandBufferSetTiledCacheAction calls reach the GPU's tiled cache
       (binning) (O2N_TILED_CACHE_*). off drops them, as deko3d never turns
       the tiled cache on. alternate switches with every frame pacing summary,
       like gpu_barrier_l2. An invalid line sets tiled_cache_bad_line; the
       boot refuses. */
    uint32_t tiled_cache;
    uint32_t tiled_cache_bad_line;
    /* gpu_cached_pools = uncached | cached: how the GPU memory blocks over
       the game's CPU-cached memory pools map their memory for the CPU
       (O2N_CACHED_POOLS_*). The Switch 2's nvnMemoryPoolFlushMappedRange
       does nothing, so its games write such pools without flushing; the
       Switch 1's GPU does not see the CPU's caches, so uncached (the
       default) maps them uncached for the CPU, as a Switch 1 game's
       CPU-uncached pools are; cached keeps the CPU's caches (the game's
       writes reach the GPU only when they leave the cache). An invalid line
       sets cached_pools_bad_line; the boot refuses. */
    uint32_t cached_pools;
    uint32_t cached_pools_bad_line;
    /* gpu_uncached_pools = uncached | cached: how the GPU maps the game's
       GPU-uncached memory pools (O2N_CACHED_POOLS_*). Uncached (the default)
       maps them past the GPU's L2 cache, as asked; cached maps them through
       it, as the game's other pools are (deko3d flushes and invalidates the
       L2 at each queue flush). An invalid line sets
       uncached_pools_bad_line; the boot refuses. */
    uint32_t uncached_pools;
    uint32_t uncached_pools_bad_line;
    /* gpu_max_anisotropy = [@<option>] 1 | 2 | 4 | 8 | 16: the most
       anisotropic filtering a sampler gets; 0 (no line): what the game asks
       for. A line with an option (declared above) holds only while that
       option is on, in max_aniso_opt (0: none for that option); the lowest
       of those that are on and the plain line wins. An invalid line sets
       max_aniso_bad_line; the boot refuses. */
    uint32_t max_aniso;
    uint32_t max_aniso_bad_line;
    uint8_t max_aniso_opt[O2N_OPTION_MAX];
    /* texture_size = full | 2048 | 1024 | 512: the Texture size setting's
       default for this game (0: full). An invalid line sets
       texture_size_bad_line; the boot refuses. */
    uint32_t texture_size;
    uint32_t texture_size_bad_line;
    /* ram_compression = on | off: the RAM compression setting's default for
       this game (off without the line; an invalid one counts as off and
       sets mem_bad_line). */
    bool ram_compression;
    /* render = <w>x<h> and dynamic_floor = <w>x<h>: the Render resolution
       and Lowest resolution settings' defaults for this game (0 without the
       line: the runtime's, 1280x720 and 640x360). An invalid line sets
       render_bad_line or floor_bad_line; the boot refuses. */
    uint16_t render_w, render_h;
    uint32_t render_bad_line;
    uint16_t floor_w, floor_h;
    uint32_t floor_bad_line;
    /* dynamic = on | off: the Dynamic resolution setting's default for this
       game (on without the line). An invalid line sets dynamic_bad_line;
       the boot refuses. */
    bool dynamic_off;
    uint32_t dynamic_bad_line;
    /* gpu_ordered_dither = keep | flat: whether ordered-dither tables in the
       shaders' own constants (o2n/dither.h) stay, or are flattened so that
       screen-door fades switch at half opacity (O2N_DITHER_*). An invalid
       line sets dither_bad_line; the boot refuses. */
    uint32_t dither;
    uint32_t dither_bad_line;
    /* gpu_timestamps = ns | raw: whether the timestamps in the game's GPU
       counter reports are given to it in nanoseconds (the default), or as
       the Switch 1 GPU writes them, 614.4 a microsecond (O2N_TS_*). An
       invalid line sets timestamps_bad_line; the boot refuses. */
    uint32_t timestamps;
    uint32_t timestamps_bad_line;
    /* gpu_bisect = <key> ... (lines add up, o2n/bisect.h) and gpu_bisect_ms =
       <phase length, 100-60000, default 2000>: a diagnostic that leaves out
       the listed shaders' draws in phases. A bad line sets bisect_bad_line;
       the boot refuses. */
    uint64_t bisect[256];
    uint32_t bisect_n;
    uint32_t bisect_ms;
    uint32_t bisect_bad_line;
    /* gpu_skip = <key> ... (lines add up, at most 64 keys): a diagnostic
       that leaves out every draw and dispatch with a listed shader. A bad
       line sets skip_bad_line; the boot refuses. */
    uint64_t skip[64];
    uint32_t skip_n;
    uint32_t skip_bad_line;
    /* gpu_marks = on | off: a diagnostic GPU timestamp before each draw and
       dispatch, named in GPU fault reports. A bad value sets
       marks_bad_line; the boot refuses. */
    uint32_t marks;
    uint32_t marks_bad_line;
    /* fourth_core = off | on | service (default off, 0; on 1, service 2):
       the 4th CPU core setting's default for this game (O2nConfig
       fourth_core), until the player picks one. What of the game's process
       runs on the console's core 3, beside Horizon's system services, where
       a Switch 1 application has none.
       service: the graphics service thread prefers it (gfx_service.c).
       on: that, and the threads the game pins to its core 3 (gate.c
       fold_core). A bad value sets fourth_core_bad_line; the boot
       refuses. */
    uint32_t fourth_core;
    uint32_t fourth_core_bad_line;
    /* frame_generation = off | quality | performance (O2nFrameGen): the
       line offers frame generation for this game (the settings app's Frame
       generation row, O2nConfig frame_generation) and is its default until
       the player picks one, where its network is in the title or on the
       card (o2n_config_framegen). On, it runs in gpu_present_wait = game's
       pending presents, which the boot turns on for that run. A bad value
       sets frame_generation_bad_line; the boot refuses. */
    uint32_t frame_generation;
    bool frame_generation_offered;
    uint32_t frame_generation_bad_line;
    /* frame_generation_flow = 25 to 100: the generator's flow scale in
       percent, its motion grid against the picture (0: none given, the
       generator's 25). A bad value sets frame_generation_flow_bad_line;
       the boot refuses. */
    uint32_t frame_generation_flow;
    uint32_t frame_generation_flow_bad_line;
    /* frame_generation_target = 60 | 30 | auto: the default of the Frame
       generation target row (O2nConfig frame_generation_target) until the
       player picks one (0: none given, 60). A bad value sets
       frame_generation_target_bad_line; the boot refuses. */
    uint32_t frame_generation_target;
    uint32_t frame_generation_target_bad_line;
    /* frame_generation_ahead = off | on | alternate (default off, 0; on
       1; alternate 2): a present's later made frames are generated right
       after its first picture is presented, in a command list of their
       own, and their stages only copy them (nvn_fg.c o2n_fg_ahead).
       alternate switches it with every frame pacing summary. A bad value sets
       frame_generation_ahead_bad_line; the boot refuses. */
    uint32_t frame_generation_ahead;
    uint32_t frame_generation_ahead_bad_line;
    /* frame_generation_delay = off | on (default off): every shown picture
       is one refresh later (16.7 ms more lag). Slot j of a present of
       interval k shows the frame at j / k: slot 0 the game's frame before,
       copied in a list of its own that waits for nothing, so the first
       made frame that needs the game's new frame is due a refresh or more
       after the refresh that frame would have used (nvn_dk.c present_fg).
       Not at target 30 for an even interval, whose slot 0 shows nothing.
       frame_generation_ahead does nothing with it. A bad value sets
       frame_generation_delay_bad_line; the boot refuses. */
    bool frame_generation_delay;
    uint32_t frame_generation_delay_bad_line;
    /* frame_generation_pace = off | on | alternate (default off, 0; on 1;
       alternate 2): the pictures follow the game's real frame time instead
       of its present interval (o2n/fgpace.h): a game frame that takes
       longer gets more made frames, evenly spaced, not the last picture
       again. Slot 0 shows the game's frame before, as with
       frame_generation_delay; that and frame_generation_ahead do nothing
       with it. alternate switches it with every frame pacing summary. A
       bad value sets frame_generation_pace_bad_line; the boot refuses. */
    uint32_t frame_generation_pace;
    uint32_t frame_generation_pace_bad_line;
    /* frame_generation_ui = off | on | alternate (default off, 0; on 1;
       alternate 2): the game's UI stays still in made frames. After each
       dispatch of a frame_generation_ui_shader the picture (its image 0) is
       copied; where the present's window texture differs from that copy,
       the game drew over it (its UI), and limitlessNX keeps those pixels as
       drawn (its UI masks, nvn_fg.c o2n_fg_ui_clean). alternate switches it
       with every frame pacing summary. A bad value sets
       frame_generation_ui_bad_line; the boot refuses. */
    uint32_t frame_generation_ui;
    uint32_t frame_generation_ui_bad_line;
    /* frame_generation_ui_shader = <key> (at most O2N_FG_UI_SHADERS lines):
       a compute shader, by its key in the shader pack (a shader_swap
       replacement's own key), whose image 0 is the finished scene before
       the game draws its UI over it. A bad or excess line sets
       frame_generation_ui_shader_bad_line; the boot refuses. */
    uint64_t frame_generation_ui_shader[O2N_FG_UI_SHADERS];
    uint32_t frame_generation_ui_shader_count;
    uint32_t frame_generation_ui_shader_bad_line;
    /* frame_generation_ui_draw = <key> (at most O2N_FG_UI_DRAWS lines): a
       pixel shader, by its key, whose draw puts the last layer of the scene
       over the picture before the UI (a screen drawn another way, such as a
       map, or a full-screen layer over it): the bound picture is copied just
       after its draw on a target the copies' size and format, in a frame
       with a copy already only if nothing else was drawn onto that picture
       since. A bad or excess line sets frame_generation_ui_draw_bad_line;
       the boot refuses. */
    uint64_t frame_generation_ui_draw[O2N_FG_UI_DRAWS];
    uint32_t frame_generation_ui_draw_count;
    uint32_t frame_generation_ui_draw_bad_line;
    /* picture_pack = on | off (default off): the files of pictures.pack
       (o2n/romfs.h) in place of the RomFS's own. A bad value sets
       picture_pack_bad_line; the boot refuses. */
    uint32_t picture_pack;
    uint32_t picture_pack_bad_line;
    /* gpu_readback = on | off (default off): with diagnostics, the pass
       readback and the periodic diagnostic frames. A bad value sets
       readback_bad_line; the boot refuses. */
    uint32_t readback;
    uint32_t readback_bad_line;
    /* gpu_copy_check = on | off (default off): each buffer-to-texture
       copy's source is checked from the game's record to the GPU's read. A
       bad value sets copy_check_bad_line; the boot refuses. */
    uint32_t copy_check;
    uint32_t copy_check_bad_line;
    /* gpu_frame_wait = off | count | on (0, 1, 2; default off): whether a
       present returns to the game only once the GPU has finished the work
       before the game's previous present (count: only counted). A bad value
       sets frame_wait_bad_line; the boot refuses. */
    uint32_t frame_wait;
    uint32_t frame_wait_bad_line;
    /* gpu_block_reuse = on | off (default off): the GPU memory blocks of a
       finalized pool are kept, and a pool made again over the same memory
       gets them back (o2n/blockkeep.h). A bad value sets
       block_reuse_bad_line; the boot refuses. */
    uint32_t block_reuse;
    uint32_t block_reuse_bad_line;
    /* gpu_passthrough_test = on | off (default off): the boot GPU bench
       runs and tests a hardware pass-through geometry shader. A bad value
       sets passthrough_test_bad_line; the boot refuses. */
    uint32_t passthrough_test;
    uint32_t passthrough_test_bad_line;
    /* zalias_probe = on | off (default off): after lazy memory is set up,
       the boot tests code-memory aliases of heap chunks (o2n/zalias_probe.h).
       A bad value sets zalias_probe_bad_line; the boot refuses. */
    uint32_t zalias_probe;
    uint32_t zalias_probe_bad_line;
    /* gpu_present_wait = service | game | display | alternate (default
       service; O2N_PRESENT_WAIT_*): who waits for the display. service: the
       graphics service thread waits for a swapchain image at each present,
       and the work queued after it waits with it; the game's window
       textures are free at once. game: a present without a free image waits
       while later work runs, and the game waits for its window texture
       (nvnWindowAcquireTexture's sync), as on the console. display: as
       game, and that wait lasts until the GPU has finished the frame of
       the game's last present and the display has let go of the image it
       goes into, so the GPU never waits for the display behind the next
       frame's work. alternate switches between game and display at each
       frame pacing summary. A bad value sets present_wait_bad_line; the
       boot refuses. */
    uint32_t present_wait;
    uint32_t present_wait_bad_line;
    /* gpu_serialize = off | lists | calls | queues | kick | own (a
       diagnostic): 1 the graphics service thread waits for the GPU after
       each list it sends; 2 before each queued call that is not a submit,
       fence, wait or present, when work went out since the last wait; 3
       before each list, for the other queues' lists only; 4 as 3, but an
       idle queue only gets the fence, not the wait; 5 before each list, for
       the queue's own earlier work only. A bad value sets
       serialize_bad_line; the boot refuses. */
    uint32_t serialize;
    uint32_t serialize_bad_line;
    /* gpu_zcull = all | main | off (a diagnostic): which of the game's
       queues get a zcull context (0 all, as deko3d makes them; 1 the first
       queue only; 2 none). Zcull only skips work a depth test would drop.
       A bad value sets zcull_bad_line; the boot refuses. */
    uint32_t zcull;
    uint32_t zcull_bad_line;
    /* gpu_target_barrier = on | off | alternate (O2N_TARGET_BARRIER_*; on,
       the default, is 0): a barrier where the game drew and then binds other
       render targets with no barrier between (nvn_dk.c OP_RENDER_TARGETS).
       alternate switches it at every frame pacing summary. A bad value sets
       target_barrier_bad_line; the boot refuses. */
    uint32_t target_barrier;
    uint32_t target_barrier_bad_line;
    /* gpu_l2_wait = off | barriers | lists: bit 1 SetReference before each
       L2 cache flush inside a list, as the Switch 1 driver sends it at a
       game barrier (deko3d sends the flush alone); bit 2 also at the end of
       each list and before a lone fence, ahead of deko3d's L2 flush after
       every queue flush. A bad value sets l2_wait_bad_line; the boot
       refuses. */
    uint32_t l2_wait;
    uint32_t l2_wait_bad_line;
    /* gpu_list_split = on | off (a diagnostic, default on): 1 off, each game
       submit goes to the GPU as one list (the runtime still splits one past
       half its command ring). A bad value sets list_split_bad_line; the
       boot refuses. */
    uint32_t list_split_off;
    uint32_t list_split_bad_line;
    /* gpu_kick_split = on | off (default off): 1 on, the GPU driver gets a
       queue's command entries in parts of 512 (nvn_dk.c KICK_ENTRIES), not
       as libnx gathers them (up to 2040 at a time). A bad value sets
       kick_split_bad_line; the boot refuses. */
    uint32_t kick_split_on;
    uint32_t kick_split_bad_line;
    /* gpu_dry_fence = on | off (default on): 1 off, an early list goes
       sooner only on the list's progress report, not on its fence (nvn_dk.c
       ring_dry). */
    uint32_t dry_fence_off;
    uint32_t dry_fence_bad_line;
    /* gpu_replay_rare = on | off (default on): 1 off, every replayed record
       runs the checks of the rare flags, not only when one is set (nvn_dk.c
       replay_rec). */
    uint32_t replay_rare_off;
    uint32_t replay_rare_bad_line;
    /* game_log = <module>+0x<offset> 0x<first word> [note]: the game's own
       debug print (o2n/gamelog.h). An invalid or excess line sets
       game_log_bad_line; the boot refuses. */
    O2nPatch game_log[O2N_GAME_LOG_MAX];
    uint32_t game_log_count;
    uint32_t game_log_bad_line;
    /* probe = <module>+0x<offset> 0x<word there> [note] and probe_if =
       <module>+0x<offset> <test>: probes and their tests (o2n/gamelog.h).
       An invalid or excess line sets probe_bad_line / probe_if_bad_line;
       the boot refuses. */
    O2nPatch probe[O2N_PROBE_SLOTS]; /* the boot appends the present gate */
    uint32_t probe_count;
    uint32_t probe_bad_line;
    /* present_gate = <module>+0x<offset> 0x<word there> w<n> [max<k>] [note]:
       the instruction that stores the game's decision whether this frame is
       shown, from register w<n>, w0..w15 (o2n/pgate.h). The runtime sets that
       register just before it runs. max<k>: the most frames a shown one may
       end (the game's skip mode), 1 to O2N_PGATE_KMAX; 0 when not given. An
       invalid or second line sets present_gate_bad_line; the boot refuses. */
    O2nPatch present_gate;
    uint8_t present_gate_reg, present_gate_kmax;
    bool has_present_gate;
    uint32_t present_gate_bad_line;
    /* present_gate_keep = <key> ... (lines add up, at most
       O2N_PGATE_KEEP_MAX keys, o2n/pgate.h): the shaders frames not shown
       run. With any, those frames run only the dispatches of these compute
       shaders, the draws whose vertex or fragment shader is one of them
       (without their passes' clears), copies, synchronisation and state. A
       bad line, or keys without a present_gate line, sets
       present_gate_keep_bad_line; the boot refuses. */
    uint64_t present_gate_keep[O2N_PGATE_KEEP_MAX];
    uint32_t present_gate_keep_n;
    uint32_t present_gate_keep_bad_line;
    /* frame_steps = <module>+0x<offset> 0x<word there> x<n> [max<k>] [note]:
       an instruction that runs once at the start of each frame in which the
       profile's code runs the game's step several times (o2n/pgate.h). Just
       before it runs, the runtime sets x<n> (x0..x15) to the steps of this
       frame, or to 0 for a frame the present gate began as not shown. With
       bits 32 and up of x<n> set, the profile's code asks something else
       there (O2N_STEPS_ASK_NOW, O2N_STEPS_ASK_ONE).
       max<k>: the most steps, 1 to O2N_PGATE_KMAX; 0 when not given. An
       invalid or second line sets frame_steps_bad_line; the boot refuses. */
    O2nPatch frame_steps;
    uint8_t frame_steps_reg, frame_steps_kmax;
    bool has_frame_steps;
    uint32_t frame_steps_bad_line;
    /* scene_gpu_time = <module>+0x<offset> 0x<word there> x<n>
       [over <p>/<n> under <p>/<n> hold <p>] [note]: an instruction of the
       game's dynamic-resolution controller that reads a frame's GPU time in
       nanoseconds from x<n> (x0..x15), for a budget of one 60 Hz refresh.
       With dynamic resolution the runtime puts there the GPU time of the
       last shown frame on that budget (scaled from the fps limit's), just
       before it runs (o2n/gfx.h o2n_nvn_scene_gpu_time). The hold describes
       the controller: it acts after <n> frames in a row over <p> percent of
       a refresh (one decimal), or <n> under <p>; hold <p> lies between, in
       its dead band. The three come together or not at all. An invalid or
       second line sets scene_gpu_time_bad_line; the boot refuses. */
    O2nPatch scene_gpu_time;
    uint8_t scene_gpu_time_reg;
    bool has_scene_gpu_time;
    uint32_t scene_gpu_time_bad_line;
    uint16_t scene_gpu_over, scene_gpu_under, scene_gpu_hold; /* per mille; 0: no hold */
    uint8_t scene_gpu_over_n, scene_gpu_under_n;
    O2nPeekCond probe_if[O2N_PROBE_MAX];
    uint32_t probe_if_count;
    uint32_t probe_if_bad_line;
    /* probe_values = <module>+0x<offset> <register><steps>: the probe there
       logs each value it sees once (o2n/gamelog.h). An invalid or excess
       line sets probe_values_bad_line; the boot refuses. */
    O2nPeek probe_values[O2N_PROBE_MAX];
    uint32_t probe_values_count;
    uint32_t probe_values_bad_line;
    /* shader_swap = [@<option>] <key> <key> [note]: the game's shader with
       the first key is loaded as the pack's module with the second key
       (O2nShaderSwap). An invalid or excess line, or an option not declared
       above it, sets shader_swap_bad_line; the boot refuses. */
    O2nShaderSwap shader_swap[O2N_SHADER_SWAP_MAX];
    uint32_t shader_swap_count;
    uint32_t shader_swap_bad_line;
    /* shader_depth_off = [@<option>] <key> [note]: the pixel shader with
       that key is loaded without its depth output (O2nShaderDepthOff). An
       invalid or excess line, a key named twice, or an option not declared
       above it, sets shader_depth_off_bad_line; the boot refuses. */
    O2nShaderDepthOff shader_depth_off[O2N_SHADER_DEPTH_OFF_MAX];
    uint32_t shader_depth_off_count;
    uint32_t shader_depth_off_bad_line;
    /* upscale = <group> [<value>]: the option group of the game's
       upscalers. The player's upscaling setting picks a member; with none,
       the member "<group>:<value>" (upscale_plain, a simple stretch) is on,
       for the scene below the picture under dynamic resolution, or no
       member without a value. Empty without the line. A bad line sets
       option_bad_line. */
    char upscale_group[O2N_OPTION_NAME_MAX];
    char upscale_plain[O2N_OPTION_NAME_MAX];
    /* scene_upscale = on: the game stretches its scene to the picture in a
       pass of its own, and the members of the upscale group named after a
       runtime upscaler ("<group>:sharp", "<group>:fsr1", o2n/upscale.h)
       run that upscaler there instead (nvn_dk.c scene_stretch). A bad line
       sets option_bad_line. */
    bool scene_upscale;
    /* scene_upscale = window: as on, and the game's own filtered copy of its
       picture into its window (nvn_dk.c window_stretch) is taken too, by
       the upscaler and by scene_fxaa. */
    bool window_copy;
    /* upscale_always = on: the game draws its scene below the picture and
       upscales it at every render size, the full one too. The picture is
       the render size whatever the upscaling choice (o2n_scene_choice): the
       choice picks how the game upscales, the runtime stretches the
       picture. A bad line sets option_bad_line. */
    bool upscale_always;
    /* scene_fxaa = [@<option>] on: the runtime's FXAA runs on the scene
       before its upscale, in the DLSS stand-in (on the network's input
       before its copy or upscale, nvn_dk.c dlss_upscale) and in place of
       the game's stretch of a lowered scene (nvn_dk.c scene_stretch; the
       runtime's bilinear pass when no upscaler is chosen); always, or with
       an option only while it is on (scene_fxaa_opt, the option's index +
       1). Once; a bad line, or an option not declared above it, sets
       scene_fxaa_bad_line; the boot refuses. */
    bool scene_fxaa;
    uint32_t scene_fxaa_opt;
    uint32_t scene_fxaa_bad_line;
    /* caller_priority = current | own (own): the priority a game thread
       gets back after a wait for the graphics service thread, during which
       it runs a step higher (gfx.c boost_caller). own: the one the game gave
       it, and a low thread waits one step above the game's main thread.
       current: the one it ran at when the wait began, also when that was
       another thread's (priority inheritance), which then stays for good.
       An invalid line sets caller_prio_bad_line; the boot refuses. */
    uint32_t caller_prio_own;
    uint32_t caller_prio_bad_line;
    /* spin_sleep = on | off (on): whether a game thread that only waits for
       a compare-and-swap to work sleeps between its tries (o2n/spinsleep.h).
       An invalid line sets spin_sleep_bad_line; the boot refuses. */
    uint32_t spin_sleep;
    uint32_t spin_sleep_bad_line;
    /* heap_free: what the game's heaps free is given back (o2n/heapfree.h)
       through the function of the game's heap library that puts a block on a
       heap's list of free blocks. Without a line the runtime looks for that
       function; <module>+0x<offset> 0x<first word> [note] names it instead;
       off: neither, and nothing the game frees in large blocks goes back
       (o2n/freedrop.h). An invalid or second line, or one in a module the
       game loads while it runs, sets heap_free_bad_line; the boot refuses. */
    O2nPatch heap_free;
    bool has_heap_free;
    bool heap_free_off;
    uint32_t heap_free_bad_line;
} O2nGameInfo;

/* False if the file is missing or has no valid title_id. */
bool o2n_game_info_load(O2nGameInfo *gi, const char *path);
/* Whether option k (0-based index into gi->option) is on: the player's
   choice in cfg if there is one (*chosen = true), else the default. For a
   member of a group, a choice for any member decides: the first member
   chosen on is on, the others are off. A choice of a member the game no
   longer has decides nothing (o2n_option_choice_gone): the default holds.
   A member of the upscale group
   follows cfg's upscaling instead (o2n_upscaling_member; with none, the
   plain member), and *chosen says whether upscaling is set. */
bool o2n_option_on(const O2nGameInfo *gi, const O2nConfig *cfg, uint32_t k, bool *chosen);
/* The player chose a member of name's group that gi no longer declares: the
   choices saved with it for the group's other members count no more. */
bool o2n_option_choice_gone(const O2nGameInfo *gi, const O2nConfig *cfg, const char *name);
/* The length of name's group ("res" in "res:720"), 0 if it has none. */
size_t o2n_option_group_len(const char *name);
/* True if a and b are members of the same group. */
bool o2n_option_same_group(const char *a, const char *b);
/* The render sizes gi offers, largest first, written to out (cap entries):
   1280x720 and the 16:9 sizes 1152x648, 1024x576, 960x540, 864x486,
   768x432, 704x396, 640x360, 576x324, 512x288, 448x252 and 416x234 that lie
   a whole number of size_step steps below 1280x720, the same number across
   and down. Only 1280x720 without size_step. Returns the count. */
uint32_t o2n_render_sizes(const O2nGameInfo *gi, O2nSize *out, uint32_t cap);
/* The index in that list of the largest size not above w x h on either
   side, or the smallest size when all are above. */
uint32_t o2n_render_size_index(const O2nGameInfo *gi, uint32_t w, uint32_t h);
/* The option index of the upscale group member cfg's upscaling names, or
   -1 for none (no upscaling, an empty one, or a value gi does not declare
   in its upscale group). */
int o2n_upscaling_member(const O2nGameInfo *gi, const O2nConfig *cfg);
/* The runtime's present upscaler cfg's upscaling names (o2n/upscale.h
   O2N_UP_*) for a game without an upscale group of its own; O2N_UP_NONE
   for a game with one (it upscales itself) or no cfg. */
uint32_t o2n_present_upscale(const O2nGameInfo *gi, const O2nConfig *cfg);
/* The runtime upscaler (o2n/upscale.h O2N_UP_*) that replaces the game's
   own stretch of its scene: the upscale group member cfg's upscaling names,
   when its value names one and gi has scene_upscale; else O2N_UP_NONE. */
uint32_t o2n_scene_upscale(const O2nGameInfo *gi, const O2nConfig *cfg);
/* Whether the runtime's FXAA runs before the scene's upscale (scene_fxaa):
   its line without an option, or with its option on in cfg. */
bool o2n_scene_fxaa(const O2nGameInfo *gi, const O2nConfig *cfg);
/* Whether gi can change the scene size while the game runs: a dyn site
   (the game's own controller), a ranked size, a scene_gpu_time hook (the
   game's controller fed the GPU time) or a live site (the runtime's own
   controller). Without one, dynamic resolution has nothing to work with. */
bool o2n_scene_dynamic(const O2nGameInfo *gi);
/* Whether gi reads the live scene size (a live.lo or live.hi site). */
bool o2n_scene_live(const O2nGameInfo *gi);
/* True when a scene_size site takes the least present interval (interval):
   the game steps its own frame rate, which the fps limit sets in whole
   refreshes. */
bool o2n_scene_interval(const O2nGameInfo *gi);
/* Whether the profile reads the fps limit itself (scene_size limit): the game
   can run at any limit, not only at 60 over a whole number. */
bool o2n_scene_limit(const O2nGameInfo *gi);
/* The address live.lo and live.hi sites get (boot: the runtime's live
   scene size, o2n/gfx.h; 0 until set, as in the host tools). */
void o2n_scene_set_live_addr(uint64_t addr);
/* The sizes in effect (O2nSceneSite above) for cfg (NULL: the defaults):
   the render size (snapped to the list above), the picture, the cap, and
   with dynamic resolution (on, an fps limit, a floor below the render
   size, o2n_scene_dynamic) the floor and its steps. False (choice->on
   false) when gi has no scene_size sites. */
bool o2n_scene_choice(const O2nGameInfo *gi, const O2nConfig *cfg, O2nSceneChoice *choice);
/* The defaults a game's profile gives, for what cfg does not set: the
   upscaling is the upscale group's member that is on by default
   ("option = up:fsr1 on ..."), else none. Boot and the settings app call
   it after loading both files. */
void o2n_config_game_defaults(O2nConfig *cfg, const O2nGameInfo *gi);
/* The frame_generation in effect after o2n_config_game_defaults: the
   player's choice, else the profile's when network (the title holds frame
   generation's network, or the card does), else off. The network is
   optional: a game without it starts with frame generation off. */
uint32_t o2n_config_framegen(const O2nConfig *cfg, bool network);
/* Reset all settings: deletes the settings file at path (a game without one
   starts with the defaults, as after a fresh install, and follows its
   profile's defaults when they change), then sets cfg to what loading would
   give now: the defaults, and gi's (NULL: none) on top. False, and cfg left
   as it was, when the file is there and cannot be deleted. */
bool o2n_config_reset(O2nConfig *cfg, const O2nGameInfo *gi, const char *path);

/* The name of the removed profile key gone_key (O2nGameInfo), and in *why
   what replaced it. */
const char *o2n_config_gone(uint32_t key, const char **why);
/* The choice above and the patches for the scene_size sites, written to out
   (cap entries). Returns the number of patches, or -1 with err set when a
   size does not fit its site (a float that one movz cannot load) or out is
   full. */
int o2n_scene_patches(const O2nGameInfo *gi, const O2nConfig *cfg, O2nSceneChoice *choice,
                      O2nPatch *out, uint32_t cap, char *err, size_t errsz);
/* The words boot checks and applies, written to out (cap entries, at least
   O2N_PATCH_USE_MAX): the profile's patches whose option is on (or that
   have none), then the scene size words (choice as above; their number in
   *scene_words). Returns the number of words, or -1 with err set when a
   scene word fails or one word is patched twice (both would pass the check
   of the old word, and the last would win). */
int o2n_patch_plan(const O2nGameInfo *gi, const O2nConfig *cfg, O2nSceneChoice *choice,
                   O2nPatch *out, uint32_t cap, uint32_t *scene_words, char *err, size_t errsz);

const char *o2n_trace_name(O2nTraceMode m);
const char *o2n_stop_name(O2nBootStop s);
const char *o2n_level_name(int level);
