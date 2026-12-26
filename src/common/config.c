#include "o2n/config.h"
#include "o2n/pgate.h"
#include "o2n/upscale.h"
#include "o2n/bisect.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "o2n/log.h"
#include "o2n/util.h"

_Static_assert(sizeof(((O2nGameInfo *)0)->bisect) / sizeof(uint64_t) == O2N_BISECT_MAX,
               "gpu_bisect list size");

static const char *const k_trace[] = {"off", "first", "all"};
static const char *const k_stop[] = {"selftest", "map", "run"};
static const char *const k_level[] = {"error", "info", "debug", "trace"};
static const char *const k_onoff[] = {"off", "on"};
/* fourth_core, in both files: 0 off, 1 on, 2 service. */
static const char *const k_fourth_core[] = {"off", "on", "service"};
/* frame_generation, in both files, by O2nFrameGen. */
static const char *const k_frame_gen[] = {"off", "quality", "performance"};
/* console_mode, by O2nConsoleMode. */
static const char *const k_console[] = {"auto", "handheld", "docked"};

/* CPU, GPU and memory MHz by switchbrew's PerformanceConfiguration table.
   0x92220007 is the default: the retail maximum's CPU and GPU (0x92220008:
   1020 and 460.8 MHz) with memory at 1600 instead of 1331.2 MHz. 0x92220008
   is the retail maximum itself. */
const O2nPerfProfile o2n_perf_profiles[O2N_PERF_PROFILE_COUNT] = {
    {0x92220007u, "Cpu1020MhzGpu460MhzEmc1600Mhz"},
    {0x92220008u, "Cpu1020MhzGpu460MhzEmc1331Mhz"},
    {0x00020004u, "Cpu1020MhzGpu384MhzEmc1331Mhz"},
    {0x00010000u, "Cpu1020MhzGpu384Mhz"},
};

int o2n_perf_profile_index(uint32_t id)
{
    for (int i = 0; i < O2N_PERF_PROFILE_COUNT; i++) {
        if (o2n_perf_profiles[i].id == id) {
            return i;
        }
    }
    return -1;
}

const char *o2n_trace_name(O2nTraceMode m)
{
    return (unsigned)m < 3 ? k_trace[m] : "?";
}

const char *o2n_stop_name(O2nBootStop s)
{
    return (unsigned)s < 3 ? k_stop[s] : "?";
}

const char *o2n_level_name(int level)
{
    return (unsigned)level < 4 ? k_level[level] : level == O2N_LOG_OFF ? "off" : "?";
}

void o2n_config_defaults(O2nConfig *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    /* Set up for playing with a log for reports: the normal log and the
       first calls of each system and service call, no overlay, 30 fps with
       dynamic resolution down to 640x360, the game told handheld mode also
       in a docked console. The upscaler and the performance profile come
       from the game's profile (o2n_config_game_defaults). */
    cfg->sf_width = 1;
    cfg->sf_drs = 2;
    cfg->sf_fsr = 1;
    cfg->sf_fg = 1;
    cfg->sf_shadow = 0;
    cfg->version = O2N_CONFIG_VERSION;
    cfg->log_level = O2N_LOG_INFO;
    cfg->console_mode = O2N_CONSOLE_HANDHELD;
    cfg->perf_profile = o2n_perf_profiles[0].id;
    cfg->docked_output = 720;
    cfg->render_w = O2N_OUTPUT_WIDTH;
    cfg->render_h = O2N_OUTPUT_HEIGHT;
    cfg->dynamic = true;
    cfg->floor_w = 640;
    cfg->floor_h = 360;
    cfg->fps_limit = 30;
    cfg->frame_generation_target = 60;
    cfg->svc_trace = O2N_TRACE_FIRST;
    cfg->ipc_trace = O2N_TRACE_FIRST;
    cfg->boot_stop = O2N_STOP_RUN;
    cfg->retry_stop = O2N_RETRY_STOP_DEFAULT;
    cfg->overlay = false;
    cfg->start_screen = true;
    cfg->video_capture = false;
}

const uint32_t o2n_texture_sizes[O2N_TEXTURE_SIZE_COUNT] = {2048, 1024, 512, 256, 128};

/* "full" (0) or one of o2n_texture_sizes; false otherwise. */
static bool parse_texture_size(const char *v, uint32_t *out)
{
    if (strcmp(v, "full") == 0) {
        *out = 0;
        return true;
    }
    for (uint32_t i = 0; i < O2N_TEXTURE_SIZE_COUNT; i++) {
        char t[8];
        o2n_snprintf(t, sizeof(t), "%u", o2n_texture_sizes[i]);
        if (strcmp(v, t) == 0) {
            *out = o2n_texture_sizes[i];
            return true;
        }
    }
    return false;
}

/* Profile keys the runtime no longer takes, and what replaced them (all
   gone profile keys: scripts/o2n_profile.py GONE_KEYS). */
static const struct {
    const char *key, *why;
} k_gone[] = {
    {"reclaim_own", "the runtime gives back what the game maps itself on its own now"},
    {"gpu_compute_order", "the runtime no longer adds those barriers"},
};

static int gone_index(const char *key)
{
    for (size_t i = 0; i < sizeof(k_gone) / sizeof(k_gone[0]); i++) {
        if (strcmp(key, k_gone[i].key) == 0) {
            return (int)i;
        }
    }
    return -1;
}

const char *o2n_config_gone(uint32_t key, const char **why)
{
    if (key >= sizeof(k_gone) / sizeof(k_gone[0])) {
        key = 0;
    }
    if (why) {
        *why = k_gone[key].why;
    }
    return k_gone[key].key;
}

bool o2n_config_reset(O2nConfig *cfg, const O2nGameInfo *gi, const char *path)
{
    if (remove(path) != 0) {
        FILE *f = fopen(path, "r");
        if (f) {
            fclose(f);
            return false; /* there, and not deleted */
        }
    }
    o2n_config_defaults(cfg);
    if (gi) {
        o2n_config_game_defaults(cfg, gi);
    }
    return true;
}

uint32_t o2n_config_framegen(const O2nConfig *cfg, bool network)
{
    return cfg->frame_generation_set || network ? cfg->frame_generation : (uint32_t)O2N_FG_OFF;
}

void o2n_config_game_defaults(O2nConfig *cfg, const O2nGameInfo *gi)
{
    if (!cfg->texture_size_set) {
        cfg->texture_size_set = true;
        cfg->texture_size = gi->texture_size;
    }
    if (!cfg->ram_compression_set) {
        cfg->ram_compression_set = true;
        cfg->ram_compression = gi->ram_compression;
    }
    if (!cfg->fourth_core_set) {
        cfg->fourth_core_set = true;
        cfg->fourth_core = gi->fourth_core;
    }
    /* frame_generation_set stays: it counts only where the network is
       (o2n_config_framegen), and is not saved as the player's choice. */
    if (!cfg->frame_generation_set) {
        cfg->frame_generation = gi->frame_generation;
    }
    if (!cfg->frame_generation_target_set) {
        cfg->frame_generation_target_set = true;
        if (gi->frame_generation_target == 30 || gi->frame_generation_target == 60 ||
            gi->frame_generation_target == O2N_FG_TARGET_AUTO) {
            cfg->frame_generation_target = gi->frame_generation_target;
        }
    }
    if (!cfg->perf_profile_set) {
        cfg->perf_profile_set = true;
        /* A zeroed O2nGameInfo (no game.ini read) has no valid one. */
        cfg->perf_profile = o2n_perf_profile_index(gi->perf_profile) >= 0
                                ? gi->perf_profile
                                : o2n_perf_profiles[0].id;
    }
    if (!cfg->render_set) {
        cfg->render_set = true;
        if (gi->render_w) {
            cfg->render_w = gi->render_w;
            cfg->render_h = gi->render_h;
        }
    }
    if (!cfg->dynamic_set) {
        cfg->dynamic_set = true;
        cfg->dynamic = !gi->dynamic_off;
    }
    if (!cfg->floor_set) {
        cfg->floor_set = true;
        if (gi->floor_w) {
            cfg->floor_w = gi->floor_w;
            cfg->floor_h = gi->floor_h;
        }
    }
    if (!cfg->language_set) {
        cfg->language_set = true;
        o2n_strlcpy(cfg->language, gi->language, sizeof(cfg->language));
    }
    if (cfg->upscaling_set) {
        return;
    }
    cfg->upscaling_set = true;
    for (uint32_t k = 0; gi->upscale_group[0] && k < gi->option_count; k++) {
        const char *name = gi->option[k].name;
        size_t g = o2n_option_group_len(name);
        if (gi->option[k].default_on && name[g] == ':' &&
            strlen(gi->upscale_group) == g && strncmp(name, gi->upscale_group, g) == 0) {
            o2n_strlcpy(cfg->upscaling, name + g + 1, sizeof(cfg->upscaling));
            return;
        }
    }
}

/* Decimal or 0x hex; the whole string must be a number. */
static bool parse_u64(const char *v, uint64_t *out)
{
    if (!*v || *v == '-') {
        return false;
    }
    char *end = NULL;
    unsigned long long x = strtoull(v, &end, 0);
    if (!end || *end) {
        return false;
    }
    *out = x;
    return true;
}

static int lookup(const char *v, const char *const *names, int count)
{
    for (int i = 0; i < count; i++) {
        if (strcmp(v, names[i]) == 0) {
            return i;
        }
    }
    return -1;
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = 0;
    }
    return s;
}

/* A language code as the system writes them ("en-US", "ja", "zh-Hans"):
   letters, digits and '-', starting with a letter, at most 7 bytes. */
static bool language_valid(const char *v)
{
    size_t n = strlen(v);
    if (n == 0 || n > 7 || !((v[0] >= 'a' && v[0] <= 'z') || (v[0] >= 'A' && v[0] <= 'Z'))) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = v[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '-')) {
            return false;
        }
    }
    return true;
}

/* An option name: letters, digits and '_', 1..O2N_OPTION_NAME_MAX - 1 bytes. */
static bool option_name_valid(const char *v, size_t n)
{
    if (n == 0 || n >= O2N_OPTION_NAME_MAX) {
        return false;
    }
    uint32_t colons = 0;
    for (size_t i = 0; i < n; i++) {
        char c = v[i];
        if (c == ':' && i > 0 && i + 1 < n && ++colons == 1) {
            continue; /* <group>:<value> */
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_')) {
            return false;
        }
    }
    return true;
}

size_t o2n_option_group_len(const char *name)
{
    const char *colon = strchr(name, ':');
    return colon ? (size_t)(colon - name) : 0;
}

bool o2n_option_same_group(const char *a, const char *b)
{
    size_t n = o2n_option_group_len(a);
    return n && n == o2n_option_group_len(b) && strncmp(a, b, n) == 0;
}

/* The length of the first word of v (up to a space, a tab or the end). */
static size_t word_len(const char *v)
{
    size_t n = 0;
    while (v[n] && v[n] != ' ' && v[n] != '\t') {
        n++;
    }
    return n;
}

/* A pack key: exactly 16 hex digits at v, ended by a space, a tab or the
   end; *end after it. */
static bool parse_key16(const char *v, uint64_t *key, const char **end)
{
    uint64_t k = 0;
    size_t i = 0;
    for (; v[i] && v[i] != ' ' && v[i] != '\t'; i++) {
        char c = v[i];
        int d = c >= '0' && c <= '9'   ? c - '0'
                : c >= 'a' && c <= 'f' ? c - 'a' + 10
                : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                       : -1;
        if (d < 0 || i >= 16) {
            return false;
        }
        k = k << 4 | (uint64_t)d;
    }
    if (i != 16) {
        return false;
    }
    *key = k;
    *end = v + i;
    return true;
}

/* An "@<option> " prefix at *v: false when it names no option declared
   above; else true, with *opt the option's index + 1 (0 without a prefix)
   and *v past the prefix and its blanks. */
static bool parse_option_prefix(const O2nGameInfo *gi, const char **v, uint8_t *opt)
{
    *opt = 0;
    if (**v != '@') {
        return true;
    }
    size_t n = word_len(*v + 1);
    uint32_t k = 0;
    for (uint32_t i = 0; i < gi->option_count; i++) {
        if (strlen(gi->option[i].name) == n && strncmp(gi->option[i].name, *v + 1, n) == 0) {
            k = i + 1;
        }
    }
    if (!k) {
        return false;
    }
    *opt = (uint8_t)k;
    *v += 1 + n;
    while (**v == ' ' || **v == '\t') {
        (*v)++;
    }
    return true;
}

/* "shader_swap = [@<option>] <key> <key> [note]" after the key: true when
   it parses, with the option (index + 1, 0 without one) declared above. */
static bool parse_shader_swap(const O2nGameInfo *gi, const char *v, O2nShaderSwap *sw)
{
    if (!parse_option_prefix(gi, &v, &sw->option)) {
        return false;
    }
    const char *e;
    if (!parse_key16(v, &sw->from, &e) || (*e != ' ' && *e != '\t')) {
        return false;
    }
    while (*e == ' ' || *e == '\t') {
        e++;
    }
    if (!parse_key16(e, &sw->to, &e) || sw->to == sw->from) {
        return false;
    }
    return *e == 0 || *e == ' ' || *e == '\t'; /* then a note */
}

/* "shader_depth_off = [@<option>] <key> [note]" after the key: true when it
   parses, with the option declared above and a key no line before named. */
static bool parse_shader_depth_off(const O2nGameInfo *gi, const char *v, O2nShaderDepthOff *d)
{
    const char *e;
    if (!parse_option_prefix(gi, &v, &d->option) || !parse_key16(v, &d->key, &e) ||
        (*e != 0 && *e != ' ' && *e != '\t')) {
        return false;
    }
    for (uint32_t i = 0; i < gi->shader_depth_off_count; i++) {
        if (gi->shader_depth_off[i].key == d->key) {
            return false;
        }
    }
    return true;
}

/* The option named by the first n bytes of v: its index + 1, 0 if none. */
static uint32_t option_ref(const O2nGameInfo *gi, const char *v, size_t n)
{
    for (uint32_t k = 0; k < gi->option_count; k++) {
        if (strlen(gi->option[k].name) == n && strncmp(gi->option[k].name, v, n) == 0) {
            return k + 1;
        }
    }
    return 0;
}

/* A decimal number of 1..4 digits from *s, 16..4096. */
static bool parse_dim(const char **s, uint16_t *out)
{
    const char *p = *s;
    uint32_t v = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9' && digits < 5) {
        v = v * 10 + (uint32_t)(*p++ - '0');
        digits++;
    }
    if (digits == 0 || digits > 4 || v < 16 || v > 4096) {
        return false;
    }
    *out = (uint16_t)v;
    *s = p;
    return true;
}

/* A decimal number of 1..3 digits from *s, lo..hi. */
static bool parse_small(const char **s, uint32_t lo, uint32_t hi, uint32_t *out)
{
    const char *p = *s;
    uint32_t v = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9' && digits < 4) {
        v = v * 10 + (uint32_t)(*p++ - '0');
        digits++;
    }
    if (digits == 0 || digits > 3 || v < lo || v > hi) {
        return false;
    }
    *out = v;
    *s = p;
    return true;
}

/* size_step = <width>x<height>, each 1..512 */
static bool parse_scene_step(const char *val, O2nGameInfo *gi)
{
    uint32_t w, h;
    const char *d = val;
    if (gi->scene_step_w || !parse_small(&d, 1, 512, &w) || *d++ != 'x' ||
        !parse_small(&d, 1, 512, &h) || *d) {
        return false;
    }
    gi->scene_step_w = (uint16_t)w;
    gi->scene_step_h = (uint16_t)h;
    return true;
}

/* <width>x<height>, each 16..4096, and nothing after it. */
static bool parse_wxh(const char *v, uint16_t *w, uint16_t *h)
{
    return parse_dim(&v, w) && *v++ == 'x' && parse_dim(&v, h) && !*v;
}

/* scene_size = <module>+0x<offset> 0x<old> 0x<new> <value> [note] */
static bool parse_scene_site(const char *val, O2nSceneSite *out)
{
    memset(out, 0, sizeof(*out));
    /* The value is the fourth word: take it out, so the note keeps its full
       length, and parse the rest as a patch line. */
    char line[640];
    o2n_strlcpy(line, val, sizeof(line));
    char *v = line;
    for (int w = 0; w < 3; w++) {
        while (*v == ' ' || *v == '\t') {
            v++;
        }
        v += word_len(v);
    }
    while (*v == ' ' || *v == '\t') {
        v++;
    }
    char value[24];
    size_t n = word_len(v);
    if (n == 0 || n >= sizeof(value)) {
        return false;
    }
    memcpy(value, v, n);
    value[n] = 0;
    memmove(v, v + n, strlen(v + n) + 1);
    if (!o2n_patch_parse(line, &out->site)) {
        return false;
    }
    /* A rank suffix: -<rank>/<ranks>. */
    char *dash = memchr(value, '-', n);
    if (dash) {
        const char *r = dash + 1;
        uint32_t rank, ranks;
        if (!parse_small(&r, 0, O2N_SCENE_RANK_MAX, &rank) || *r++ != '/' ||
            !parse_small(&r, 1, O2N_SCENE_RANK_MAX, &ranks) || *r || rank > ranks) {
            return false;
        }
        out->rank = (uint8_t)rank;
        out->ranks = (uint8_t)ranks;
        n = (size_t)(dash - value);
        *dash = 0;
    }
    static const struct {
        const char *name;
        uint8_t mode, height;
    } k_values[] = {
        {"handheld.w", O2N_SCENE_HANDHELD, 0},
        {"handheld.h", O2N_SCENE_HANDHELD, 1},
        {"docked.w", O2N_SCENE_DOCKED, 0},
        {"docked.h", O2N_SCENE_DOCKED, 1},
        {"fps", O2N_SCENE_FPS, 0},
    };
    bool found = n == 5 && strncmp(value, "fixed", 5) == 0;
    if (!found && n == 3 && strncmp(value, "dyn", 3) == 0) {
        out->mode = O2N_SCENE_DYN;
        found = true;
    }
    if (!found && n == 8 && (strcmp(value, "floor.lo") == 0 || strcmp(value, "floor.hi") == 0)) {
        out->mode = O2N_SCENE_FLOOR;
        out->half = value[7] == 'i';
        found = true;
    }
    if (!found && n == 8 && strncmp(value, "interval", 8) == 0) {
        out->mode = O2N_SCENE_INTERVAL;
        found = true;
    }
    if (!found && n == 5 && strncmp(value, "limit", 5) == 0) {
        out->mode = O2N_SCENE_LIMIT;
        found = true;
    }
    if (!found && n == 7 && (strcmp(value, "live.lo") == 0 || strcmp(value, "live.hi") == 0)) {
        out->mode = O2N_SCENE_LIVE;
        out->half = value[6] == 'i';
        found = true;
    }
    for (size_t i = 0; !found && i < sizeof(k_values) / sizeof(k_values[0]); i++) {
        size_t len = strlen(k_values[i].name);
        if ((n == len || (n == len + 1 && value[len] == 'f')) &&
            strncmp(value, k_values[i].name, len) == 0) {
            out->mode = k_values[i].mode;
            out->height = k_values[i].height;
            out->as_float = n == len + 1;
            found = true;
        }
    }
    bool sized = out->mode == O2N_SCENE_HANDHELD || out->mode == O2N_SCENE_DOCKED;
    if (!found || (dash && !sized)) {
        return false;
    }
    /* A branch (b:/bl:) only as a word written as is: the runtime builds
       the others from the sizes or the fps limit. */
    if (out->site.branch && out->mode != O2N_SCENE_FIXED && out->mode != O2N_SCENE_DYN) {
        return false;
    }
    if (out->mode == O2N_SCENE_LIVE) {
        /* Half of an address: a data word, written whole. */
        return out->site.new_word == 0;
    }
    if (out->mode == O2N_SCENE_FLOOR) {
        /* Half of a float built in two moves: a movz or movk (32 or 64
           bit) at shift 0 for the low half, 16 for the high one. No data
           word. */
        uint32_t w = out->site.new_word;
        uint32_t op = w & 0x7f800000;
        return (op == 0x52800000 || op == 0x72800000) && ((w >> 21) & 3) == out->half;
    }
    if (out->mode != O2N_SCENE_FIXED && out->mode != O2N_SCENE_DYN && out->site.new_word != 0) {
        /* A movz (32 or 64 bit) whose shift fits the value: 0 for a size,
           16 for the top half of a float. For a size also a movk at its own
           shift: the size goes into that half of a register built in parts
           (width | height << 32, say). (0: a data word.) */
        uint32_t w = out->site.new_word;
        uint32_t hw = (w >> 21) & 3;
        bool movz = (w & 0x7f800000) == 0x52800000;
        bool movk = (w & 0x7f800000) == 0x72800000 && ((w >> 31) || hw < 2);
        if (out->as_float ? !(movz && hw == 1) : !((movz && hw == 0) || (movk && sized))) {
            return false;
        }
    }
    return true;
}

bool o2n_config_set_option(O2nConfig *cfg, const char *name, bool on)
{
    if (!option_name_valid(name, strlen(name))) {
        return false;
    }
    for (uint32_t k = 0; k < cfg->option_count; k++) {
        if (strcmp(cfg->option_name[k], name) == 0) {
            cfg->option_on[k] = on;
            return true;
        }
    }
    if (cfg->option_count >= O2N_OPTION_MAX) {
        return false;
    }
    o2n_strlcpy(cfg->option_name[cfg->option_count], name, O2N_OPTION_NAME_MAX);
    cfg->option_on[cfg->option_count++] = on;
    return true;
}

bool o2n_config_load(O2nConfig *cfg, const char *path)
{
    o2n_config_defaults(cfg);
    FILE *f = fopen(path, "r");
    if (!f) {
        return true;
    }
    char line[640];
    while (fgets(line, sizeof(line), f)) {
        char *s = trim(line);
        if (!*s || *s == '#' || *s == ';') {
            continue;
        }
        char *eq = strchr(s, '=');
        if (!eq) {
            continue;
        }
        *eq = 0;
        char *key = trim(s);
        char *val = trim(eq + 1);
        int i;
        uint64_t u;
        uint32_t u32;
        uint16_t w, h;
        if (strcmp(key, "docked_output") == 0) {
            if (strcmp(val, "1080") == 0 || strcmp(val, "720") == 0) {
                cfg->docked_output = val[0] == '1' ? 1080u : 720u;
            }
        } else if (strcmp(key, "render") == 0 && parse_wxh(val, &w, &h)) {
            cfg->render_w = w;
            cfg->render_h = h;
            cfg->render_set = true;
        } else if (strcmp(key, "dynamic_floor") == 0 && parse_wxh(val, &w, &h)) {
            cfg->floor_w = w;
            cfg->floor_h = h;
            cfg->floor_set = true;
        } else if (strcmp(key, "dynamic") == 0 && (i = lookup(val, k_onoff, 2)) >= 0) {
            cfg->dynamic = i == 1;
            cfg->dynamic_set = true;
        } else if (strcmp(key, "sf_width") == 0) {
            if (!strcmp(val, "832")) cfg->sf_width = 0;
            if (!strcmp(val, "896")) cfg->sf_width = 1;
            if (!strcmp(val, "928")) cfg->sf_width = 2;
        } else if (strcmp(key, "sf_drs") == 0) {
            if (!strcmp(val, "off")) cfg->sf_drs = 0;
            if (!strcmp(val, "87.5")) cfg->sf_drs = 1;
            if (!strcmp(val, "93.75")) cfg->sf_drs = 2;
        } else if (strcmp(key, "sf_fsr") == 0) {
            if (!strcmp(val, "off")) cfg->sf_fsr = 0;
            if (!strcmp(val, "on")) cfg->sf_fsr = 1;
        } else if (strcmp(key, "sf_fg") == 0) {
            if (!strcmp(val, "off")) cfg->sf_fg = 0;
            if (!strcmp(val, "on") || !strcmp(val, "gameplay")) cfg->sf_fg = 1;
            if (!strcmp(val, "full")) cfg->sf_fg = 2;
        } else if (strcmp(key, "sf_shadow") == 0) {
            if (!strcmp(val, "1024")) cfg->sf_shadow = 0;
            if (!strcmp(val, "1536")) cfg->sf_shadow = 1;
        } else if (strcmp(key, "texture_size") == 0 && parse_texture_size(val, &u32)) {
            cfg->texture_size = u32;
            cfg->texture_size_set = true;
        } else if (strcmp(key, "ram_compression") == 0 && (i = lookup(val, k_onoff, 2)) >= 0) {
            cfg->ram_compression = i == 1;
            cfg->ram_compression_set = true;
        } else if (strcmp(key, "fourth_core") == 0 && (i = lookup(val, k_fourth_core, 3)) >= 0) {
            cfg->fourth_core = (uint32_t)i;
            cfg->fourth_core_set = true;
        } else if (strcmp(key, "frame_generation") == 0 &&
                   (i = lookup(val, k_frame_gen, 3)) >= 0) {
            cfg->frame_generation = (uint32_t)i;
            cfg->frame_generation_set = true;
        } else if (strcmp(key, "frame_generation_target") == 0) {
            if (strcmp(val, "60") == 0 || strcmp(val, "30") == 0) {
                cfg->frame_generation_target = val[0] == '6' ? 60u : 30u;
                cfg->frame_generation_target_set = true;
            } else if (strcmp(val, "auto") == 0) {
                cfg->frame_generation_target = O2N_FG_TARGET_AUTO;
                cfg->frame_generation_target_set = true;
            }
        } else if (strcmp(key, "console_mode") == 0 && (i = lookup(val, k_console, 3)) >= 0) {
            cfg->console_mode = (uint32_t)i;
        } else if (strcmp(key, "performance_profile") == 0 && parse_u64(val, &u) &&
                   u <= UINT32_MAX && o2n_perf_profile_index((uint32_t)u) >= 0) {
            cfg->perf_profile = (uint32_t)u;
            cfg->perf_profile_set = true;
        } else if (strcmp(key, "language") == 0) {
            /* console, or a language code. */
            if (strcmp(val, "console") == 0) {
                cfg->language[0] = 0;
                cfg->language_set = true;
            } else if (language_valid(val)) {
                o2n_strlcpy(cfg->language, val, sizeof(cfg->language));
                cfg->language_set = true;
            }
        } else if (strcmp(key, "upscaling") == 0) {
            /* none, or the value part of an upscale group member's name. */
            size_t n = strlen(val);
            if (strcmp(val, "none") == 0) {
                cfg->upscaling[0] = 0;
                cfg->upscaling_set = true;
            } else if (option_name_valid(val, n) && !strchr(val, ':')) {
                memcpy(cfg->upscaling, val, n + 1);
                cfg->upscaling_set = true;
            }
        } else if (strcmp(key, "retry_stop") == 0) {
            if (strcmp(val, "off") == 0) {
                cfg->retry_stop = 0;
            } else if (parse_u64(val, &u) && u <= O2N_RETRY_STOP_MAX) {
                cfg->retry_stop = (uint32_t)u;
            }
        } else if (strcmp(key, "log_level") == 0 && strcmp(val, "off") == 0) {
            cfg->log_level = O2N_LOG_OFF;
        } else if (strcmp(key, "log_level") == 0 && (i = lookup(val, k_level, 4)) >= 0) {
            cfg->log_level = i;
        } else if (strcmp(key, "svc_trace") == 0 && (i = lookup(val, k_trace, 3)) >= 0) {
            cfg->svc_trace = (O2nTraceMode)i;
        } else if (strcmp(key, "ipc_trace") == 0 && (i = lookup(val, k_trace, 3)) >= 0) {
            cfg->ipc_trace = (O2nTraceMode)i;
        } else if (strcmp(key, "boot_stop") == 0 && (i = lookup(val, k_stop, 3)) >= 0) {
            cfg->boot_stop = (O2nBootStop)i;
        } else if (strcmp(key, "overlay") == 0 && (i = lookup(val, k_onoff, 2)) >= 0) {
            cfg->overlay = i == 1;
        } else if (strcmp(key, "start_screen") == 0 && (i = lookup(val, k_onoff, 2)) >= 0) {
            cfg->start_screen = i == 1;
        } else if (strcmp(key, "video_capture") == 0 && (i = lookup(val, k_onoff, 2)) >= 0) {
            cfg->video_capture = i == 1;
        } else if (strcmp(key, "diagnostics") == 0 && (i = lookup(val, k_onoff, 2)) >= 0) {
            cfg->diagnostics = i == 1;
        } else if (strcmp(key, "draw_timing") == 0 && (i = lookup(val, k_onoff, 2)) >= 0) {
            cfg->draw_timing = i == 1;
        } else if (strcmp(key, "draw_dump_sticks") == 0 && (i = lookup(val, k_onoff, 2)) >= 0) {
            cfg->draw_dump_sticks = i == 1;
        } else if (strcmp(key, "fps_limit") == 0) {
            uint64_t n;
            if (strcmp(val, "off") == 0) {
                cfg->fps_limit = 0;
            } else if (parse_u64(val, &n) && n >= O2N_FPS_LIMIT_MIN && n <= O2N_FPS_LIMIT_MAX) {
                cfg->fps_limit = (uint32_t)n;
            }
        } else if (strcmp(key, "option") == 0) {
            /* option = <name> on|off; anything else is ignored. */
            size_t n = word_len(val);
            char name[O2N_OPTION_NAME_MAX];
            if (option_name_valid(val, n)) {
                memcpy(name, val, n);
                name[n] = 0;
                if ((i = lookup(trim(val + n), k_onoff, 2)) >= 0) {
                    o2n_config_set_option(cfg, name, i == 1);
                }
            }
        }
    }
    fclose(f);
    return true;
}

/* The settings, a line each: "key = value", or "key =" for a key the file
   gets no line of. */
typedef struct {
    char text[4096];
    size_t len;
} Lines;

_Static_assert(2048 + O2N_OPTION_MAX * (O2N_OPTION_NAME_MAX + 16) <= sizeof(((Lines *)0)->text),
               "room for every key and option");

__attribute__((format(printf, 4, 5))) static void put(Lines *l, bool set, const char *key,
                                                      const char *fmt, ...)
{
    l->len += (size_t)snprintf(l->text + l->len, sizeof(l->text) - l->len, "%s =%s", key,
                               set ? " " : "\n");
    if (set) {
        va_list ap;
        va_start(ap, fmt);
        l->len += (size_t)vsnprintf(l->text + l->len, sizeof(l->text) - l->len, fmt, ap);
        va_end(ap);
        l->text[l->len++] = '\n';
        l->text[l->len] = 0;
    }
}

static bool is_key(const char *line, const char *key)
{
    size_t n = strlen(key);
    return n && strncmp(line, key, n) == 0 && line[n] == ' ';
}

static bool has_key(const Lines *l, const char *key)
{
    for (const char *s = l->text; *s; s = strchr(s, '\n') + 1) {
        if (is_key(s, key)) {
            return true;
        }
    }
    return false;
}

/* Takes the lines with this key (NULL: all) out of l and writes them to f. */
static void take(Lines *l, const char *key, FILE *f)
{
    char *kept = l->text;
    for (char *s = l->text, *next; *s; s = next) {
        next = strchr(s, '\n') + 1;
        size_t n = (size_t)(next - s);
        if (key && !is_key(s, key)) {
            memmove(kept, s, n);
            kept += n;
        } else if (next[-2] != '=') {
            fwrite(s, 1, n, f);
        }
    }
    *kept = 0;
}

/* The key of a line of the file; false for a comment and for what is no
   "key = value". */
static bool line_key(const char *line, char *key, size_t size)
{
    char copy[640];
    o2n_strlcpy(copy, line, sizeof(copy));
    char *s = trim(copy);
    char *eq = strchr(s, '=');
    if (*s == '#' || *s == ';' || !eq) {
        return false;
    }
    *eq = 0;
    return o2n_strlcpy(key, trim(s), size) < size;
}

static void config_lines(const O2nConfig *cfg, Lines *l)
{
    l->text[0] = 0;
    l->len = 0;
    put(l, true, "version", "%d", O2N_CONFIG_VERSION);
    put(l, true, "log_level", "%s", o2n_level_name(cfg->log_level));
    put(l, true, "svc_trace", "%s", o2n_trace_name(cfg->svc_trace));
    put(l, true, "ipc_trace", "%s", o2n_trace_name(cfg->ipc_trace));
    put(l, true, "boot_stop", "%s", o2n_stop_name(cfg->boot_stop));
    if (cfg->retry_stop) {
        put(l, true, "retry_stop", "%u", cfg->retry_stop);
    } else {
        put(l, true, "retry_stop", "off");
    }
    put(l, true, "overlay", "%s", k_onoff[cfg->overlay ? 1 : 0]);
    put(l, true, "start_screen", "%s", k_onoff[cfg->start_screen ? 1 : 0]);
    put(l, true, "video_capture", "%s", k_onoff[cfg->video_capture ? 1 : 0]);
    /* What the game's profile decides has a line only when it is set. */
    put(l, cfg->render_set, "render", "%ux%u", cfg->render_w, cfg->render_h);
    put(l, cfg->upscaling_set, "upscaling", "%s", cfg->upscaling[0] ? cfg->upscaling : "none");
    {
        static const char *const values[] = {"832", "896", "928"};
        put(l, cfg->sf_width != 1, "sf_width", "%s", values[cfg->sf_width < 3 ? cfg->sf_width : 1]);
    }
    {
        static const char *const values[] = {"off", "87.5", "93.75"};
        put(l, cfg->sf_drs != 2, "sf_drs", "%s", values[cfg->sf_drs < 3 ? cfg->sf_drs : 2]);
    }
    {
        static const char *const values[] = {"off", "on"};
        put(l, cfg->sf_fsr != 1, "sf_fsr", "%s", values[cfg->sf_fsr < 2 ? cfg->sf_fsr : 1]);
    }
    {
        static const char *const values[] = {"off", "on", "full"};
        put(l, cfg->sf_fg != 1, "sf_fg", "%s", values[cfg->sf_fg < 3 ? cfg->sf_fg : 1]);
    }
    {
        static const char *const values[] = {"1024", "1536"};
        put(l, cfg->sf_shadow != 0, "sf_shadow", "%s", values[cfg->sf_shadow < 2 ? cfg->sf_shadow : 0]);
    }
    put(l, cfg->dynamic_set, "dynamic", "%s", k_onoff[cfg->dynamic ? 1 : 0]);
    put(l, cfg->floor_set, "dynamic_floor", "%ux%u", cfg->floor_w, cfg->floor_h);
    if (cfg->texture_size) {
        put(l, cfg->texture_size_set, "texture_size", "%u", cfg->texture_size);
    } else {
        put(l, cfg->texture_size_set, "texture_size", "full");
    }
    put(l, cfg->ram_compression_set, "ram_compression", "%s",
        k_onoff[cfg->ram_compression ? 1 : 0]);
    put(l, cfg->fourth_core_set, "fourth_core", "%s",
        k_fourth_core[cfg->fourth_core < 3 ? cfg->fourth_core : 0]);
    put(l, cfg->frame_generation_set, "frame_generation", "%s",
        k_frame_gen[cfg->frame_generation < 3 ? cfg->frame_generation : 0]);
    put(l, cfg->frame_generation_target_set, "frame_generation_target", "%s",
        cfg->frame_generation_target == 30                   ? "30"
        : cfg->frame_generation_target == O2N_FG_TARGET_AUTO ? "auto"
                                                             : "60");
    put(l, true, "console_mode", "%s", k_console[cfg->console_mode < 3 ? cfg->console_mode : 0]);
    put(l, cfg->perf_profile_set, "performance_profile", "0x%08x",
        o2n_perf_profile_index(cfg->perf_profile) >= 0 ? cfg->perf_profile
                                                       : o2n_perf_profiles[0].id);
    put(l, cfg->language_set, "language", "%s", cfg->language[0] ? cfg->language : "console");
    /* Not in the settings app: written only when set by hand. */
    put(l, cfg->docked_output == 1080, "docked_output", "1080");
    if (cfg->fps_limit) {
        put(l, true, "fps_limit", "%u", cfg->fps_limit);
    } else {
        put(l, true, "fps_limit", "off");
    }
    put(l, true, "diagnostics", "%s", k_onoff[cfg->diagnostics ? 1 : 0]);
    put(l, true, "draw_timing", "%s", k_onoff[cfg->draw_timing ? 1 : 0]);
    put(l, true, "draw_dump_sticks", "%s", k_onoff[cfg->draw_dump_sticks ? 1 : 0]);
    put(l, false, "option", " "); /* the key, also without a choice */
    for (uint32_t k = 0; k < cfg->option_count; k++) {
        put(l, true, "option", "%s %s", cfg->option_name[k], k_onoff[cfg->option_on[k] ? 1 : 0]);
    }
}

/* Where a save writes the new file: beside the one at path. */
static bool part_of(const char *path, char *next, size_t size)
{
    return snprintf(next, size, "%s.part", path) < (int)size;
}

void o2n_config_repair(const char *path)
{
    char next[O2N_PATH_MAX + 8];
    struct stat st;
    FILE *f = part_of(path, next, sizeof(next)) ? fopen(next, "r") : NULL;
    if (!f) {
        return;
    }
    /* A save ends its file with a line's end: without one it is not whole. */
    bool whole = fseek(f, -1, SEEK_END) == 0 && fgetc(f) == '\n';
    fclose(f);
    if (whole && stat(path, &st) != 0) {
        rename(next, path);
    } else {
        remove(next);
    }
}

/* Takes the lines out of l that def has too: what is as the defaults. */
static void drop_same(Lines *l, const Lines *def)
{
    char *kept = l->text;
    for (char *s = l->text, *next; *s; s = next) {
        next = strchr(s, '\n') + 1;
        size_t n = (size_t)(next - s);
        bool same = false;
        for (const char *d = def->text; *d && !same; d = strchr(d, '\n') + 1) {
            same = strncmp(d, s, n) == 0;
        }
        if (!same || is_key(s, "version")) {
            memmove(kept, s, n);
            kept += n;
        }
    }
    *kept = 0;
}

bool o2n_config_save(const O2nConfig *cfg, const char *path)
{
    return o2n_config_save_changed(cfg, NULL, path);
}

bool o2n_config_save_changed(const O2nConfig *cfg, const O2nConfig *def, const char *path)
{
    Lines all, left;
    config_lines(cfg, &all);
    left = all;
    /* Written beside the file and then put in its place: a full card or a
       power cut in the middle leaves the settings there were. */
    char next[O2N_PATH_MAX + 8], line[640], key[32];
    if (!part_of(path, next, sizeof(next))) {
        return false;
    }
    FILE *f = fopen(next, "w");
    if (!f) {
        return false;
    }
    FILE *old = fopen(path, "r");
    bool ok = old || errno == ENOENT;
    if (!old) {
        fprintf(f, "# Ounce2NX game settings. Written by the settings app.\n");
    }
    /* Comments and keys the app does not know stay where they are. */
    bool more = false; /* the line before goes on: longer than one read */
    while (old && fgets(line, sizeof(line), old)) {
        if (!more && line_key(line, key, sizeof(key)) && has_key(&all, key)) {
            take(&left, key, f);
            continue;
        }
        fputs(line, f);
        more = !strchr(line, '\n');
    }
    if (old) {
        ok = !ferror(old); /* what it cannot read is not lost either */
        fclose(old);
    }
    if (more) {
        fputc('\n', f);
    }
    if (def) {
        config_lines(def, &all);
        drop_same(&left, &all);
    }
    take(&left, NULL, f);
    ok = ok && !ferror(f) && fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok = fclose(f) == 0 && ok;
    if (!ok) {
        remove(next);
        return false;
    }
    remove(path); /* a FAT rename does not replace */
    /* When this fails, the new file is the only one left: it stays for
       o2n_config_repair. */
    return rename(next, path) == 0;
}

/* present_gate = <module>+0x<offset> 0x<word there> w<n> [max<k>] [note]: the entry
   form of a patch line, then the register (w0..w15, or x0..x15: the ones the
   probe veneer puts back from what the runtime wrote) at the start of what
   would be the note. */
/* A hook line's register at the start of n (what the entry form left as the
   note): one of kinds ("wx" or "x") and 0..15, the ones the probe veneer puts
   back from what the runtime wrote. *used: the bytes up to what follows,
   blanks included. */
static bool hook_reg_parse(const char *n, const char *kinds, uint32_t *reg, uint32_t *used)
{
    if (!n[0] || !strchr(kinds, n[0]) || n[1] < '0' || n[1] > '9') {
        return false;
    }
    uint32_t r = (uint32_t)(n[1] - '0'), u = 2;
    if (n[2] >= '0' && n[2] <= '9') {
        r = r * 10u + (uint32_t)(n[2] - '0');
        u = 3;
    }
    if (r > 15 || (n[u] && n[u] != ' ' && n[u] != '\t')) {
        return false;
    }
    while (n[u] == ' ' || n[u] == '\t') {
        u++;
    }
    *reg = r;
    *used = u;
    return true;
}

/* The line of a hook with a register and a most: the entry form, the
   register (one of kinds) and max<k> (1 to O2N_PGATE_KMAX; 0 when not
   given) at the start of what would be the note. */
static bool hook_max_parse(const char *val, const char *kinds, O2nPatch *out, uint8_t *reg_out,
                           uint8_t *kmax_out)
{
    O2nPatch p;
    if (!o2n_patch_parse_entry(val, &p)) {
        return false;
    }
    const char *n = p.note;
    uint32_t reg, used;
    if (!hook_reg_parse(n, kinds, &reg, &used)) {
        return false;
    }
    uint32_t kmax = 0;
    if (n[used] == 'm' && n[used + 1] == 'a' && n[used + 2] == 'x') {
        char d = n[used + 3], after = n[used + 4];
        if (d < '1' || d > '0' + (char)O2N_PGATE_KMAX || (after && after != ' ' && after != '\t')) {
            return false;
        }
        kmax = (uint32_t)(d - '0');
        used += 4;
        while (n[used] == ' ' || n[used] == '\t') {
            used++;
        }
    }
    char rest[O2N_PATCH_NOTE_MAX];
    o2n_strlcpy(rest, n + used, sizeof(rest));
    o2n_strlcpy(p.note, rest, sizeof(p.note));
    *out = p;
    *reg_out = (uint8_t)reg;
    *kmax_out = (uint8_t)kmax;
    return true;
}

/* max<n>: the most frames a shown one may end. */
static bool present_gate_parse(const char *val, O2nGameInfo *gi)
{
    return hook_max_parse(val, "wx", &gi->present_gate, &gi->present_gate_reg,
                          &gi->present_gate_kmax);
}

/* frame_steps = <module>+0x<offset> 0x<word there> x<n> [max<k>] [note]: the
   whole register is written, so only x. max<n>: the most steps of a frame. */
static bool frame_steps_parse(const char *val, O2nGameInfo *gi)
{
    return hook_max_parse(val, "x", &gi->frame_steps, &gi->frame_steps_reg,
                          &gi->frame_steps_kmax);
}

/* One word of a hold at *pp: name, a blank, then a percent with at most one
   decimal (1 to 300) as per mille, and with n a / and a count (1 to 255).
   Then blanks. */
static bool hold_word(const char **pp, const char *name, uint32_t *pm, uint32_t *n)
{
    const char *q = *pp;
    size_t len = strlen(name);
    if (strncmp(q, name, len) != 0 || (q[len] != ' ' && q[len] != '\t')) {
        return false;
    }
    q += len;
    while (*q == ' ' || *q == '\t') {
        q++;
    }
    uint32_t v = 0, digits = 0;
    while (*q >= '0' && *q <= '9' && digits < 4) {
        v = v * 10u + (uint32_t)(*q++ - '0');
        digits++;
    }
    if (!digits) {
        return false;
    }
    v *= 10u;
    if (*q == '.') {
        q++;
        if (*q < '0' || *q > '9') {
            return false;
        }
        v += (uint32_t)(*q++ - '0');
    }
    if (v < 10 || v > 3000) {
        return false;
    }
    *pm = v;
    if (n) {
        if (*q++ != '/') {
            return false;
        }
        uint32_t c = 0, cd = 0;
        while (*q >= '0' && *q <= '9' && cd < 3) {
            c = c * 10u + (uint32_t)(*q++ - '0');
            cd++;
        }
        if (!cd || c < 1 || c > 255) {
            return false;
        }
        *n = c;
    }
    if (*q && *q != ' ' && *q != '\t') {
        return false;
    }
    while (*q == ' ' || *q == '\t') {
        q++;
    }
    *pp = q;
    return true;
}

/* Whether q starts with the word w (then a blank or the end). */
static bool word_at(const char *q, const char *w)
{
    size_t n = strlen(w);
    return strncmp(q, w, n) == 0 && (q[n] == ' ' || q[n] == '\t' || !q[n]);
}

/* scene_gpu_time = <module>+0x<offset> 0x<word there> x<n>
   [over <p>/<n> under <p>/<n> hold <p>] [note]: the entry form of a patch
   line, the 64-bit register (x0..x15) that holds the frame's GPU time in
   nanoseconds, then the controller's hold (o2n/config.h). */
static bool scene_gpu_time_parse(const char *val, O2nGameInfo *gi)
{
    O2nPatch p;
    uint32_t reg, used;
    if (!o2n_patch_parse_entry(val, &p) || !hook_reg_parse(p.note, "x", &reg, &used)) {
        return false;
    }
    const char *q = p.note + used;
    uint32_t over = 0, over_n = 0, under = 0, under_n = 0, hold = 0;
    if (word_at(q, "over")) {
        if (!hold_word(&q, "over", &over, &over_n) || !hold_word(&q, "under", &under, &under_n) ||
            !hold_word(&q, "hold", &hold, NULL) || !(under < hold && hold < over) ||
            word_at(q, "over") || word_at(q, "under") || word_at(q, "hold")) {
            return false;
        }
    } else if (word_at(q, "under") || word_at(q, "hold")) {
        return false; /* a hold starts with over */
    }
    char rest[O2N_PATCH_NOTE_MAX];
    o2n_strlcpy(rest, q, sizeof(rest));
    o2n_strlcpy(p.note, rest, sizeof(p.note));
    gi->scene_gpu_time = p;
    gi->scene_gpu_time_reg = (uint8_t)reg;
    gi->scene_gpu_over = (uint16_t)over;
    gi->scene_gpu_under = (uint16_t)under;
    gi->scene_gpu_hold = (uint16_t)hold;
    gi->scene_gpu_over_n = (uint8_t)over_n;
    gi->scene_gpu_under_n = (uint8_t)under_n;
    return true;
}

/* A romfs_hide value: a relative path with non-empty components, no "." or
   "..", that fits. */
static bool romfs_hide_valid(const char *v)
{
    size_t n = strlen(v);
    if (n == 0 || n >= O2N_ROMFS_HIDE_LEN || v[0] == '/' || v[n - 1] == '/') {
        return false;
    }
    const char *c = v;
    while (*c) {
        const char *e = strchr(c, '/');
        size_t len = e ? (size_t)(e - c) : strlen(c);
        if (len == 0 || (len == 1 && c[0] == '.') || (len == 2 && c[0] == '.' && c[1] == '.')) {
            return false;
        }
        c += len + (e ? 1 : 0);
    }
    return true;
}

bool o2n_game_info_load(O2nGameInfo *gi, const char *path)
{
    memset(gi, 0, sizeof(*gi));
    gi->memory = O2N_MEMORY_LAZY;
    gi->lazy_heap_mib = O2N_LAZY_HEAP_MIB_DEFAULT;
    gi->lazy_chunk_kib = O2N_LAZY_CHUNK_KIB_DEFAULT;
    gi->perf_profile = o2n_perf_profiles[0].id;
    gi->lazy_alias = true;
    gi->zram_pools = true;
    gi->zram_parallel = true;
    gi->map_headroom_mib = 128;
    gi->shader_prefetch_mib = 0;
    gi->reclaim_urgent_below_mib = 0;
    gi->memory_wait_wake = false;
    gi->gs_fold = O2N_GS_FOLD_ON;
    gi->caller_prio_own = 1;
    gi->spin_sleep = 1;
    FILE *f = fopen(path, "r");
    if (!f) {
        return false;
    }
    char line[640];
    uint32_t lineno = 0, keep_line = 0;
    while (fgets(line, sizeof(line), f)) {
        lineno++;
        char *s = trim(line);
        if (!*s || *s == '#' || *s == ';') {
            continue;
        }
        char *eq = strchr(s, '=');
        if (!eq) {
            continue;
        }
        *eq = 0;
        char *key = trim(s);
        char *val = trim(eq + 1);
        uint64_t u;
        if (strcmp(key, "title_id") == 0 && parse_u64(val, &u)) {
            gi->title_id = u;
        } else if (strcmp(key, "name") == 0) {
            o2n_strlcpy(gi->name, val, sizeof(gi->name));
        } else if (strcmp(key, "option") == 0) {
            /* option = <name> on|off <label> */
            size_t n = word_len(val);
            char *rest = trim(val + n);
            size_t m = word_len(rest);
            int on = -1;
            if (m == 2 && strncmp(rest, "on", 2) == 0) {
                on = 1;
            } else if (m == 3 && strncmp(rest, "off", 3) == 0) {
                on = 0;
            }
            const char *label = trim(rest + m);
            bool dup = false;
            char name[O2N_OPTION_NAME_MAX];
            o2n_strlcpy(name, val, n < sizeof(name) ? n + 1 : sizeof(name));
            for (uint32_t k = 0; k < gi->option_count; k++) {
                dup |= strlen(gi->option[k].name) == n && strncmp(gi->option[k].name, val, n) == 0;
                /* One member of a group at most is on by default. */
                dup |= on == 1 && gi->option[k].default_on &&
                       o2n_option_same_group(gi->option[k].name, name);
            }
            if (gi->option_count < O2N_OPTION_MAX && option_name_valid(val, n) && on >= 0 &&
                *label && strlen(label) < O2N_OPTION_LABEL_MAX && !dup) {
                O2nOption *o = &gi->option[gi->option_count++];
                memcpy(o->name, val, n);
                o->name[n] = 0;
                o2n_strlcpy(o->label, label, sizeof(o->label));
                o->default_on = on == 1;
            } else if (!gi->option_bad_line) {
                gi->option_bad_line = lineno;
            }
        } else if (strcmp(key, "patch") == 0) {
            /* An "@<option> " prefix: the set, declared by an option line above. */
            uint32_t set = 0;
            bool set_ok = true;
            if (*val == '@') {
                size_t n = word_len(val + 1);
                set_ok = false;
                for (uint32_t k = 0; k < gi->option_count; k++) {
                    if (strlen(gi->option[k].name) == n &&
                        strncmp(gi->option[k].name, val + 1, n) == 0) {
                        set = k + 1;
                        set_ok = true;
                    }
                }
                val = trim(val + 1 + n);
                if (!set_ok && !gi->option_bad_line) {
                    gi->option_bad_line = lineno;
                }
            }
            if (set_ok && gi->patch_count < O2N_PATCH_MAX &&
                o2n_patch_parse(val, &gi->patch[gi->patch_count])) {
                gi->patch[gi->patch_count++].option = (uint8_t)set;
            } else if (gi->patch_bad++ == 0) {
                gi->patch_bad_line = lineno;
            }
        } else if (strcmp(key, "code") == 0) {
            if (!o2n_code_parse(val, &gi->code) && !gi->code_bad_line) {
                gi->code_bad_line = lineno;
            }
        } else if (strcmp(key, "size") == 0) {
            if (!gi->size_old_line) {
                gi->size_old_line = lineno;
            }
        } else if (strcmp(key, "size_step") == 0) {
            if (!parse_scene_step(val, gi) && !gi->scene_bad_line) {
                gi->scene_bad_line = lineno;
            }
        } else if (strcmp(key, "scene_aim") == 0) {
            const char *d = val;
            uint32_t a;
            if (gi->scene_aim || !parse_small(&d, 50, 100, &a) || *d) {
                if (!gi->scene_bad_line) {
                    gi->scene_bad_line = lineno;
                }
            } else {
                gi->scene_aim = (uint8_t)a;
            }
        } else if (strcmp(key, "scene_size") == 0) {
            if (gi->scene_site_count < O2N_SCENE_SITE_MAX &&
                parse_scene_site(val, &gi->scene_site[gi->scene_site_count])) {
                gi->scene_site_count++;
            } else if (!gi->scene_bad_line) {
                gi->scene_bad_line = lineno;
            }
        } else if (strcmp(key, "memory") == 0) {
            if (strcmp(val, "lazy") == 0) {
                gi->memory = O2N_MEMORY_LAZY;
            } else if (strcmp(val, "real") == 0) {
                gi->memory = O2N_MEMORY_REAL;
            } else if (!gi->mem_bad_line) {
                gi->mem_bad_line = lineno;
            }
        } else if (strcmp(key, "lazy_heap_mib") == 0) {
            if (parse_u64(val, &u) && u >= O2N_LAZY_HEAP_MIB_MIN && u <= O2N_LAZY_HEAP_MIB_MAX &&
                u % 2 == 0) {
                gi->lazy_heap_mib = (uint32_t)u;
            } else if (!gi->mem_bad_line) {
                gi->mem_bad_line = lineno;
            }
        } else if (gone_index(key) >= 0) {
            if (!gi->gone_line) {
                gi->gone_line = lineno;
                gi->gone_key = (uint32_t)gone_index(key);
            }
        } else if (strcmp(key, "performance_profile") == 0) {
            if (parse_u64(val, &u) && u <= UINT32_MAX &&
                o2n_perf_profile_index((uint32_t)u) >= 0) {
                gi->perf_profile = (uint32_t)u;
            } else if (!gi->perf_profile_bad_line) {
                gi->perf_profile_bad_line = lineno;
            }
        } else if (strcmp(key, "lazy_chunk_kib") == 0) {
            if (parse_u64(val, &u) && u >= 4 && u <= 2048 && (u & (u - 1)) == 0) {
                gi->lazy_chunk_kib = (uint32_t)u;
            } else if (!gi->mem_bad_line) {
                gi->mem_bad_line = lineno;
            }
        } else if (strcmp(key, "lazy_alias") == 0) {
            int on = lookup(val, k_onoff, 2);
            if (on >= 0) {
                gi->lazy_alias = on == 1;
            } else if (!gi->mem_bad_line) {
                gi->mem_bad_line = lineno;
            }
        } else if (strcmp(key, "zram_pools") == 0) {
            int on = lookup(val, k_onoff, 2);
            if (on >= 0) {
                gi->zram_pools = on == 1;
            } else if (!gi->mem_bad_line) {
                gi->mem_bad_line = lineno;
            }
        } else if (strcmp(key, "ram_compression") == 0) {
            int on = lookup(val, k_onoff, 2);
            gi->ram_compression = on == 1;
            if (on < 0 && !gi->mem_bad_line) {
                gi->mem_bad_line = lineno;
            }
        } else if (strcmp(key, "memory_wait_wake") == 0) {
            int on = lookup(val, k_onoff, 2);
            gi->memory_wait_wake = on == 1;
            if (on < 0 && !gi->mem_bad_line) {
                gi->mem_bad_line = lineno;
            }
        } else if (strcmp(key, "reclaim_urgent_below_mib") == 0) {
            if (parse_u64(val, &u) && u <= 1024) {
                gi->reclaim_urgent_below_mib = (uint32_t)u;
            } else if (!gi->mem_bad_line) {
                gi->mem_bad_line = lineno;
            }
        } else if (strcmp(key, "shader_prefetch_mib") == 0) {
            if (parse_u64(val, &u) && u <= 64) {
                gi->shader_prefetch_mib = (uint32_t)u;
            } else if (!gi->mem_bad_line) {
                gi->mem_bad_line = lineno;
            }
        } else if (strcmp(key, "zram_parallel") == 0) {
            int on = lookup(val, k_onoff, 2);
            gi->zram_parallel = on != 0;
            if (on < 0 && !gi->mem_bad_line) {
                gi->mem_bad_line = lineno;
            }
        } else if (strcmp(key, "zram_hot_backoff") == 0) {
            int on = lookup(val, k_onoff, 2);
            gi->zram_hot_backoff = on == 1;
            if (on < 0 && !gi->mem_bad_line) {
                gi->mem_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_map_quick") == 0) {
            int on = lookup(val, k_onoff, 2);
            gi->map_quick = on == 1;
            if (on < 0 && !gi->mem_bad_line) {
                gi->mem_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_map_first") == 0) {
            int on = lookup(val, k_onoff, 2);
            gi->map_first = on == 1;
            if (on < 0 && !gi->mem_bad_line) {
                gi->mem_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_map_headroom_mib") == 0) {
            if (parse_u64(val, &u) && u <= 1024) {
                gi->map_headroom_mib = (uint32_t)u;
            } else if (!gi->mem_bad_line) {
                gi->mem_bad_line = lineno;
            }
        } else if (strcmp(key, "romfs_hide") == 0) {
            if (gi->romfs_hide_count < O2N_ROMFS_HIDE_MAX && romfs_hide_valid(val)) {
                o2n_strlcpy(gi->romfs_hide[gi->romfs_hide_count++], val, O2N_ROMFS_HIDE_LEN);
            } else if (!gi->romfs_hide_bad_line) {
                gi->romfs_hide_bad_line = lineno;
            }
        } else if (strcmp(key, "exefs_hide") == 0) {
            bool ok = gi->exefs_hide_count < O2N_EXEFS_HIDE_MAX && strlen(val) == 7 &&
                      strncmp(val, "subsdk", 6) == 0 && val[6] >= '0' && val[6] <= '9';
            for (uint32_t i = 0; ok && i < gi->exefs_hide_count; i++) {
                ok = strcmp(gi->exefs_hide[i], val) != 0;
            }
            if (ok) {
                o2n_strlcpy(gi->exefs_hide[gi->exefs_hide_count++], val, sizeof(gi->exefs_hide[0]));
            } else if (!gi->exefs_hide_bad_line) {
                gi->exefs_hide_bad_line = lineno;
            }
        } else if (strcmp(key, "language") == 0) {
            if (language_valid(val)) {
                o2n_strlcpy(gi->language, val, sizeof(gi->language));
            } else if (!gi->language_bad_line) {
                gi->language_bad_line = lineno;
            }
        } else if (strcmp(key, "game_log") == 0) {
            if (gi->game_log_count < O2N_GAME_LOG_MAX &&
                o2n_patch_parse_entry(val, &gi->game_log[gi->game_log_count])) {
                gi->game_log_count++;
            } else if (!gi->game_log_bad_line) {
                gi->game_log_bad_line = lineno;
            }
        } else if (strcmp(key, "probe") == 0) {
            if (gi->probe_count < O2N_PROBE_MAX &&
                o2n_patch_parse_entry(val, &gi->probe[gi->probe_count])) {
                gi->probe_count++;
            } else if (!gi->probe_bad_line) {
                gi->probe_bad_line = lineno;
            }
        } else if (strcmp(key, "present_gate") == 0) {
            if (!gi->has_present_gate && present_gate_parse(val, gi)) {
                gi->has_present_gate = true;
            } else if (!gi->present_gate_bad_line) {
                gi->present_gate_bad_line = lineno;
            }
        } else if (strcmp(key, "frame_steps") == 0) {
            if (!gi->has_frame_steps && frame_steps_parse(val, gi)) {
                gi->has_frame_steps = true;
            } else if (!gi->frame_steps_bad_line) {
                gi->frame_steps_bad_line = lineno;
            }
        } else if (strcmp(key, "present_gate_keep") == 0) {
            keep_line = keep_line ? keep_line : lineno;
            if ((!o2n_bisect_add_keys(val, gi->present_gate_keep, &gi->present_gate_keep_n,
                                      O2N_PGATE_KEEP_MAX) ||
                 !*val) &&
                !gi->present_gate_keep_bad_line) {
                gi->present_gate_keep_bad_line = lineno;
            }
        } else if (strcmp(key, "scene_gpu_time") == 0) {
            if (!gi->has_scene_gpu_time && scene_gpu_time_parse(val, gi)) {
                gi->has_scene_gpu_time = true;
            } else if (!gi->scene_gpu_time_bad_line) {
                gi->scene_gpu_time_bad_line = lineno;
            }
        } else if (strcmp(key, "probe_if") == 0) {
            if (gi->probe_if_count < O2N_PROBE_MAX &&
                o2n_peek_parse_cond(val, &gi->probe_if[gi->probe_if_count])) {
                gi->probe_if_count++;
            } else if (!gi->probe_if_bad_line) {
                gi->probe_if_bad_line = lineno;
            }
        } else if (strcmp(key, "probe_values") == 0) {
            if (gi->probe_values_count < O2N_PROBE_MAX &&
                o2n_peek_parse_value(val, &gi->probe_values[gi->probe_values_count])) {
                gi->probe_values_count++;
            } else if (!gi->probe_values_bad_line) {
                gi->probe_values_bad_line = lineno;
            }
        } else if (strcmp(key, "stall_samples") == 0) {
            char *end;
            unsigned long a = strtoul(val, &end, 10);
            unsigned long b = end != val && (*end == ' ' || *end == '\t') ? strtoul(end, &end, 10)
                                                                         : 0;
            while (*end == ' ' || *end == '\t') {
                end++;
            }
            if (*end == 0 && a >= 5 && a < b && b <= 3600 && val[0] >= '0' && val[0] <= '9') {
                gi->stall_sample_s[0] = (uint32_t)a;
                gi->stall_sample_s[1] = (uint32_t)b;
            } else if (!gi->stall_samples_bad_line) {
                gi->stall_samples_bad_line = lineno;
            }
        } else if (strcmp(key, "nvn_discard_pool") == 0) {
            char *end;
            unsigned long v = strtoul(val, &end, 10);
            while (*end == ' ' || *end == '\t') {
                end++;
            }
            if (*end == 0 && val[0] >= '1' && val[0] <= '9' && v >= 1 && v <= 7) {
                gi->nvn_discard_pool = (uint32_t)v;
            } else if (!gi->nvn_discard_bad_line) {
                gi->nvn_discard_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_barrier_l2") == 0) {
            static const char *const k_l2[] = {"off", "on", "alternate"};
            int i2 = lookup(val, k_l2, 3);
            if (i2 >= 0) {
                gi->barrier_l2 = (uint32_t)i2;
            } else if (!gi->barrier_l2_bad_line) {
                gi->barrier_l2_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_bind_cache") == 0) {
            static const char *const k_bc[] = {"off", "on", "alternate"};
            int i2 = lookup(val, k_bc, 3);
            if (i2 >= 0) {
                gi->bind_cache = (uint32_t)i2;
            } else if (!gi->bind_cache_bad_line) {
                gi->bind_cache_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_gs_fold") == 0) {
            static const char *const k_gf[] = {"off", "on", "alternate"};
            int i2 = lookup(val, k_gf, 3);
            if (i2 >= 0) {
                gi->gs_fold = (uint32_t)i2;
            } else if (!gi->gs_fold_bad_line) {
                gi->gs_fold_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_subtiling") == 0) {
            if (strcmp(val, "shader") == 0) {
                gi->subtiling = 0;
            } else if (strncmp(val, "0x", 2) == 0 && parse_u64(val, &u) && u && u <= UINT32_MAX) {
                gi->subtiling = (uint32_t)u;
            } else if (!gi->subtiling_bad_line) {
                gi->subtiling_bad_line = lineno;
            }
        } else if (strcmp(key, "lock_spin") == 0) {
            static const char *const k_ls[] = {"off", "on", "alternate"};
            int i2 = lookup(val, k_ls, 3);
            if (i2 >= 0) {
                gi->lock_spin = (uint32_t)i2;
            } else if (!gi->lock_spin_bad_line) {
                gi->lock_spin_bad_line = lineno;
            }
        } else if (strcmp(key, "nvn_command_ask") == 0) {
            static const char *const k_na[] = {"driver", "remember", "spill", "alternate"};
            int i2 = lookup(val, k_na, 4);
            if (i2 >= 0) {
                gi->nvn_command_ask = (uint32_t)i2;
            } else if (!gi->nvn_command_ask_bad_line) {
                gi->nvn_command_ask_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_swapchain_images") == 0) {
            static const char *const k_sci[] = {"game", "2", "3", "4"};
            int i2 = lookup(val, k_sci, 4);
            if (i2 >= 0) {
                gi->swapchain_images = i2 ? (uint32_t)i2 + 1u : 0u;
            } else if (!gi->swapchain_images_bad_line) {
                gi->swapchain_images_bad_line = lineno;
            }
        } else if (strcmp(key, "present_pacing") == 0) {
            static const char *const k_pp[] = {"off", "on"};
            int i2 = lookup(val, k_pp, 2);
            if (i2 >= 0) {
                gi->present_pacing = i2 == 1;
            } else if (!gi->present_pacing_bad_line) {
                gi->present_pacing_bad_line = lineno;
            }
        } else if (strcmp(key, "nvn_command_min") == 0) {
            static const char *const k_nm[] = {"512", "1024", "2048", "4096", "8192", "16384"};
            int i2 = lookup(val, k_nm, 6);
            if (i2 >= 0) {
                gi->nvn_command_min = 512u << i2;
            } else if (!gi->nvn_command_min_bad_line) {
                gi->nvn_command_min_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_clear_skip") == 0) {
            static const char *const k_cs[] = {"on", "off", "alternate"};
            int i2 = lookup(val, k_cs, 3);
            if (i2 >= 0) {
                gi->clear_skip = (uint32_t)i2;
            } else if (!gi->clear_skip_bad_line) {
                gi->clear_skip_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_async_submit") == 0) {
            static const char *const k_as[] = {"on", "off"};
            int i2 = lookup(val, k_as, 2);
            if (i2 >= 0) {
                gi->async_submit_off = (uint32_t)i2;
            } else if (!gi->async_submit_bad_line) {
                gi->async_submit_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_sync_ahead") == 0) {
            static const char *const k_sa[] = {"off", "on", "alternate"};
            int i2 = lookup(val, k_sa, 3);
            if (i2 >= 0) {
                gi->sync_ahead = (uint32_t)i2;
            } else if (!gi->sync_ahead_bad_line) {
                gi->sync_ahead_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_frame_ahead") == 0) {
            static const char *const k_fa[] = {"off", "on", "alternate"};
            int i2 = lookup(val, k_fa, 3);
            if (i2 >= 0) {
                gi->frame_ahead = (uint32_t)i2;
            } else if (!gi->frame_ahead_bad_line) {
                gi->frame_ahead_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_render_condition") == 0) {
            static const char *const k_rc[] = {"on", "off", "alternate"};
            int i2 = lookup(val, k_rc, 3);
            if (i2 >= 0) {
                gi->render_cond = (uint32_t)i2;
            } else if (!gi->render_cond_bad_line) {
                gi->render_cond_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_tiled_cache") == 0) {
            static const char *const k_tc[] = {"off", "on", "alternate"};
            int i2 = lookup(val, k_tc, 3);
            if (i2 >= 0) {
                gi->tiled_cache = (uint32_t)i2;
            } else if (!gi->tiled_cache_bad_line) {
                gi->tiled_cache_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_cached_pools") == 0) {
            static const char *const k_cp[] = {"uncached", "cached"};
            int i2 = lookup(val, k_cp, 2);
            if (i2 >= 0) {
                gi->cached_pools = (uint32_t)i2;
            } else if (!gi->cached_pools_bad_line) {
                gi->cached_pools_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_uncached_pools") == 0) {
            static const char *const k_up[] = {"uncached", "cached"};
            int i2 = lookup(val, k_up, 2);
            if (i2 >= 0) {
                gi->uncached_pools = (uint32_t)i2;
            } else if (!gi->uncached_pools_bad_line) {
                gi->uncached_pools_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_ordered_dither") == 0) {
            static const char *const k_di[] = {"keep", "flat"};
            int i2 = lookup(val, k_di, 2);
            if (i2 >= 0) {
                gi->dither = (uint32_t)i2;
            } else if (!gi->dither_bad_line) {
                gi->dither_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_timestamps") == 0) {
            static const char *const k_ts[] = {"ns", "raw"};
            int i2 = lookup(val, k_ts, 2);
            if (i2 >= 0) {
                gi->timestamps = (uint32_t)i2;
            } else if (!gi->timestamps_bad_line) {
                gi->timestamps_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_bisect") == 0) {
            if (!o2n_bisect_add_keys(val, gi->bisect, &gi->bisect_n, O2N_BISECT_MAX) &&
                !gi->bisect_bad_line) {
                gi->bisect_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_marks") == 0) {
            static const char *const k_mk[] = {"off", "on"};
            int i2 = lookup(val, k_mk, 2);
            if (i2 >= 0) {
                gi->marks = (uint32_t)i2;
            } else if (!gi->marks_bad_line) {
                gi->marks_bad_line = lineno;
            }
        } else if (strcmp(key, "fourth_core") == 0) {
            int i2 = lookup(val, k_fourth_core, 3);
            if (i2 >= 0) {
                gi->fourth_core = (uint32_t)i2;
            } else if (!gi->fourth_core_bad_line) {
                gi->fourth_core_bad_line = lineno;
            }
        } else if (strcmp(key, "frame_generation") == 0) {
            int i2 = lookup(val, k_frame_gen, 3);
            if (i2 >= 0) {
                gi->frame_generation = (uint32_t)i2;
                gi->frame_generation_offered = true;
            } else if (!gi->frame_generation_bad_line) {
                gi->frame_generation_bad_line = lineno;
            }
        } else if (strcmp(key, "frame_generation_flow") == 0) {
            char *end = NULL;
            unsigned long v = strtoul(val, &end, 10);
            if (end && end != val && !*end && v >= 25 && v <= 100) {
                gi->frame_generation_flow = (uint32_t)v;
            } else if (!gi->frame_generation_flow_bad_line) {
                gi->frame_generation_flow_bad_line = lineno;
            }
        } else if (strcmp(key, "frame_generation_target") == 0) {
            if (strcmp(val, "60") == 0 || strcmp(val, "30") == 0) {
                gi->frame_generation_target = val[0] == '6' ? 60u : 30u;
            } else if (strcmp(val, "auto") == 0) {
                gi->frame_generation_target = O2N_FG_TARGET_AUTO;
            } else if (!gi->frame_generation_target_bad_line) {
                gi->frame_generation_target_bad_line = lineno;
            }
        } else if (strcmp(key, "frame_generation_ahead") == 0) {
            static const char *const k_fga[] = {"off", "on", "alternate"};
            int i2 = lookup(val, k_fga, 3);
            if (i2 >= 0) {
                gi->frame_generation_ahead = (uint32_t)i2;
            } else if (!gi->frame_generation_ahead_bad_line) {
                gi->frame_generation_ahead_bad_line = lineno;
            }
        } else if (strcmp(key, "frame_generation_delay") == 0) {
            static const char *const k_fgd[] = {"off", "on"};
            int i2 = lookup(val, k_fgd, 2);
            if (i2 >= 0) {
                gi->frame_generation_delay = i2 == 1;
            } else if (!gi->frame_generation_delay_bad_line) {
                gi->frame_generation_delay_bad_line = lineno;
            }
        } else if (strcmp(key, "frame_generation_pace") == 0) {
            static const char *const k_fgp[] = {"off", "on", "alternate"};
            int i2 = lookup(val, k_fgp, 3);
            if (i2 >= 0) {
                gi->frame_generation_pace = (uint32_t)i2;
            } else if (!gi->frame_generation_pace_bad_line) {
                gi->frame_generation_pace_bad_line = lineno;
            }
        } else if (strcmp(key, "frame_generation_ui") == 0) {
            static const char *const k_fgu[] = {"off", "on", "alternate"};
            int i2 = lookup(val, k_fgu, 3);
            if (i2 >= 0) {
                gi->frame_generation_ui = (uint32_t)i2;
            } else if (!gi->frame_generation_ui_bad_line) {
                gi->frame_generation_ui_bad_line = lineno;
            }
        } else if (strcmp(key, "frame_generation_ui_shader") == 0) {
            uint64_t k = 0;
            const char *e;
            if (gi->frame_generation_ui_shader_count < O2N_FG_UI_SHADERS &&
                parse_key16(val, &k, &e) && *e == 0) {
                gi->frame_generation_ui_shader[gi->frame_generation_ui_shader_count++] = k;
            } else if (!gi->frame_generation_ui_shader_bad_line) {
                gi->frame_generation_ui_shader_bad_line = lineno;
            }
        } else if (strcmp(key, "frame_generation_ui_draw") == 0) {
            uint64_t k = 0;
            const char *e;
            if (gi->frame_generation_ui_draw_count < O2N_FG_UI_DRAWS &&
                parse_key16(val, &k, &e) && *e == 0) {
                gi->frame_generation_ui_draw[gi->frame_generation_ui_draw_count++] = k;
            } else if (!gi->frame_generation_ui_draw_bad_line) {
                gi->frame_generation_ui_draw_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_passthrough_test") == 0) {
            static const char *const k_pt[] = {"off", "on"};
            int i2 = lookup(val, k_pt, 2);
            if (i2 >= 0) {
                gi->passthrough_test = (uint32_t)i2;
            } else if (!gi->passthrough_test_bad_line) {
                gi->passthrough_test_bad_line = lineno;
            }
        } else if (strcmp(key, "zalias_probe") == 0) {
            static const char *const k_zp[] = {"off", "on"};
            int i2 = lookup(val, k_zp, 2);
            if (i2 >= 0) {
                gi->zalias_probe = (uint32_t)i2;
            } else if (!gi->zalias_probe_bad_line) {
                gi->zalias_probe_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_present_wait") == 0) {
            static const char *const k_pw[] = {"service", "game", "display", "alternate"};
            int i2 = lookup(val, k_pw, 4);
            if (i2 >= 0) {
                gi->present_wait = (uint32_t)i2;
            } else if (!gi->present_wait_bad_line) {
                gi->present_wait_bad_line = lineno;
            }
        } else if (strcmp(key, "picture_pack") == 0) {
            static const char *const k_pp[] = {"off", "on"};
            int i2 = lookup(val, k_pp, 2);
            if (i2 >= 0) {
                gi->picture_pack = (uint32_t)i2;
            } else if (!gi->picture_pack_bad_line) {
                gi->picture_pack_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_readback") == 0) {
            static const char *const k_rb[] = {"off", "on"};
            int i2 = lookup(val, k_rb, 2);
            if (i2 >= 0) {
                gi->readback = (uint32_t)i2;
            } else if (!gi->readback_bad_line) {
                gi->readback_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_copy_check") == 0) {
            static const char *const k_cc[] = {"off", "on"};
            int i2 = lookup(val, k_cc, 2);
            if (i2 >= 0) {
                gi->copy_check = (uint32_t)i2;
            } else if (!gi->copy_check_bad_line) {
                gi->copy_check_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_frame_wait") == 0) {
            static const char *const k_fw[] = {"off", "count", "on"};
            int i2 = lookup(val, k_fw, 3);
            if (i2 >= 0) {
                gi->frame_wait = (uint32_t)i2;
            } else if (!gi->frame_wait_bad_line) {
                gi->frame_wait_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_block_reuse") == 0) {
            static const char *const k_br[] = {"off", "on"};
            int i2 = lookup(val, k_br, 2);
            if (i2 >= 0) {
                gi->block_reuse = (uint32_t)i2;
            } else if (!gi->block_reuse_bad_line) {
                gi->block_reuse_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_serialize") == 0) {
            static const char *const k_ser[] = {"off", "lists", "calls", "queues", "kick", "own"};
            int i2 = lookup(val, k_ser, 6);
            if (i2 >= 0) {
                gi->serialize = (uint32_t)i2;
            } else if (!gi->serialize_bad_line) {
                gi->serialize_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_zcull") == 0) {
            static const char *const k_zc[] = {"all", "main", "off"};
            int i2 = lookup(val, k_zc, 3);
            if (i2 >= 0) {
                gi->zcull = (uint32_t)i2;
            } else if (!gi->zcull_bad_line) {
                gi->zcull_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_target_barrier") == 0) {
            static const char *const k_tb[] = {"on", "off", "alternate"};
            int i2 = lookup(val, k_tb, 3);
            if (i2 >= 0) {
                gi->target_barrier = (uint32_t)i2;
            } else if (!gi->target_barrier_bad_line) {
                gi->target_barrier_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_l2_wait") == 0) {
            static const char *const k_l2w[] = {"off", "barriers", "lists"};
            int i2 = lookup(val, k_l2w, 3);
            if (i2 >= 0) {
                gi->l2_wait = i2 == 2 ? 3u : (uint32_t)i2;
            } else if (!gi->l2_wait_bad_line) {
                gi->l2_wait_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_list_split") == 0) {
            static const char *const k_ls[] = {"on", "off"};
            int i2 = lookup(val, k_ls, 2);
            if (i2 >= 0) {
                gi->list_split_off = (uint32_t)i2;
            } else if (!gi->list_split_bad_line) {
                gi->list_split_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_dry_fence") == 0) {
            static const char *const k_df[] = {"on", "off"};
            int i2 = lookup(val, k_df, 2);
            if (i2 >= 0) {
                gi->dry_fence_off = (uint32_t)i2;
            } else if (!gi->dry_fence_bad_line) {
                gi->dry_fence_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_replay_rare") == 0) {
            static const char *const k_rr[] = {"on", "off"};
            int i2 = lookup(val, k_rr, 2);
            if (i2 >= 0) {
                gi->replay_rare_off = (uint32_t)i2;
            } else if (!gi->replay_rare_bad_line) {
                gi->replay_rare_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_kick_split") == 0) {
            static const char *const k_ks[] = {"off", "on"};
            int i2 = lookup(val, k_ks, 2);
            if (i2 >= 0) {
                gi->kick_split_on = (uint32_t)i2;
            } else if (!gi->kick_split_bad_line) {
                gi->kick_split_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_skip") == 0) {
            if (!o2n_bisect_add_keys(val, gi->skip, &gi->skip_n, 64) && !gi->skip_bad_line) {
                gi->skip_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_bisect_ms") == 0) {
            char *end = NULL;
            unsigned long v = strtoul(val, &end, 10);
            if (end && end != val && !*end && v >= 100 && v <= 60000) {
                gi->bisect_ms = (uint32_t)v;
            } else if (!gi->bisect_bad_line) {
                gi->bisect_bad_line = lineno;
            }
        } else if (strcmp(key, "dynamic") == 0) {
            int on = lookup(val, k_onoff, 2);
            if (on >= 0) {
                gi->dynamic_off = on == 0;
            } else if (!gi->dynamic_bad_line) {
                gi->dynamic_bad_line = lineno;
            }
        } else if (strcmp(key, "texture_size") == 0) {
            uint32_t ts = 0;
            if (parse_texture_size(val, &ts)) {
                gi->texture_size = ts;
            } else if (!gi->texture_size_bad_line) {
                gi->texture_size_bad_line = lineno;
            }
        } else if (strcmp(key, "render") == 0) {
            uint16_t w = 0, h = 0;
            if (parse_wxh(val, &w, &h)) {
                gi->render_w = w;
                gi->render_h = h;
            } else if (!gi->render_bad_line) {
                gi->render_bad_line = lineno;
            }
        } else if (strcmp(key, "dynamic_floor") == 0) {
            uint16_t w = 0, h = 0;
            if (parse_wxh(val, &w, &h)) {
                gi->floor_w = w;
                gi->floor_h = h;
            } else if (!gi->floor_bad_line) {
                gi->floor_bad_line = lineno;
            }
        } else if (strcmp(key, "gpu_max_anisotropy") == 0) {
            /* [@<option>] 1|2|4|8|16: with an option, only while it is on. */
            static const char *const k_aniso[] = {"1", "2", "4", "8", "16"};
            uint32_t k = 0;
            bool ref_ok = true;
            if (*val == '@') {
                size_t n = word_len(val + 1);
                k = option_ref(gi, val + 1, n);
                ref_ok = k != 0;
                val = trim(val + 1 + n);
            }
            int i2 = ref_ok ? lookup(val, k_aniso, 5) : -1;
            if (i2 >= 0 && k) {
                gi->max_aniso_opt[k - 1] = (uint8_t)(1u << i2);
            } else if (i2 >= 0) {
                gi->max_aniso = 1u << i2;
            } else if (!gi->max_aniso_bad_line) {
                gi->max_aniso_bad_line = lineno;
            }
        } else if (strcmp(key, "note") == 0) {
            /* note = <option> <text>, once per option declared above. */
            size_t n = word_len(val);
            uint32_t k = option_ref(gi, val, n);
            const char *text = trim(val + n);
            if (k && *text && strlen(text) < O2N_OPTION_NOTE_MAX && !gi->option[k - 1].note[0]) {
                o2n_strlcpy(gi->option[k - 1].note, text, O2N_OPTION_NOTE_MAX);
            } else if (!gi->option_bad_line) {
                gi->option_bad_line = lineno;
            }
        } else if (strcmp(key, "upscale") == 0) {
            /* upscale = <group> [<value>], once: a group with a member
               declared above, and "<group>:<value>" declared above. */
            size_t n = word_len(val);
            bool known = false;
            for (uint32_t k = 0; k < gi->option_count; k++) {
                size_t g = o2n_option_group_len(gi->option[k].name);
                known |= g && g == n && strncmp(gi->option[k].name, val, n) == 0;
            }
            const char *pv = val + n;
            while (*pv == ' ' || *pv == '\t') {
                pv++;
            }
            size_t m = word_len(pv);
            char plain[O2N_OPTION_NAME_MAX] = "";
            bool plain_ok = true;
            if (m) {
                plain_ok = n + 1 + m < O2N_OPTION_NAME_MAX && !pv[m];
                if (plain_ok) {
                    o2n_snprintf(plain, sizeof(plain), "%.*s:%.*s", (int)n, val, (int)m, pv);
                    plain_ok = option_ref(gi, plain, strlen(plain)) != 0;
                }
            }
            if (known && (m ? plain_ok : !val[n]) && !gi->upscale_group[0]) {
                memcpy(gi->upscale_group, val, n);
                gi->upscale_group[n] = 0;
                memcpy(gi->upscale_plain, plain, sizeof(plain));
            } else if (!gi->option_bad_line) {
                gi->option_bad_line = lineno;
            }
        } else if (strcmp(key, "scene_upscale") == 0) {
            /* scene_upscale = on | window, once. */
            bool win = strcmp(val, "window") == 0;
            if ((win || strcmp(val, "on") == 0) && !gi->scene_upscale) {
                gi->scene_upscale = true;
                gi->window_copy = win;
            } else if (!gi->option_bad_line) {
                gi->option_bad_line = lineno;
            }
        } else if (strcmp(key, "upscale_always") == 0) {
            /* upscale_always = on, once. */
            if (strcmp(val, "on") == 0 && !gi->upscale_always) {
                gi->upscale_always = true;
            } else if (!gi->option_bad_line) {
                gi->option_bad_line = lineno;
            }
        } else if (strcmp(key, "scene_fxaa") == 0) {
            /* scene_fxaa = [@<option>] on, once. */
            uint32_t k = 0;
            bool ref_ok = true;
            if (*val == '@') {
                size_t n = word_len(val + 1);
                k = option_ref(gi, val + 1, n);
                ref_ok = k != 0;
                val = trim(val + 1 + n);
            }
            if (ref_ok && strcmp(val, "on") == 0 && !gi->scene_fxaa) {
                gi->scene_fxaa = true;
                gi->scene_fxaa_opt = k;
            } else if (!gi->scene_fxaa_bad_line) {
                gi->scene_fxaa_bad_line = lineno;
            }
        } else if (strcmp(key, "caller_priority") == 0) {
            static const char *const k_pr[] = {"current", "own"};
            int i2 = lookup(val, k_pr, 2);
            if (i2 >= 0) {
                gi->caller_prio_own = (uint32_t)i2;
            } else if (!gi->caller_prio_bad_line) {
                gi->caller_prio_bad_line = lineno;
            }
        } else if (strcmp(key, "spin_sleep") == 0) {
            static const char *const k_sl[] = {"off", "on"};
            int i2 = lookup(val, k_sl, 2);
            if (i2 >= 0) {
                gi->spin_sleep = (uint32_t)i2;
            } else if (!gi->spin_sleep_bad_line) {
                gi->spin_sleep_bad_line = lineno;
            }
        } else if (strcmp(key, "heap_free") == 0) {
            O2nPatch p;
            const bool first = !gi->has_heap_free && !gi->heap_free_off;
            if (first && strcmp(val, "off") == 0) {
                gi->heap_free_off = true;
            } else if (first && o2n_patch_parse_entry(val, &p) && !o2n_patch_is_nro(p.module)) {
                gi->heap_free = p;
                gi->has_heap_free = true;
            } else if (!gi->heap_free_bad_line) {
                gi->heap_free_bad_line = lineno;
            }
        } else if (strcmp(key, "shader_swap") == 0) {
            if (gi->shader_swap_count < O2N_SHADER_SWAP_MAX &&
                parse_shader_swap(gi, val, &gi->shader_swap[gi->shader_swap_count])) {
                gi->shader_swap_count++;
            } else if (!gi->shader_swap_bad_line) {
                gi->shader_swap_bad_line = lineno;
            }
        } else if (strcmp(key, "shader_depth_off") == 0) {
            if (gi->shader_depth_off_count < O2N_SHADER_DEPTH_OFF_MAX &&
                parse_shader_depth_off(gi, val,
                                       &gi->shader_depth_off[gi->shader_depth_off_count])) {
                gi->shader_depth_off_count++;
            } else if (!gi->shader_depth_off_bad_line) {
                gi->shader_depth_off_bad_line = lineno;
            }
        } else if (strcmp(key, "stall_dump") == 0) {
            if (gi->stall_dump_count < O2N_PEEK_MAX &&
                o2n_peek_parse(val, &gi->stall_dump[gi->stall_dump_count])) {
                gi->stall_dump_count++;
            } else if (!gi->stall_dump_bad_line) {
                gi->stall_dump_bad_line = lineno;
            }
        }
    }
    fclose(f);
    if (gi->present_gate_keep_n && !gi->has_present_gate && !gi->present_gate_keep_bad_line) {
        gi->present_gate_keep_bad_line = keep_line; /* keys for a gate that is not there */
    }
    return gi->title_id != 0;
}

bool o2n_option_choice_gone(const O2nGameInfo *gi, const O2nConfig *cfg, const char *name)
{
    for (uint32_t i = 0; cfg && i < cfg->option_count; i++) {
        const char *c = cfg->option_name[i];
        if (cfg->option_on[i] && o2n_option_same_group(c, name) &&
            !option_ref(gi, c, strlen(c))) {
            return true;
        }
    }
    return false;
}

bool o2n_option_on(const O2nGameInfo *gi, const O2nConfig *cfg, uint32_t k, bool *chosen)
{
    if (chosen) {
        *chosen = false;
    }
    if (k >= gi->option_count) {
        return false;
    }
    const char *name = gi->option[k].name;
    size_t ug = strlen(gi->upscale_group);
    if (ug && o2n_option_group_len(name) == ug && strncmp(name, gi->upscale_group, ug) == 0) {
        /* The upscale group follows the upscaling setting; with none, the
           plain member (or no member) is on. */
        if (chosen) {
            *chosen = cfg && cfg->upscaling[0];
        }
        int m = o2n_upscaling_member(gi, cfg);
        if (m < 0 && gi->upscale_plain[0]) {
            m = (int)option_ref(gi, gi->upscale_plain, strlen(gi->upscale_plain)) - 1;
        }
        return m == (int)k;
    }
    if (o2n_option_group_len(name)) {
        /* A group: the player's choice for any member decides the group (the
           first member chosen on, in game.ini order; none: the game's own
           code); without one, or with one the game no longer has, the
           member that is on by default. */
        bool decided = false, gone = o2n_option_choice_gone(gi, cfg, name);
        int on = -1;
        for (uint32_t m = 0; !gone && m < gi->option_count; m++) {
            if (m != k && !o2n_option_same_group(gi->option[m].name, name)) {
                continue;
            }
            for (uint32_t i = 0; cfg && i < cfg->option_count; i++) {
                if (strcmp(cfg->option_name[i], gi->option[m].name) == 0) {
                    decided = true;
                    if (cfg->option_on[i] && on < 0) {
                        on = (int)m;
                    }
                }
            }
        }
        if (decided) {
            if (chosen) {
                *chosen = true;
            }
            return on == (int)k;
        }
        return gi->option[k].default_on;
    }
    for (uint32_t i = 0; cfg && i < cfg->option_count; i++) {
        if (strcmp(cfg->option_name[i], name) == 0) {
            if (chosen) {
                *chosen = true;
            }
            return cfg->option_on[i];
        }
    }
    return gi->option[k].default_on;
}

/* The render sizes on offer before the size_step grid picks from them. */
static const O2nSize k_render_sizes[O2N_RENDER_SIZE_MAX] = {
    {1280, 720}, {1152, 648}, {1024, 576}, {960, 540}, {864, 486}, {768, 432},
    {704, 396},  {640, 360},  {576, 324},  {512, 288}, {448, 252}, {416, 234},
};

uint32_t o2n_render_sizes(const O2nGameInfo *gi, O2nSize *out, uint32_t cap)
{
    uint32_t sw = gi->scene_step_w, sh = gi->scene_step_h, n = 0;
    for (uint32_t i = 0; i < O2N_RENDER_SIZE_MAX && n < cap; i++) {
        uint32_t dw = O2N_OUTPUT_WIDTH - k_render_sizes[i].w;
        uint32_t dh = O2N_OUTPUT_HEIGHT - k_render_sizes[i].h;
        if (i == 0 || (sw && sh && dw % sw == 0 && dh % sh == 0 && dw / sw == dh / sh)) {
            out[n++] = k_render_sizes[i];
        }
    }
    return n;
}

uint32_t o2n_render_size_index(const O2nGameInfo *gi, uint32_t w, uint32_t h)
{
    O2nSize list[O2N_RENDER_SIZE_MAX];
    uint32_t n = o2n_render_sizes(gi, list, O2N_RENDER_SIZE_MAX);
    for (uint32_t i = 0; i < n; i++) {
        if (list[i].w <= w && list[i].h <= h) {
            return i;
        }
    }
    return n - 1;
}

int o2n_upscaling_member(const O2nGameInfo *gi, const O2nConfig *cfg)
{
    if (!cfg || !cfg->upscaling[0] || !gi->upscale_group[0]) {
        return -1;
    }
    char name[2 * O2N_OPTION_NAME_MAX];
    o2n_snprintf(name, sizeof(name), "%s:%s", gi->upscale_group, cfg->upscaling);
    return (int)option_ref(gi, name, strlen(name)) - 1;
}

uint32_t o2n_present_upscale(const O2nGameInfo *gi, const O2nConfig *cfg)
{
    if (!cfg || gi->upscale_group[0]) {
        return O2N_UP_NONE;
    }
    return o2n_up_from_name(cfg->upscaling);
}

uint32_t o2n_scene_upscale(const O2nGameInfo *gi, const O2nConfig *cfg)
{
    if (!gi->scene_upscale || o2n_upscaling_member(gi, cfg) < 0) {
        return O2N_UP_NONE;
    }
    return o2n_up_from_name(cfg->upscaling);
}

bool o2n_scene_fxaa(const O2nGameInfo *gi, const O2nConfig *cfg)
{
    if (!gi->scene_fxaa) {
        return false;
    }
    return !gi->scene_fxaa_opt || o2n_option_on(gi, cfg, gi->scene_fxaa_opt - 1, NULL);
}

bool o2n_scene_dynamic(const O2nGameInfo *gi)
{
    if (gi->has_scene_gpu_time) {
        return true;
    }
    for (uint32_t i = 0; i < gi->scene_site_count; i++) {
        if (gi->scene_site[i].mode == O2N_SCENE_DYN || gi->scene_site[i].ranks ||
            gi->scene_site[i].mode == O2N_SCENE_LIVE) {
            return true;
        }
    }
    return false;
}

bool o2n_scene_live(const O2nGameInfo *gi)
{
    for (uint32_t i = 0; i < gi->scene_site_count; i++) {
        if (gi->scene_site[i].mode == O2N_SCENE_LIVE) {
            return true;
        }
    }
    return false;
}

bool o2n_scene_interval(const O2nGameInfo *gi)
{
    for (uint32_t i = 0; i < gi->scene_site_count; i++) {
        if (gi->scene_site[i].mode == O2N_SCENE_INTERVAL) {
            return true;
        }
    }
    return false;
}

bool o2n_scene_limit(const O2nGameInfo *gi)
{
    for (uint32_t i = 0; i < gi->scene_site_count; i++) {
        if (gi->scene_site[i].mode == O2N_SCENE_LIMIT) {
            return true;
        }
    }
    return false;
}

static uint64_t g_live_addr;

void o2n_scene_set_live_addr(uint64_t addr)
{
    g_live_addr = addr;
}

bool o2n_scene_choice(const O2nGameInfo *gi, const O2nConfig *cfg, O2nSceneChoice *choice)
{
    memset(choice, 0, sizeof(*choice));
    if (!gi->scene_site_count) {
        return false;
    }
    O2nConfig def;
    if (!cfg) {
        o2n_config_defaults(&def);
        o2n_config_game_defaults(&def, gi);
        cfg = &def;
    }
    O2nSize list[O2N_RENDER_SIZE_MAX];
    uint32_t n = o2n_render_sizes(gi, list, O2N_RENDER_SIZE_MAX);
    uint32_t ri = o2n_render_size_index(gi, cfg->render_w, cfg->render_h);
    choice->on = true;
    choice->rw = list[ri].w;
    choice->rh = list[ri].h;
    /* An upscaler upscales the scene to the full picture; without one the
       picture is the render size, which the runtime stretches to the
       screen. The game's buffers are made for the picture. A game that
       always upscales (upscale_always) draws the whole picture at the
       render size, its scene below that. */
    choice->upscaler = o2n_upscaling_member(gi, cfg) >= 0;
    bool full = choice->upscaler && !gi->upscale_always;
    choice->pw = full ? list[0].w : choice->rw;
    choice->ph = full ? list[0].h : choice->rh;
    choice->cap = gi->scene_step_w ? (uint16_t)((choice->pw - choice->rw) / gi->scene_step_w) : 0;
    choice->steps = choice->cap;
    choice->fw = choice->rw;
    choice->fh = choice->rh;
    /* Dynamic resolution needs a frame rate to aim for (the fps limit) and
       a floor below the render size. */
    choice->fps = (uint16_t)cfg->fps_limit;
    choice->aim = gi->scene_aim ? gi->scene_aim : 100;
    choice->fps_budget = (float)choice->fps * 100.0f / (float)choice->aim;
    uint32_t fi = o2n_render_size_index(gi, cfg->floor_w, cfg->floor_h);
    if (fi == 0 && n > 1) {
        fi = 1; /* the floor is never the largest size */
    }
    if (cfg->dynamic && choice->fps && fi > ri && o2n_scene_dynamic(gi)) {
        choice->dyn = true;
        choice->fw = list[fi].w;
        choice->fh = list[fi].h;
        choice->steps = (uint16_t)((choice->pw - choice->fw) / gi->scene_step_w);
    }
    return true;
}

int o2n_patch_plan(const O2nGameInfo *gi, const O2nConfig *cfg, O2nSceneChoice *choice,
                   O2nPatch *out, uint32_t cap, uint32_t *scene_words, char *err, size_t errsz)
{
    memset(choice, 0, sizeof(*choice));
    *scene_words = 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < gi->patch_count; i++) {
        const O2nPatch *p = &gi->patch[i];
        if (p->option && !o2n_option_on(gi, cfg, p->option - 1u, NULL)) {
            continue;
        }
        if (n >= cap) {
            o2n_snprintf(err, errsz, "patch %s+0x%x: no room for it (%u words)", p->module,
                         p->offset, cap);
            return -1;
        }
        out[n++] = *p;
    }
    int ns = o2n_scene_patches(gi, cfg, choice, out + n, cap - n, err, errsz);
    if (ns < 0) {
        return -1;
    }
    n += (uint32_t)ns;
    *scene_words = (uint32_t)ns;
    for (uint32_t i = 0; i < n; i++) {
        for (uint32_t j = i + 1; j < n; j++) {
            if (out[i].offset == out[j].offset && strcmp(out[i].module, out[j].module) == 0) {
                o2n_snprintf(err, errsz, "%s+0x%x is patched twice (by '%s' and '%s')",
                             out[i].module, out[i].offset, out[i].note, out[j].note);
                return -1;
            }
        }
    }
    return (int)n;
}

int o2n_scene_patches(const O2nGameInfo *gi, const O2nConfig *cfg, O2nSceneChoice *choice,
                      O2nPatch *out, uint32_t cap, char *err, size_t errsz)
{
    if (!o2n_scene_choice(gi, cfg, choice)) {
        return 0;
    }
    uint32_t n = 0;
    for (uint32_t i = 0; i < gi->scene_site_count; i++) {
        const O2nSceneSite *st = &gi->scene_site[i];
        if ((st->mode == O2N_SCENE_DYN || st->mode == O2N_SCENE_FPS ||
             st->mode == O2N_SCENE_FLOOR) &&
            !choice->dyn) {
            continue; /* the game's own word while the size is fixed */
        }
        if (n >= cap) {
            o2n_snprintf(err, errsz, "scene_size %s+0x%x: no room for it (%u word(s) left)",
                         st->site.module, st->site.offset, cap);
            return -1;
        }
        O2nPatch p = st->site;
        p.option = 0;
        if (st->mode == O2N_SCENE_LIVE) {
            /* The live scene size's address, half by half. */
            p.new_word = (uint32_t)(g_live_addr >> (st->half ? 32 : 0));
            out[n++] = p;
            continue;
        }
        if (st->mode == O2N_SCENE_FLOOR) {
            /* The floor as a fraction of the render size, the most the
               game's controller grows the scene to. Without an upscaler the
               picture is the render size; with one, the game scales its
               controller's sizes by the render size over the picture
               (scene_size lines), so the floor keeps its own size. */
            float f = (float)choice->fw / (float)choice->rw;
            uint32_t bits;
            memcpy(&bits, &f, 4);
            uint32_t v = st->half ? bits >> 16 : bits & 0xffffu;
            p.new_word = (p.new_word & ~(0xffffu << 5)) | (v << 5);
            out[n++] = p;
            continue;
        }
        if (st->mode != O2N_SCENE_FIXED && st->mode != O2N_SCENE_DYN) {
            uint32_t v, steps = choice->steps, cap = choice->cap;
            if (st->mode == O2N_SCENE_FPS) {
                v = choice->fps;
            } else if (st->mode == O2N_SCENE_INTERVAL) {
                v = choice->fps ? (60u + choice->fps - 1u) / choice->fps : 1u;
            } else if (st->mode == O2N_SCENE_LIMIT) {
                v = choice->fps ? choice->fps : 60u;
            } else {
                /* Handheld and docked sites both take the picture. */
                v = st->height ? choice->ph : choice->pw;
            }
            if (st->ranks) {
                /* From the render size (the cap), rank/ranks of the way down
                   to the floor, rounded to whole steps. */
                uint32_t k = cap + (2 * (steps - cap) * st->rank + st->ranks) / (2u * st->ranks);
                v -= k * (st->height ? gi->scene_step_h : gi->scene_step_w);
            }
            if (st->as_float && p.new_word == 0) {
                float f = st->mode == O2N_SCENE_FPS ? choice->fps_budget : (float)v;
                memcpy(&p.new_word, &f, 4);
                out[n++] = p;
                continue;
            }
            if (p.new_word == 0) {
                p.new_word = v;
                out[n++] = p;
                continue;
            }
            if (st->as_float) {
                float f = (float)v;
                uint32_t bits;
                memcpy(&bits, &f, 4);
                if (st->mode == O2N_SCENE_FPS) {
                    /* A movz holds the float's high 16 bits: the budget
                       rounds toward 0, a frame rate a little lower (with
                       scene_aim 90 at 30 fps: 33.25, 90.2% of a frame). */
                    f = choice->fps_budget;
                    memcpy(&bits, &f, 4);
                    bits &= ~0xffffu;
                }
                if (bits & 0xffff) {
                    o2n_snprintf(err, errsz,
                                 "scene_size %s+0x%x: %u.0 is not a float one movz can load "
                                 "(its low 16 bits are not 0)",
                                 st->site.module, st->site.offset, v);
                    return -1;
                }
                v = bits >> 16;
            }
            p.new_word = (p.new_word & ~(0xffffu << 5)) | (v << 5);
        }
        out[n++] = p;
    }
    return (int)n;
}
