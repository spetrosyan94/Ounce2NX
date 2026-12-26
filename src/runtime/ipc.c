#include "o2n/ipc.h"
#ifdef __SWITCH__
#include <switch/kernel/svc.h>
#endif

#include "o2n/config.h"
#include "o2n/dlc.h"
#include "o2n/iface.h"
#include "o2n/log.h"
#include "o2n/spin.h"
#include "o2n/util.h"

#define MAGIC_SFCI 0x49434653u
#define MAGIC_SFCO 0x4F434653u

/* o2n_ipc_buffers; inputs: only what the game sends (X and A). */
static int walk_buffers(const void *msg, size_t cap, bool inputs,
                        void (*fn)(void *ctx, uint64_t addr, uint64_t size), void *ctx)
{
    const uint8_t *b = (const uint8_t *)msg;
    if (cap < 8) {
        return -1;
    }
    uint32_t h0 = o2n_rd32(b), h1 = o2n_rd32(b + 4);
    unsigned n_x = (h0 >> 16) & 15, n_abw = ((h0 >> 20) & 15) + ((h0 >> 24) & 15) + ((h0 >> 28) & 15);
    unsigned n_data = h1 & 0x3FF, c_mode = (h1 >> 10) & 15;
    unsigned n_c = c_mode < 2 ? 0 : c_mode == 2 ? 1 : c_mode - 2;
    size_t off = 8;
    int n = 0;
    if (h1 >> 31) {
        if (off + 4 > cap) {
            return -1;
        }
        uint32_t sh = o2n_rd32(b + off);
        off += 4 + ((sh & 1) ? 8 : 0) + 4 * (((sh >> 1) & 15) + ((sh >> 5) & 15));
    }
    for (unsigned k = 0; k < n_x; k++, off += 8) {
        if (off + 8 > cap) {
            return -1;
        }
        uint32_t w0 = o2n_rd32(b + off), w1 = o2n_rd32(b + off + 4);
        uint64_t addr = (uint64_t)w1 | ((uint64_t)((w0 >> 12) & 0xF) << 32) |
                        ((uint64_t)((w0 >> 6) & 0x3F) << 36);
        uint64_t size = w0 >> 16;
        if (size) {
            fn(ctx, addr, size);
            n++;
        }
    }
    for (unsigned k = 0; k < n_abw; k++, off += 12) {
        if (off + 12 > cap) {
            return -1;
        }
        uint32_t w0 = o2n_rd32(b + off), w1 = o2n_rd32(b + off + 4), w2 = o2n_rd32(b + off + 8);
        uint64_t addr = (uint64_t)w1 | ((uint64_t)((w2 >> 28) & 0xF) << 32) |
                        ((uint64_t)((w2 >> 2) & 0x3FFFFF) << 36);
        uint64_t size = (uint64_t)w0 | ((uint64_t)((w2 >> 24) & 0xF) << 32);
        if (size && (!inputs || k < ((h0 >> 20) & 15))) {
            fn(ctx, addr, size);
            n++;
        }
    }
    if (inputs) {
        return n;
    }
    off += (size_t)n_data * 4;
    for (unsigned k = 0; k < n_c; k++, off += 8) {
        if (off + 8 > cap) {
            return -1;
        }
        uint32_t w0 = o2n_rd32(b + off), w1 = o2n_rd32(b + off + 4);
        uint64_t addr = (uint64_t)w0 | ((uint64_t)(w1 & 0xFFFF) << 32);
        uint64_t size = w1 >> 16;
        if (size) {
            fn(ctx, addr, size);
            n++;
        }
    }
    return n;
}

int o2n_ipc_buffers(const void *msg, size_t cap,
                    void (*fn)(void *ctx, uint64_t addr, uint64_t size), void *ctx)
{
    return walk_buffers(msg, cap, false, fn, ctx);
}

int o2n_ipc_parse(const void *msg, size_t cap, int mode, O2nIpcMsg *m)
{
    const uint8_t *base = (const uint8_t *)msg;
    o2n_memset(m, 0, sizeof(*m));
    if (cap < 8) {
        return -1;
    }
    uint32_t h0 = o2n_rd32(base), h1 = o2n_rd32(base + 4);
    m->type = h0 & 0xFFFF;
    unsigned n_stat = (h0 >> 16) & 15, n_send = (h0 >> 20) & 15;
    unsigned n_recv = (h0 >> 24) & 15, n_exch = (h0 >> 28) & 15;
    unsigned n_data = h1 & 0x3FF;
    bool special = (h1 >> 31) != 0;
    size_t off = 8;
    if (special) {
        if (off + 4 > cap) {
            return -1;
        }
        uint32_t sh = o2n_rd32(base + off);
        off += 4;
        m->send_pid = sh & 1;
        m->num_copy = (sh >> 1) & 15;
        m->num_move = (sh >> 5) & 15;
        if (m->send_pid) {
            off += 8;
        }
        unsigned nh = m->num_copy + m->num_move;
        if (off + nh * 4 > cap) {
            return -1;
        }
        for (unsigned k = 0; k < nh && k < O2N_IPC_MAX_HANDLES; k++) {
            m->handles[k] = o2n_rd32(base + off + k * 4);
        }
        off += nh * 4;
    }
    m->num_recv = n_recv;
    if (n_recv) {
        size_t b = off + n_stat * 8 + n_send * 12;
        if (b + 12 > cap) {
            return -1;
        }
        uint32_t w0 = o2n_rd32(base + b), w1 = o2n_rd32(base + b + 4);
        uint32_t w2 = o2n_rd32(base + b + 8);
        m->recv_mode = (uint8_t)(w2 & 3);
        m->recv_addr = (uint64_t)w1 | ((uint64_t)((w2 >> 28) & 0xF) << 32) |
                       ((uint64_t)((w2 >> 2) & 0x3FFFFF) << 36);
        m->recv_size = (uint64_t)w0 | ((uint64_t)((w2 >> 24) & 0xF) << 32);
    }
    off += n_stat * 8 + (n_send + n_recv + n_exch) * 12;
    size_t end = off + n_data * 4;
    if (end > cap) {
        return -1;
    }

    m->tipc = mode == O2N_IPC_RESPONSE_TIPC || (mode == O2N_IPC_REQUEST && m->type >= 16);
    if (m->tipc) {
        m->cmd = mode == O2N_IPC_REQUEST ? m->type - 16 : 0;
        m->payload = base + off;
        m->payload_size = end - off;
        if (mode != O2N_IPC_REQUEST) {
            if (m->payload_size < 4) {
                return -1;
            }
            m->result = o2n_rd32(m->payload);
            m->payload += 4;
            m->payload_size -= 4;
        }
        return 0;
    }

    /* CMIF: the raw data starts at the first 16-byte boundary in the data words. */
    size_t a = O2N_ALIGN_UP(off, 16);
    uint32_t want = mode == O2N_IPC_REQUEST ? MAGIC_SFCI : MAGIC_SFCO;
    if (mode == O2N_IPC_REQUEST) {
        m->control = m->type == 5 || m->type == 7;
    }
    if (a + 16 <= end && o2n_rd32(base + a) == want) {
        /* plain session */
    } else if (a + 32 <= end && o2n_rd32(base + a + 16) == want) {
        m->domain = true;
        if (mode == O2N_IPC_REQUEST) {
            m->domain_cmd = base[a];
            m->object_id = o2n_rd32(base + a + 4);
            /* Input object IDs follow the domain payload (data_size bytes,
               counted from the CMIF header). */
            m->num_in_objects = base[a + 1];
            m->domain_data_size = (uint16_t)(o2n_rd32(base + a) >> 16);
            size_t io = a + 16 + m->domain_data_size;
            for (unsigned k = 0; k < m->num_in_objects && k < 4; k++) {
                if (io + 4 * (k + 1) <= end) {
                    m->in_objects[k] = o2n_rd32(base + io + 4 * k);
                }
            }
        } else {
            m->num_out_objects = o2n_rd32(base + a);
        }
        a += 16;
    } else if (mode == O2N_IPC_REQUEST && a + 16 <= end && base[a] == 2) {
        /* Domain Close: domain header only. */
        m->domain = true;
        m->domain_cmd = 2;
        m->object_id = o2n_rd32(base + a + 4);
        return 0;
    } else {
        return 0;
    }
    m->cmif = true;
    if (mode == O2N_IPC_REQUEST) {
        m->cmd = o2n_rd32(base + a + 8);
    } else {
        m->result = o2n_rd32(base + a + 8);
    }
    m->payload = base + a + 16;
    m->payload_size = end - (a + 16);
    return 0;
}

/* --- trace state --------------------------------------------------------- */

#define SESS_MAX 512
#define KEY_MAX 4096 /* power of two */

typedef struct {
    uint32_t handle; /* 0 = free */
    char name[O2N_IPC_NAME_MAX];
    /* Domain token, 0 if the session is not a domain. A clone of a domain
       session (CloneCurrentObject) shares its domain and object IDs, so a
       game may use the root object on any of the clones. */
    uint32_t domain;
    /* SESS_AUD: the game's "aud:u" session (and its clones), SESS_RO: its
       "ldr:ro" session (and clones). The runtime answers their CMIF
       commands (the aud:u bridge and ldr:ro, below). SESS_PL: its "pl:u"
       session (and clones), whose Switch 2 commands are answered here.
       SESS_FS: its "fsp-srv" session, whose clones it shares (fs_clone).
       SESS_AOC: its "aoc:u" session (and clones) while DLC is served
       (aoc_command). */
    uint8_t kind;
    /* SESS_FS: game references to this session beyond the first, one per
       clone the runtime answered with the same handle. Closing one of them
       drops a reference; only the last close reaches the kernel. */
    uint16_t aliases;
} Sess;

enum { SESS_PLAIN = 0, SESS_AUD, SESS_RO, SESS_PL, SESS_FS, SESS_AOC, SESS_CHAT };

/* Domain objects whose interface is known: roots of known services, the
   objects known getters returned, and the runtime's local objects. Keyed by
   domain token; local objects (unique IDs) by ID alone. */
#define OBJ_MAX 256
typedef struct {
    uint32_t domain; /* 0 = free */
    uint32_t id;
    uint8_t iface;
    uint8_t image; /* a local IStorage: the RomFS image it reads (O2nIpcCall.image) */
} Obj;

/* (interface, command) pairs whose local answer or classification was logged */
#define SEEN_MAX 128

#define KEY_LABEL 40
typedef struct {
    uint64_t key; /* 0 = free */
    uint32_t calls;
    uint32_t fails;
    uint32_t streak;
    uint32_t mark;          /* calls at the last o2n_ipc_log_busiest */
    char label[KEY_LABEL];  /* session[.object] command, for that line */
} Key;

static O2nSpin g_lock = O2N_SPIN_INIT;
static Sess g_sess[SESS_MAX];
static Key g_keys[KEY_MAX];
static uint32_t g_key_count;
static uint64_t g_calls, g_failures;
static uint32_t g_xlate_logged; /* bit per k_xlate entry: first use logged */
static Obj g_objs[OBJ_MAX];
static uint32_t g_local_next;
static uint32_t g_domain_next;
static uint32_t g_seen[SEEN_MAX];
static uint32_t g_seen_count;
static uint32_t g_dumped;
static uint8_t g_dump_req[64];
static uint32_t g_gfx_notify; /* SetGraphicsScaleChangedNotificationEnabled */
static const O2nIpcRomStorage *g_rom;
static uint32_t g_rom_reads_logged;
/* The DLC served (o2n_ipc_set_dlc), NULL while none is. Reads of each
   DLC's image logged, and its 202 opens. */
static const O2nDlcSet *g_dlc;
static uint32_t g_dlc_reads_logged[O2N_DLC_MAX];
static uint32_t g_dlc_opens_logged[O2N_DLC_MAX];
#define DLC_LOGS 4u /* reads and opens logged per DLC */

void o2n_ipc_set_rom_storage(const O2nIpcRomStorage *rs)
{
    __atomic_store_n(&g_rom, rs, __ATOMIC_RELEASE);
}

/* A packed title (o2n_ipc_set_title_romfs). */
static bool g_title_romfs;

void o2n_ipc_set_title_romfs(bool on)
{
    __atomic_store_n(&g_title_romfs, on, __ATOMIC_RELEASE);
}

void o2n_ipc_set_dlc(const O2nDlcSet *s)
{
    for (uint32_t k = 0; k < O2N_DLC_MAX; k++) {
        g_dlc_reads_logged[k] = 0;
        g_dlc_opens_logged[k] = 0;
    }
    __atomic_store_n(&g_dlc, s && s->count ? s : NULL, __ATOMIC_RELEASE);
}

static const O2nDlcSet *dlc_served(void)
{
    return __atomic_load_n(&g_dlc, __ATOMIC_ACQUIRE);
}

static char g_lang[8];
static uint32_t g_lang_logged;

void o2n_ipc_set_language(const char *code)
{
    o2n_memset(g_lang, 0, sizeof(g_lang));
    for (size_t i = 0; code && code[i] && i < sizeof(g_lang) - 1; i++) {
        g_lang[i] = code[i];
    }
    g_lang_logged = 0;
}

/* GetDesiredLanguage's reply: a LanguageCode, 8 bytes of text, NUL-padded.
   The console's answer depends on its system language; the language setting
   (the settings app's Language row, else game.ini's) replaces it. */
static void desired_language(uint8_t *p)
{
    char got[9];
    for (int i = 0; i < 8; i++) {
        got[i] = p[i] >= 0x20 && p[i] < 0x7F ? (char)p[i] : (p[i] ? '?' : 0);
    }
    got[8] = 0;
    bool first = __atomic_exchange_n(&g_lang_logged, 1, __ATOMIC_RELAXED) == 0;
    if (g_lang[0]) {
        o2n_memset(p, 0, 8);
        for (int i = 0; i < 7 && g_lang[i]; i++) {
            p[i] = (uint8_t)g_lang[i];
        }
    }
    if (first) {
        if (g_lang[0]) {
            O2N_INFO("ipc: GetDesiredLanguage: the console answers \"%s\"; the game is told "
                     "\"%s\" (language)",
                     got, g_lang);
        } else {
            O2N_INFO("ipc: GetDesiredLanguage: the console answers \"%s\"", got);
        }
    }
}

static void opus_reset(void);
static void opus_close(uint32_t handle);

void o2n_ipc_reset(void)
{
    o2n_spin_lock(&g_lock);
    o2n_memset(g_sess, 0, sizeof(g_sess));
    o2n_memset(g_keys, 0, sizeof(g_keys));
    g_key_count = 0;
    g_xlate_logged = 0;
    o2n_memset(g_objs, 0, sizeof(g_objs));
    opus_reset();
    g_local_next = 0;
    g_domain_next = 0;
    g_seen_count = 0;
    g_dumped = 0;
    g_calls = g_failures = 0;
    o2n_spin_unlock(&g_lock);
}

static Sess *find_locked(uint32_t handle)
{
    for (unsigned k = 0; k < SESS_MAX; k++) {
        if (g_sess[k].handle == handle) {
            return &g_sess[k];
        }
    }
    return NULL;
}

static bool name_handle(uint32_t handle, const char *name, uint8_t kind)
{
    if (!handle) {
        return false;
    }
    o2n_spin_lock(&g_lock);
    Sess *s = find_locked(handle);
    if (!s) {
        s = find_locked(0);
    }
    if (s) {
        s->handle = handle;
        s->domain = 0;
        s->kind = kind;
        s->aliases = 0;
        o2n_strlcpy(s->name, name, sizeof(s->name));
    }
    o2n_spin_unlock(&g_lock);
    return s != NULL;
}

void o2n_ipc_name_handle(uint32_t handle, const char *name)
{
    name_handle(handle, name, SESS_PLAIN);
}

static void sess_set_kind(uint32_t handle, uint8_t kind)
{
    o2n_spin_lock(&g_lock);
    Sess *s = handle ? find_locked(handle) : NULL;
    if (s) {
        s->kind = kind;
    }
    o2n_spin_unlock(&g_lock);
}

static uint8_t sess_kind(uint32_t handle)
{
    o2n_spin_lock(&g_lock);
    const Sess *s = handle ? find_locked(handle) : NULL;
    uint8_t kind = s ? s->kind : SESS_PLAIN;
    o2n_spin_unlock(&g_lock);
    return kind;
}

/* Adds a game reference to the session; false if it is not known or the
   count is full. *count gets the references beyond the first. */
static bool sess_alias_add(uint32_t handle, uint32_t *count)
{
    bool ok = false;
    o2n_spin_lock(&g_lock);
    Sess *s = handle ? find_locked(handle) : NULL;
    if (s && s->aliases < 0xFFFF) {
        s->aliases++;
        *count = s->aliases;
        ok = true;
    }
    o2n_spin_unlock(&g_lock);
    return ok;
}

static uint32_t sess_aliases(uint32_t handle)
{
    o2n_spin_lock(&g_lock);
    const Sess *s = handle ? find_locked(handle) : NULL;
    uint32_t n = s ? s->aliases : 0;
    o2n_spin_unlock(&g_lock);
    return n;
}

bool o2n_ipc_release_alias(uint32_t handle)
{
    bool released = false;
    o2n_spin_lock(&g_lock);
    Sess *s = handle ? find_locked(handle) : NULL;
    if (s && s->aliases) {
        s->aliases--;
        released = true;
    }
    o2n_spin_unlock(&g_lock);
    return released;
}

/* The game's sm session (ConnectToNamedPort "sm:"), or 0. */
static uint32_t sm_handle(void)
{
    uint32_t h = 0;
    o2n_spin_lock(&g_lock);
    for (unsigned k = 0; k < SESS_MAX && !h; k++) {
        if (g_sess[k].handle && o2n_strcmp(g_sess[k].name, "sm:") == 0) {
            h = g_sess[k].handle;
        }
    }
    o2n_spin_unlock(&g_lock);
    return h;
}

static uint32_t domain_of_locked(uint32_t handle)
{
    const Sess *s = handle ? find_locked(handle) : NULL;
    return s ? s->domain : 0;
}

/* The session became a domain: give it a token (once). Returns it. */
static uint32_t domain_make(uint32_t handle)
{
    o2n_spin_lock(&g_lock);
    Sess *s = find_locked(handle);
    if (!s) {
        s = find_locked(0);
        if (s) {
            s->handle = handle;
            o2n_snprintf(s->name, sizeof(s->name), "h%x", handle);
        }
    }
    if (s && !s->domain) {
        s->domain = ++g_domain_next;
    }
    uint32_t d = s ? s->domain : 0;
    o2n_spin_unlock(&g_lock);
    return d;
}

/* A clone of parent: same domain. */
static void domain_share(uint32_t parent, uint32_t clone)
{
    o2n_spin_lock(&g_lock);
    uint32_t d = domain_of_locked(parent);
    Sess *s = find_locked(clone);
    if (s && d) {
        s->domain = d;
    }
    o2n_spin_unlock(&g_lock);
}

/* --- domain objects -------------------------------------------------------- */

static bool is_local_id(uint32_t id)
{
    return id > O2N_IPC_LOCAL_ID_BASE && id - O2N_IPC_LOCAL_ID_BASE <= 0xFFFFu;
}

static Obj *obj_find_locked(uint32_t domain, uint32_t id)
{
    bool local = is_local_id(id);
    for (unsigned k = 0; k < OBJ_MAX; k++) {
        if (g_objs[k].domain && g_objs[k].id == id && (local || g_objs[k].domain == domain)) {
            return &g_objs[k];
        }
    }
    return NULL;
}

/* A new ID for a local object. The count wraps after 0xFFFF IDs: one that
   a live object still holds is passed over, so two objects never share an
   ID (a game may keep its RomFS storage open while it opens and closes DLC
   storages many times). */
static uint32_t local_id_new(void)
{
    uint32_t id = 0;
    for (uint32_t tries = 0; tries <= 0xFFFFu; tries++) {
        uint32_t n = __atomic_add_fetch(&g_local_next, 1, __ATOMIC_RELAXED);
        id = O2N_IPC_LOCAL_ID_BASE + (n & 0xFFFFu ? n & 0xFFFFu : 1);
        o2n_spin_lock(&g_lock);
        bool live = obj_find_locked(0, id) != NULL;
        o2n_spin_unlock(&g_lock);
        if (!live) {
            break;
        }
    }
    return id;
}

static Obj *obj_free_locked(void)
{
    for (unsigned k = 0; k < OBJ_MAX; k++) {
        if (!g_objs[k].domain) {
            return &g_objs[k];
        }
    }
    return NULL;
}

/* Records the interface of object id on the session's domain (and, for a
   local IStorage, the image it reads). */
static void obj_set_image(uint32_t handle, uint32_t id, O2nIface iface, uint8_t image)
{
    if (!handle || iface == O2N_IF_NONE) {
        return;
    }
    o2n_spin_lock(&g_lock);
    uint32_t d = domain_of_locked(handle);
    Obj *o = d ? obj_find_locked(d, id) : NULL;
    if (d && !o) {
        o = obj_free_locked();
    }
    if (o) {
        o->domain = d;
        o->id = id;
        o->iface = (uint8_t)iface;
        o->image = image;
    }
    o2n_spin_unlock(&g_lock);
    if (d && !o) {
        O2N_ERR("ipc: object table full; object %u (%s) is not followed", id,
                o2n_iface_name(iface));
    }
}

static void obj_set(uint32_t handle, uint32_t id, O2nIface iface)
{
    obj_set_image(handle, id, iface, 0);
}

static O2nIface obj_iface(uint32_t handle, uint32_t id, uint8_t *image)
{
    o2n_spin_lock(&g_lock);
    Obj *o = obj_find_locked(domain_of_locked(handle), id);
    O2nIface k = o ? (O2nIface)o->iface : O2N_IF_NONE;
    *image = o ? o->image : 0;
    o2n_spin_unlock(&g_lock);
    return k;
}

static void obj_del(uint32_t handle, uint32_t id)
{
    o2n_spin_lock(&g_lock);
    Obj *o = obj_find_locked(domain_of_locked(handle), id);
    if (o) {
        o->domain = 0;
        o->id = 0;
    }
    o2n_spin_unlock(&g_lock);
}

/* The session is gone: its domain's objects go with the last session that
   shares the domain. */
static void obj_forget_locked(uint32_t handle)
{
    uint32_t d = domain_of_locked(handle);
    if (!d) {
        return;
    }
    for (unsigned k = 0; k < SESS_MAX; k++) {
        if (g_sess[k].handle && g_sess[k].handle != handle && g_sess[k].domain == d) {
            return;
        }
    }
    for (unsigned k = 0; k < OBJ_MAX; k++) {
        if (g_objs[k].domain == d) {
            g_objs[k].domain = 0;
            g_objs[k].id = 0;
        }
    }
}

bool o2n_ipc_find_object(O2nIface iface, uint32_t *handle, uint32_t *object_id)
{
    bool ok = false;
    o2n_spin_lock(&g_lock);
    for (unsigned k = 0; k < OBJ_MAX && !ok; k++) {
        const Obj *o = &g_objs[k];
        if (!o->domain || o->iface != (uint8_t)iface || is_local_id(o->id)) {
            continue;
        }
        for (unsigned j = 0; j < SESS_MAX; j++) {
            if (g_sess[j].handle && g_sess[j].domain == o->domain) {
                *handle = g_sess[j].handle;
                *object_id = o->id;
                ok = true;
                break;
            }
        }
    }
    o2n_spin_unlock(&g_lock);
    return ok;
}

/* True the first time for this (interface, command, what) triple. */
static bool first_seen(O2nIface iface, uint32_t cmd, uint32_t what)
{
    uint32_t key = ((uint32_t)iface << 24) | (what << 20) | (cmd & 0xFFFFFu);
    bool first = true;
    o2n_spin_lock(&g_lock);
    for (uint32_t k = 0; k < g_seen_count; k++) {
        if (g_seen[k] == key) {
            first = false;
            break;
        }
    }
    if (first && g_seen_count < SEEN_MAX) {
        g_seen[g_seen_count++] = key;
    }
    o2n_spin_unlock(&g_lock);
    return first;
}

/* --- Switch 2 commands ----------------------------------------------------- */

/* Switch 2 commands with a Switch 1 equivalent under another command ID.
   Each entry says where the mapping comes from. */
typedef struct {
    O2nIface iface;
    uint32_t from, to;
    const char *what;
} Xlate;

static const Xlate k_xlate[] = {
    /* Switch 2 OpenApplicationProxy2 takes one more u32 (0) before the
       Switch 1 command 0's arguments (u64 reserved, pid, process handle):
       switchbrew, and the SDK's nn::am::InitializeApplicationInterfaces.
       Switch 1 command 0 accepts the longer argument block. */
    {O2N_IF_AM_SERVICE, 10, 0, "OpenApplicationProxy2"},
};

/* Switch 2 argument values with a different Switch 1 value: a u32 at
   `offset` in the arguments of command `cmd`. */
typedef struct {
    O2nIface iface;
    uint32_t cmd;
    uint32_t offset;
    uint32_t from, to;
    const char *what;
} Xarg;

static const Xarg k_xarg[] = {
    /* (Library applet IDs: applet_id_s1.) SetCpuBoostMode. The Switch 2
       SDK's nn::oe::SetCpuBoostMode(FastLoad) sends 2: its
       nn::applet::SetCpuBoostMode accepts only 0 and 2. Switch 1 am rejects
       2 with 128-506, and the SDK aborts on that. Switch 1's FastLoad (boost
       the CPU) is 1, as libnx names it (ApmCpuBoostMode_FastLoad). Its 2 is
       a power-saving mode. */
    {O2N_IF_AM_COMMON_STATE, 66, 0, 2, 0, "P119 SetCpuBoostMode FastLoad to normal"},
};

static uint32_t g_xarg_logged; /* bit per k_xarg entry */
static void (*g_boost_hook)(bool on); /* o2n_ipc_set_boost_hook */

/* The Switch 2 audio entry. The Switch 2 SDK opens every audio interface
   through one service, "aud:u" (nn::audio::CreateUserClientSessionByHipc),
   which a Switch 1 does not have; sm makes a request for it wait for ever.
   Its session is plain CMIF, and its commands each return one session
   (sdk+0x1c31a4: a request without a domain header, the object taken from
   the reply's move handles):
     0  IAudioInManager        (nn::audio::ListAudioIns)
     1  IAudioOutManager       (ListAudioOuts, OpenAudioOut)
     2  IAudioRendererManager  (CreateAudioRendererManager: the audio device
                                calls, renderers)
     3  spatial downmix        (SetSpatialDownmixOutputMode)
   The callers in the game's SDK show which command each uses. 0 to 2 are
   the roots of the Switch 1 services audin:u, audout:u and audren:u, which
   the runtime opens and hands out; the Switch 2 SDK then talks to them
   directly (Eden's Switch 2 notes serve 1 and 2 the same way). 3 has no
   Switch 1 service and is answered with an error. The game's own aud:u
   handle is a real session (sm is asked for audout:u in its place) that
   only ever carries control requests; its CMIF commands are answered
   here. */
static const char *const k_aud_children[] = {"audin:u", "audout:u", "audren:u"};
static uint32_t g_aud_logged; /* bit per command */

static void sm_rename(O2nIpcCall *c, void *msg, size_t cap)
{
    O2nIpcMsg m;
    if (o2n_ipc_parse(msg, cap, O2N_IPC_REQUEST, &m) != 0 || !m.payload || m.payload_size < 8) {
        return;
    }
    uint8_t *name = (uint8_t *)msg + (m.payload - (const uint8_t *)msg);
    o2n_memcpy(name, "audout:u", 8);
    c->aud_open = true;
    if (!(__atomic_fetch_or(&g_aud_logged, 0x80000000u, __ATOMIC_RELAXED) & 0x80000000u)) {
        O2N_INFO("ipc sm: \"aud:u\" is the Switch 2 audio entry, which a Switch 1 lacks; "
                 "asking for \"audout:u\" in its place (the runtime answers aud:u's commands)");
    }
}

static void aud_revision(O2nIpcCall *c, void *msg, size_t cap);
static void caps_save(O2nIpcCall *c, void *msg, size_t cap);

/* Library applet IDs. The Switch 2 SDK asks for the Switch 1 library
   applets by new IDs: 0x01000000 plus the Switch 1 ID (libnx AppletId), and
   0x01020011 for the keyboard (nn::swkbd::ShowKeyboard; the modeless
   keyboard asks for 0x01010011). In the Switch 2 SDK, each creator's
   applet is the Switch 1 one of the same number: 0x0A parental
   authentication, 0x0B amiibo settings, 0x0C the controller applets, 0x0D
   data erase, 0x0E nn::err::ShowError, 0x10 the user selector, 0x12 the Mii
   editor, 0x13 the web page, 0x14 the shop, 0x15 the album, 0x17 the
   offline page, 0x18 the lobby page (Switch 1 login share, which libnx's
   lobby page uses too), 0x1A My Page. The user selector's modes 13 to 16
   ask for 0x22, 0x50, 0x51 and 0x52, the IDs a recent Switch 1 SDK's
   selector uses for those modes. Its other IDs go out unchanged: a Switch 1 SDK
   creates something else for the same call (the share page 0x37 and the
   offline pages 0x32 and 0x33, which it opens as 0x18 and 0x17) or nothing
   at all (0x24, 0x25, 0x28, save data backup 0x01010025 and 0x01020025,
   the modeless keyboard 0x01010011, the chat applets 0x010X0065). The
   reference HLE maps 0x01020011 and 0x0100000C (FromNx2AppletId). Switch 1
   am creates 0x01020011, but the applet then ends abnormally (GetResult
   2128-0035) and the SDK aborts. Created as 0x11, the keyboard works. The
   other applets get the Switch 2 SDK's arguments unchanged (the error
   applet's argument has the Switch 1 layout: a 0x20-byte header and
   result). */
static uint32_t applet_id_s1(uint32_t id)
{
    if (id == 0x01020011u) {
        return 0x11u;
    }
    if ((id & 0xFFFFFF00u) != 0x01000000u) {
        return id;
    }
    uint32_t s1 = id & 0xFFu;
    if ((s1 >= 0x0Au && s1 <= 0x1Au) || s1 == 0x22u || (s1 >= 0x50u && s1 <= 0x52u)) {
        return s1;
    }
    return id;
}

static uint64_t g_applet_xlated; /* bit per Switch 1 ID (0x50..0x52 at bits 0x30..0x32) */

/* CreateLibraryApplet (0) and CreateLibraryAppletEx (3) start with the ID. */
static void applet_id_xlate(O2nIpcCall *c, void *msg, size_t cap)
{
    O2nIpcMsg m;
    if (c->iface != O2N_IF_AM_APPLET_CREATOR || (c->req.cmd != 0 && c->req.cmd != 3) ||
        o2n_ipc_parse(msg, cap, O2N_IPC_REQUEST, &m) != 0 || !m.cmif || !m.payload ||
        m.payload_size < 4) {
        return;
    }
    uint8_t *arg = (uint8_t *)msg + (m.payload - (const uint8_t *)msg);
    uint32_t id = o2n_rd32(arg), to = applet_id_s1(id);
    if (to == id) {
        return;
    }
    o2n_wr32(arg, to);
    c->arg_changed = true;
    uint64_t bit = 1ull << (to >= 0x50u ? to - 0x20u : to);
    if (!(__atomic_fetch_or(&g_applet_xlated, bit, __ATOMIC_RELAXED) & bit)) {
        O2N_INFO("ipc %s %s %u: Switch 2 library applet ID 0x%x sent as Switch 1 0x%x", c->name,
                 o2n_iface_name(c->iface), c->req.cmd, id, to);
    }
}

int o2n_ipc_translate(O2nIpcCall *c, void *msg, size_t cap)
{
    if (c->sm_get && o2n_strcmp(c->sm_name, "aud:u") == 0) {
        sm_rename(c, msg, cap);
        return -1;
    }
    aud_revision(c, msg, cap);
    caps_save(c, msg, cap);
    if (!c->parsed || !c->req.cmif || c->req.control || c->req.tipc || !c->req.domain ||
        c->req.domain_cmd != 1) {
        return -1;
    }
    int ret = -1;
    O2nIpcMsg m;
    bool have = false;
    for (unsigned k = 0; k < sizeof(k_xlate) / sizeof(k_xlate[0]); k++) {
        const Xlate *x = &k_xlate[k];
        if (c->req.cmd != x->from || c->iface != x->iface) {
            continue;
        }
        if (o2n_ipc_parse(msg, cap, O2N_IPC_REQUEST, &m) != 0 || !m.cmif || !m.payload) {
            return -1;
        }
        have = true;
        uint8_t *cmd = (uint8_t *)msg + (m.payload - (const uint8_t *)msg) - 8;
        o2n_wr32(cmd, x->to);
        c->sent_as = (int32_t)x->to;
        uint32_t bit = 1u << (k & 31);
        if (!(__atomic_fetch_or(&g_xlate_logged, bit, __ATOMIC_RELAXED) & bit)) {
            O2N_INFO("ipc %s %s: Switch 2 %s (command %u) sent as Switch 1 command %u", c->name,
                     o2n_iface_name(x->iface), x->what, x->from, x->to);
        }
        ret = (int)k;
        break;
    }
    applet_id_xlate(c, msg, cap);
    for (unsigned k = 0; k < sizeof(k_xarg) / sizeof(k_xarg[0]); k++) {
        const Xarg *x = &k_xarg[k];
        if (c->req.cmd != x->cmd || c->iface != x->iface) {
            continue;
        }
        if (!have && (o2n_ipc_parse(msg, cap, O2N_IPC_REQUEST, &m) != 0 || !m.cmif ||
                      !m.payload)) {
            return ret;
        }
        have = true;
        if (x->offset + 4 > m.payload_size) {
            continue;
        }
        uint8_t *arg = (uint8_t *)msg + (m.payload - (const uint8_t *)msg) + x->offset;
        uint32_t v = o2n_rd32(arg);
        if (x->iface == O2N_IF_AM_COMMON_STATE && x->cmd == 66 && g_boost_hook) {
            /* SetCpuBoostMode: 0 off, 2 FastLoad (the Switch 2 SDK sends
               no other value). */
            g_boost_hook(v != 0);
        }
        if (v != x->from) {
            continue;
        }
        o2n_wr32(arg, x->to);
        c->arg_changed = true;
        uint32_t bit = 1u << (k & 31);
        if (!(__atomic_fetch_or(&g_xarg_logged, bit, __ATOMIC_RELAXED) & bit)) {
            O2N_INFO("ipc %s %s %u: Switch 2 %s 0x%x sent as Switch 1 0x%x", c->name,
                     o2n_iface_name(x->iface), x->cmd, x->what, x->from, x->to);
        }
    }
    return ret;
}

void o2n_ipc_forget(uint32_t handle)
{
    if (!handle) {
        return;
    }
    o2n_spin_lock(&g_lock);
    obj_forget_locked(handle);
    Sess *s = find_locked(handle);
    if (s) {
        s->handle = 0;
        s->domain = 0;
        s->kind = SESS_PLAIN;
        s->aliases = 0;
    }
    o2n_spin_unlock(&g_lock);
    opus_close(handle);
}

uint32_t o2n_ipc_take_all(uint32_t *out, uint32_t max)
{
    uint32_t n = 0;
    o2n_spin_lock(&g_lock);
    for (unsigned k = 0; k < SESS_MAX && n < max; k++) {
        if (g_sess[k].handle) {
            out[n++] = g_sess[k].handle;
            g_sess[k].handle = 0;
            g_sess[k].domain = 0;
            g_sess[k].kind = SESS_PLAIN;
            g_sess[k].aliases = 0;
        }
    }
    o2n_memset(g_objs, 0, sizeof(g_objs));
    o2n_spin_unlock(&g_lock);
    return n;
}

void o2n_ipc_handle_name(uint32_t handle, char *out, size_t outsz)
{
    o2n_spin_lock(&g_lock);
    Sess *s = handle ? find_locked(handle) : NULL;
    if (s) {
        o2n_strlcpy(out, s->name, outsz);
    } else {
        o2n_snprintf(out, outsz, "h%x", handle);
    }
    o2n_spin_unlock(&g_lock);
}

static uint64_t key_of(const char *name, const O2nIpcMsg *req)
{
    uint64_t h = 0xCBF29CE484222325ULL;
    for (const char *p = name; *p; p++) {
        h = (h ^ (uint8_t)*p) * 0x100000001B3ULL;
    }
    uint32_t parts[4] = {req->domain ? req->object_id : 0xFFFFFFFFu, req->cmd,
                         (req->tipc ? 1u : 0u) | (req->control ? 2u : 0u), req->type};
    for (unsigned k = 0; k < 4; k++) {
        for (unsigned b = 0; b < 4; b++) {
            h = (h ^ ((parts[k] >> (b * 8)) & 0xFF)) * 0x100000001B3ULL;
        }
    }
    return h ? h : 1;
}

/* Counts the call; returns the counts before this call. */
static void count(uint64_t key, const O2nIpcCall *c, bool fail, uint32_t *calls, uint32_t *fails,
                  uint32_t *streak)
{
    o2n_spin_lock(&g_lock);
    g_calls++;
    g_failures += fail;
    *calls = *fails = *streak = 0;
    for (uint32_t k = 0; k < KEY_MAX; k++) {
        Key *e = &g_keys[(key + k) & (KEY_MAX - 1)];
        if (e->key == key || e->key == 0) {
            if (e->key == 0) {
                if (g_key_count >= KEY_MAX * 3 / 4) {
                    break; /* table full: treat as already seen */
                }
                e->key = key;
                g_key_count++;
                if (c->req.domain) {
                    o2n_snprintf(e->label, sizeof(e->label), "%s.%u %s%u", c->name,
                                 c->req.object_id, c->req.tipc ? "tipc " : "", c->req.cmd);
                } else {
                    o2n_snprintf(e->label, sizeof(e->label), "%s %s%u", c->name,
                                 c->req.tipc ? "tipc " : c->req.control ? "control " : "",
                                 c->req.cmd);
                }
            }
            *calls = e->calls++;
            *fails = e->fails;
            e->fails += fail;
            e->streak = fail ? e->streak + 1 : 0;
            *streak = e->streak;
            o2n_spin_unlock(&g_lock);
            return;
        }
    }
    *calls = *fails = 0xFFFFFFFFu;
    o2n_spin_unlock(&g_lock);
}

void o2n_ipc_stats(uint32_t *keys, uint64_t *calls, uint64_t *failures)
{
    o2n_spin_lock(&g_lock);
    *keys = g_key_count;
    *calls = g_calls;
    *failures = g_failures;
    o2n_spin_unlock(&g_lock);
}

void o2n_ipc_log_busiest(void)
{
    struct {
        char label[KEY_LABEL];
        uint32_t n;
    } top[3] = {{"", 0}, {"", 0}, {"", 0}};
    uint32_t total = 0;
    o2n_spin_lock(&g_lock);
    for (uint32_t k = 0; k < KEY_MAX; k++) {
        Key *e = &g_keys[k];
        if (!e->key) {
            continue;
        }
        uint32_t d = e->calls - e->mark;
        e->mark = e->calls;
        total += d;
        for (int i = 0; i < 3; i++) {
            if (d > top[i].n) {
                for (int j = 2; j > i; j--) {
                    top[j] = top[j - 1];
                }
                o2n_strlcpy(top[i].label, e->label, sizeof(top[i].label));
                top[i].n = d;
                break;
            }
        }
    }
    o2n_spin_unlock(&g_lock);
    if (!total) {
        O2N_INFO("ipc: no calls since the last status line");
        return;
    }
    O2N_INFO("ipc: %u calls since the last status line; busiest: %s x%u, %s x%u, %s x%u", total,
             top[0].label, top[0].n, top[1].n ? top[1].label : "-", top[1].n,
             top[2].n ? top[2].label : "-", top[2].n);
}

/* --- library applets ------------------------------------------------------ */

/* Every library applet the game starts, with its arguments and its result,
   whatever the trace settings. An applet that fails makes the SDK abort
   (nn::swkbd::ShowKeyboard does on an abnormal exit), and the log then has
   to say which applet it was and what it was given. */
#define APPLET_LINES 96u /* lines at most */
#define APPLET_DUMP 64u  /* bytes of each storage access shown */

static bool (*g_readable)(uint64_t addr, uint64_t size);
static bool (*g_writable)(uint64_t addr, uint64_t size);
static uint32_t g_applet_lines;
static uint32_t g_applet_id; /* the applet created last */

void o2n_ipc_set_readable(bool (*fn)(uint64_t addr, uint64_t size))
{
    g_readable = fn;
}

void o2n_ipc_set_writable(bool (*fn)(uint64_t addr, uint64_t size))
{
    g_writable = fn;
}

/* Audio renderer revisions. The Switch 2 SDK's renderer revision is "REv"
   and a digit (nn::audio::common::GetCurrentRevision: 0x3f764552, "REv?"),
   and its own GetRevisionNumber and CheckValidRevision give "REv"+n and
   "REV"+n the same number n (1 to 15), so both gate the same features. A
   Switch 1's audren:u knows only "REV"+n: GetWorkBufferSize with "REv?"
   returns 0xc0299 (audio, description 1537) and the SDK aborts on it. The
   revision goes out in four words, each rewritten here from "REv" to "REV"
   (only that form, the digit kept):
   - IAudioRendererManager (the audren:u root) commands 0, 1 and 3
     (OpenAudioRenderer, GetWorkBufferSize, OpenAudioRendererForManual-
     Execution) start with the 0x34-byte renderer parameter, its revision at
     +0x30 (the SDK's GetAudioRendererWorkBufferSize copies it there);
   - IAudioRenderer (audren:u:0 and audren:u:3, the objects those open)
     commands 4 and 10, RequestUpdate and RequestUpdateAuto (the same
     request, its buffers passed either way): the update the game sends,
     its one input buffer, starts with a 0x40-byte header, its revision
     first, then the behaviour section, which starts with the revision too
     (RequestUpdateAudioRenderer,
     BehaviorManager::UpdateInParameter). That buffer is the game's: it is
     changed in place, and the SDK writes it anew for every update. */
#define AUD_REV_MASK 0x00FFFFFFu
#define AUD_REV_S2 0x00764552u /* "REv" */
#define AUD_REV_S1 0x00564552u /* "REV" */
#define AUD_PARAM_REV 0x30u
#define AUD_UPDATE_HEADER 0x40u

static uint32_t g_aud_rev_logged; /* 1: parameter, 2: update, 4: update not writable */

static bool aud_rev_fix(uint8_t *p)
{
    uint32_t w = o2n_rd32(p);
    if ((w & AUD_REV_MASK) != AUD_REV_S2) {
        return false;
    }
    o2n_wr32(p, (w & ~AUD_REV_MASK) | AUD_REV_S1);
    return true;
}

static void aud_rev_log(const O2nIpcCall *c, uint32_t bit, const char *where, uint32_t rev)
{
    if (!(__atomic_fetch_or(&g_aud_rev_logged, bit, __ATOMIC_RELAXED) & bit)) {
        O2N_INFO("ipc %s command %u: the Switch 2 audio renderer revision \"REv%c\" in %s sent "
                 "as \"REV%c\", the Switch 1 form of the same revision",
                 c->name, c->req.cmd, (char)(rev >> 24), where, (char)(rev >> 24));
    }
}

typedef struct {
    O2nIpcCall *c;
    bool changed;
} AudUpdate;

/* Audio memory pools. The update's memory pool section follows the header
   and the behaviour section (their sizes are the header's second and third
   words); each pool takes 0x20 bytes: its address, its size and its state.
   For a pool the game asks to attach (state 4, RequestAttach) the service
   maps the memory for the audio DSP, a device mapping, which the kernel
   refuses unless every page of it is mapped already
   (KPageTableBase::LockForMapDeviceAddressSpace). Lazy memory the game has
   not touched is not mapped, so the attach fails and the pool stays
   unattached, with no error for the update. A game waiting for the pool's
   state to read attached then sends updates forever (for example a large
   wave buffer with its sounds loaded only at its start). So such a pool is
   mapped before the update goes out. Once attached, the kernel marks it
   shared with a device, and reclaims leave it alone (reclaim.c, plain). A
   reclaim that takes pages back before the service maps them fails that
   one attach. The next update asks again and the pool is mapped again. */
#define AUD_POOL_BYTES 0x20u
#define AUD_POOL_REQUEST_ATTACH 4u
#define AUD_POOL_LOGS 8u

static uint32_t (*g_commit)(uint64_t addr, uint64_t size);
static uint32_t g_aud_pool_logs;

void o2n_ipc_set_commit(uint32_t (*fn)(uint64_t addr, uint64_t size))
{
    g_commit = fn;
}

static void aud_pools(const AudUpdate *u, uint64_t addr, uint64_t size)
{
    if (!g_commit || !g_readable || !g_readable(addr, AUD_UPDATE_HEADER)) {
        return;
    }
    const uint8_t *p = (const uint8_t *)(uintptr_t)addr;
    uint64_t at = AUD_UPDATE_HEADER + (uint64_t)o2n_rd32(p + 4);
    uint64_t bytes = o2n_rd32(p + 8);
    if (!bytes || bytes % AUD_POOL_BYTES || at + bytes > size || !g_readable(addr + at, bytes)) {
        return;
    }
    for (uint64_t off = at; off < at + bytes; off += AUD_POOL_BYTES) {
        uint64_t base = o2n_rd64(p + off), len = o2n_rd64(p + off + 8);
        if (o2n_rd32(p + off + 16) != AUD_POOL_REQUEST_ATTACH || !len || base + len < base) {
            continue;
        }
        uint32_t rc = g_commit(base, len);
        if (__atomic_fetch_add(&g_aud_pool_logs, 1, __ATOMIC_RELAXED) < AUD_POOL_LOGS) {
            O2N_INFO("ipc %s command %u: memory pool [0x%llx, +0x%llx) to attach, mapped "
                     "first for the audio DSP -> 0x%x",
                     u->c->name, u->c->req.cmd, (unsigned long long)base,
                     (unsigned long long)len, rc);
        }
    }
}

static void aud_update_buffer(void *ctx, uint64_t addr, uint64_t size)
{
    AudUpdate *u = ctx;
    if (size < AUD_UPDATE_HEADER + 4) {
        return;
    }
    aud_pools(u, addr, size);
    if (!g_writable || !g_writable(addr, AUD_UPDATE_HEADER + 4)) {
        if (g_readable && g_readable(addr, 4) &&
            (o2n_rd32((const uint8_t *)(uintptr_t)addr) & AUD_REV_MASK) == AUD_REV_S2 &&
            !(__atomic_fetch_or(&g_aud_rev_logged, 4u, __ATOMIC_RELAXED) & 4u)) {
            O2N_ERR("ipc %s command %u: the update at 0x%llx has the Switch 2 renderer "
                     "revision, but its memory is not writable: sent unchanged",
                     u->c->name, u->c->req.cmd, (unsigned long long)addr);
        }
        return;
    }
    uint8_t *p = (uint8_t *)(uintptr_t)addr;
    uint32_t rev = o2n_rd32(p);
    if (aud_rev_fix(p)) {
        aud_rev_fix(p + AUD_UPDATE_HEADER);
        u->changed = true;
        aud_rev_log(u->c, 2, "the update header and its behaviour section", rev);
    }
}

static void aud_revision(O2nIpcCall *c, void *msg, size_t cap)
{
    if (!c->parsed || !c->req.cmif || c->req.control || c->req.tipc || c->req.domain) {
        return;
    }
    uint32_t cmd = c->req.cmd;
    if (o2n_strcmp(c->name, "audren:u") == 0 && (cmd == 0 || cmd == 1 || cmd == 3)) {
        O2nIpcMsg m;
        if (o2n_ipc_parse(msg, cap, O2N_IPC_REQUEST, &m) != 0 || !m.payload ||
            m.payload_size < AUD_PARAM_REV + 4) {
            return;
        }
        uint8_t *rev = (uint8_t *)msg + (m.payload - (const uint8_t *)msg) + AUD_PARAM_REV;
        uint32_t was = o2n_rd32(rev);
        if (aud_rev_fix(rev)) {
            c->arg_changed = true;
            aud_rev_log(c, 1, "the renderer parameter", was);
        }
    } else if ((o2n_strcmp(c->name, "audren:u:0") == 0 || o2n_strcmp(c->name, "audren:u:3") == 0) &&
               (cmd == 4 || cmd == 10)) {
        AudUpdate u = {c, false};
        walk_buffers(msg, cap, true, aud_update_buffer, &u);
        c->arg_changed |= u.changed;
    }
}

/* Album screenshots: caps:su SaveScreenShotEx0 (203), Ex1 (205, with
   application data) and Ex2 (210, with user IDs). Raw data: the screenshot
   attribute (0x40 bytes), the report option, padding and the applet
   resource user ID; the picture (RGBA8, width x 4 bytes a row) is the last
   A buffer (libnx capssu.c). Read in both SDKs (nn::album::
   SaveScreenshotWithUserData and ScreenShotAttributeEx0Base::SetDefault):
   the attribute's first word is the image size, 0 for 1280x720 and, in the
   Switch 2 SDK only, 1 for 1920x1080 (nn::album::GetImageWidth/Height); the
   Switch 2 default also sets the bytes at +0x30 and +0x31 to 1, which the
   Switch 1 default leaves 0 (their meaning is unknown). Every other field is
   the same. A Switch 1 caps:su refuses a Switch 2 1920x1080 save with
   0x11ace (which of the two differences it refuses is not known). So the
   runtime sends the Switch 1 form: both bytes 0 and, for a 1920x1080
   picture, a 1280x720 copy (each output pixel the area average of the
   1.5 x 1.5 input pixels it covers) in runtime scratch memory, freed after
   the reply. The game's picture is not changed. */
#define CAPS_ATTR_SIZE 0x40u
#define CAPS_S1_W 1280u
#define CAPS_S1_H 720u
#define CAPS_S2_W 1920u
#define CAPS_S2_H 1080u
#define CAPS_S1_BYTES (CAPS_S1_W * CAPS_S1_H * 4u)
#define CAPS_S2_BYTES (CAPS_S2_W * CAPS_S2_H * 4u)

static void *(*g_scratch_alloc)(size_t align, size_t size);
static void (*g_scratch_free)(void *p);
static uint32_t g_caps_logged; /* bit per message below: logged once */

void o2n_ipc_set_scratch(void *(*alloc)(size_t align, size_t size), void (*release)(void *p))
{
    g_scratch_alloc = alloc;
    g_scratch_free = release;
}

static bool caps_once(uint32_t bit)
{
    return !(__atomic_fetch_or(&g_caps_logged, bit, __ATOMIC_RELAXED) & bit);
}

void o2n_ipc_album_scale(const uint8_t *src, uint8_t *dst)
{
    /* Three input rows and columns give two output rows and columns: in one
       dimension the outputs are (2a + b) / 3 and (b + 2c) / 3. */
    const size_t sp = CAPS_S2_W * 4u, dp = CAPS_S1_W * 4u;
    for (uint32_t k = 0; k < CAPS_S1_H / 2u; k++) {
        const uint8_t *r0 = src + (size_t)(3u * k) * sp, *r1 = r0 + sp, *r2 = r1 + sp;
        uint8_t *d0 = dst + (size_t)(2u * k) * dp, *d1 = d0 + dp;
        for (uint32_t j = 0; j < CAPS_S1_W / 2u; j++) {
            const uint32_t s = 12u * j, o = 8u * j;
            for (uint32_t ch = 0; ch < 4u; ch++) {
                uint32_t a0 = r0[s + ch], b0 = r0[s + 4 + ch], c0 = r0[s + 8 + ch];
                uint32_t a1 = r1[s + ch], b1 = r1[s + 4 + ch], c1 = r1[s + 8 + ch];
                uint32_t a2 = r2[s + ch], b2 = r2[s + 4 + ch], c2 = r2[s + 8 + ch];
                uint32_t ta = 2u * a0 + a1, tb = 2u * b0 + b1, tc = 2u * c0 + c1;
                uint32_t ua = a1 + 2u * a2, ub = b1 + 2u * b2, uc = c1 + 2u * c2;
                d0[o + ch] = (uint8_t)((2u * ta + tb + 4u) / 9u);
                d0[o + 4 + ch] = (uint8_t)((tb + 2u * tc + 4u) / 9u);
                d1[o + ch] = (uint8_t)((2u * ua + ub + 4u) / 9u);
                d1[o + 4 + ch] = (uint8_t)((ub + 2u * uc + 4u) / 9u);
            }
        }
    }
}

/* The A descriptor at d: address and size. */
static void a_desc_read(const uint8_t *d, uint64_t *addr, uint64_t *size)
{
    uint32_t w0 = o2n_rd32(d), w1 = o2n_rd32(d + 4), w2 = o2n_rd32(d + 8);
    *addr = (uint64_t)w1 | ((uint64_t)((w2 >> 28) & 0xF) << 32) |
            ((uint64_t)((w2 >> 2) & 0x3FFFFF) << 36);
    *size = (uint64_t)w0 | ((uint64_t)((w2 >> 24) & 0xF) << 32);
}

/* Rewrites the A descriptor at d to [addr, addr + size), keeping its mode. */
static void a_desc_write(uint8_t *d, uint64_t addr, uint64_t size)
{
    uint32_t mode = o2n_rd32(d + 8) & 3u;
    o2n_wr32(d, (uint32_t)size);
    o2n_wr32(d + 4, (uint32_t)addr);
    o2n_wr32(d + 8, mode | (uint32_t)(((addr >> 36) & 0x3FFFFF) << 2) |
                        (uint32_t)(((size >> 32) & 0xF) << 24) |
                        (uint32_t)(((addr >> 32) & 0xF) << 28));
}

static void caps_save(O2nIpcCall *c, void *msg, size_t cap)
{
    if (!c->parsed || !c->req.cmif || c->req.control || c->req.tipc ||
        o2n_strcmp(c->name, "caps:su") != 0) {
        return;
    }
    uint32_t cmd = c->req.cmd, want_a = cmd == 203 ? 1u : 2u;
    if (cmd != 203 && cmd != 205 && cmd != 210) {
        return;
    }
    if (c->req.domain) {
        if (caps_once(32)) {
            O2N_ERR("ipc caps:su %u: an album save on a domain session, which the runtime "
                    "does not convert; sent unchanged",
                    cmd);
        }
        return;
    }
    O2nIpcMsg m;
    if (o2n_ipc_parse(msg, cap, O2N_IPC_REQUEST, &m) != 0 || !m.payload ||
        m.payload_size < CAPS_ATTR_SIZE) {
        return;
    }
    uint8_t *b = (uint8_t *)msg;
    uint8_t *attr = b + (m.payload - (const uint8_t *)msg);
    /* The A descriptors follow the header, the special header and the X
       descriptors (walk_buffers has the same layout). */
    uint32_t h0 = o2n_rd32(b), h1 = o2n_rd32(b + 4);
    uint32_t n_x = (h0 >> 16) & 15, n_a = (h0 >> 20) & 15;
    size_t off = 8;
    if (h1 >> 31) {
        uint32_t sh = o2n_rd32(b + off);
        off += 4 + ((sh & 1) ? 8 : 0) + 4 * (((sh >> 1) & 15) + ((sh >> 5) & 15));
    }
    off += 8 * (size_t)n_x + 12 * (size_t)(want_a - 1);
    if (n_a != want_a || off + 12 > cap) {
        if (caps_once(1)) {
            O2N_ERR("ipc caps:su %u: %u buffers, not the %u the album requests have; sent "
                    "unchanged",
                    cmd, n_a, want_a);
        }
        return;
    }
    uint8_t *desc = b + off;
    if (caps_once(64)) {
        /* What the game sent, before any change: the first save only. */
        uint64_t da, ds, ea = 0, es = 0;
        a_desc_read(desc, &da, &ds);
        if (want_a == 2) {
            a_desc_read(desc - 12, &ea, &es);
        }
        (void)da;
        (void)ea;
        O2N_INFO("ipc caps:su %u: album save: picture 0x%llx bytes (mode %u), other buffer "
                 "0x%llx bytes; attribute words 0x%x 0x%x 0x%x 0x%x, +0x30 %u, +0x31 %u; "
                 "report option 0x%x",
                 cmd, (unsigned long long)ds, o2n_rd32(desc + 8) & 3u, (unsigned long long)es,
                 o2n_rd32(attr), o2n_rd32(attr + 4), o2n_rd32(attr + 8), o2n_rd32(attr + 12),
                 attr[0x30], attr[0x31],
                 m.payload_size >= CAPS_ATTR_SIZE + 4 ? o2n_rd32(attr + CAPS_ATTR_SIZE) : 0u);
    }
    if (attr[0x30] || attr[0x31]) {
        if (caps_once(2)) {
            O2N_INFO("ipc caps:su %u: screenshot attribute bytes +0x30/+0x31 (%u, %u) sent as "
                     "0, the Switch 1 default",
                     cmd, attr[0x30], attr[0x31]);
        }
        attr[0x30] = 0;
        attr[0x31] = 0;
        c->arg_changed = true;
    }
    uint32_t size_kind = o2n_rd32(attr);
    if (size_kind == 0) {
        return;
    }
    if (size_kind != 1) {
        if (caps_once(4)) {
            O2N_ERR("ipc caps:su %u: image size %u is unknown; sent unchanged", cmd, size_kind);
        }
        return;
    }
    uint64_t addr, size;
    a_desc_read(desc, &addr, &size);
    void *copy = NULL;
    if (size < CAPS_S2_BYTES || !g_readable || !g_readable(addr, CAPS_S2_BYTES) ||
        !g_scratch_alloc || !(copy = g_scratch_alloc(0x1000, CAPS_S1_BYTES))) {
        if (caps_once(8)) {
            O2N_ERR("ipc caps:su %u: the 1920x1080 picture (0x%llx bytes at 0x%llx) could not "
                    "be made 1280x720 (%s); sent unchanged, which a Switch 1 refuses",
                    cmd, (unsigned long long)size, (unsigned long long)addr,
                    size < CAPS_S2_BYTES                       ? "buffer too small"
                    : !g_readable || !g_readable(addr, CAPS_S2_BYTES) ? "not readable"
                                                               : "no scratch memory");
        }
        return;
    }
    o2n_ipc_album_scale((const uint8_t *)(uintptr_t)addr, (uint8_t *)copy);
    a_desc_write(desc, (uint64_t)(uintptr_t)copy, CAPS_S1_BYTES);
    o2n_wr32(attr, 0);
    c->scratch = copy;
    c->arg_changed = true;
    if (caps_once(16)) {
        O2N_INFO("ipc caps:su %u: the 1920x1080 screenshot goes out as a 1280x720 copy, the "
                 "Switch 1 album size",
                 cmd);
    }
}

static bool applet_line(void)
{
    return __atomic_fetch_add(&g_applet_lines, 1, __ATOMIC_RELAXED) < APPLET_LINES;
}

/* The keyboard configuration of nn::swkbd::ShowKeyboard (Switch 2 SDK): a
   0x530-byte storage, KbdConfigForGen2, which the SDK fills from the game's
   KeyboardConfig (nn::swkbd::keyboardConfig2kbdConfig, and the same copy in
   ShowKeyboard). Up to 0x3aa it has the Switch 1 layout; after that the
   Switch 2 layout moved fields away from where a Switch 1 keyboard reads
   them. Switch 1 places as in libnx SwkbdArgCommon / SwkbdArgVB and the
   reference HLE's SwkbdConfigCommon / SwkbdConfigNew; the game's
   KeyboardConfig, which the SDK copies from, follows the Switch 1 places
   too.
     field                        Switch 2   Switch 1
     new line allowed (u8)        0x1b       0x3bc
     UTF-8 output (u8)            0x3aa      0x3bd
     blurred background (u8)      0x3ab      0x3be
     initial text offset, length  0x3bc      0x3c0
     user dictionary offset, n    0x3c4      0x3c8
     text check (u8)              0x48d      0x3d0
     text grouping (8 x u32)      0x490      0x3d4
     cancel button disabled (u8)  0x48e      0x4b5
     trigger (u8)                 0x48f      0x4c3
   Unchanged, the Switch 1 keyboard reads the wrong bytes: a game that asks
   for UTF-8 (0x3aa = 1) gets UTF-16 (0 at 0x3bd) and keeps only the first
   letter. Everything in the table moves to its Switch 1 place, except the
   user dictionary, the customized dictionary and the text check, which
   stay off: their Switch 2 formats (the entries, the check exchange) are
   not known. */
bool o2n_ipc_kbd_config_fix(uint8_t *cfg, uint64_t size, O2nKbdFix *f)
{
    if (size != O2N_KBD_GEN2_SIZE) {
        return false;
    }
    uint8_t grouping[32], no_cancel = cfg[0x48e], trigger = cfg[0x48f];
    o2n_memcpy(grouping, cfg + 0x490, sizeof(grouping));
    f->newline = cfg[0x1b];
    f->utf8 = cfg[0x3aa];
    f->blur = cfg[0x3ab];
    f->text_off = o2n_rd32(cfg + 0x3bc);
    f->text_len = o2n_rd32(cfg + 0x3c0);
    f->dict_entries = o2n_rd32(cfg + 0x3c8);
    f->text_check = cfg[0x48d];
    cfg[0x3bc] = f->newline;
    cfg[0x3bd] = f->utf8;
    cfg[0x3be] = f->blur;
    cfg[0x3bf] = 0;
    o2n_wr32(cfg + 0x3c0, f->text_off);
    o2n_wr32(cfg + 0x3c4, f->text_len);
    o2n_wr32(cfg + 0x3c8, 0);
    o2n_wr32(cfg + 0x3cc, 0);
    o2n_memset(cfg + 0x3d0, 0, 4); /* text check off, padding */
    o2n_memcpy(cfg + 0x3d4, grouping, sizeof(grouping));
    /* The customized dictionary's entries (0x3f4) are ignored with no
       entries: its count (0x4b4) and the padding up to the trigger are
       zero. Bytes 0x48c..0x4b0 stay: the SDK reads the Switch 2 count
       (0x48c) after this write, to decide whether to send the dictionary. */
    o2n_memset(cfg + 0x4b4, 0, 0x4c3 - 0x4b4);
    cfg[0x4b5] = no_cancel;
    cfg[0x4c3] = trigger;
    return true;
}

/* A write of the whole keyboard configuration storage: fixed in the game's
   buffer before am reads it. The buffer is the SDK's own copy (a local of
   ShowKeyboard), which it does not read back in the fields changed here. */
static void kbd_config_write(const O2nIpcCall *c)
{
    uint32_t id = __atomic_load_n(&g_applet_id, __ATOMIC_RELAXED);
    if (id != 0x01020011u || c->buf_off != 0 || c->buf_size != O2N_KBD_GEN2_SIZE) {
        return;
    }
    if (!g_writable || !g_writable(c->buf_addr, c->buf_size)) {
        if (applet_line()) {
            O2N_ERR("applet 0x%x: the keyboard configuration is not writable here; sent in the "
                    "Switch 2 layout (the text comes back as UTF-16)",
                    id);
        }
        return;
    }
    O2nKbdFix f;
    if (!o2n_ipc_kbd_config_fix((uint8_t *)(uintptr_t)c->buf_addr, c->buf_size, &f) ||
        !applet_line()) {
        return;
    }
    O2N_INFO("applet 0x%x: keyboard configuration from the Switch 2 layout: UTF-8 output %u, "
             "new line %u, blurred background %u, initial text at 0x%x length %u, text grouping, "
             "cancel button, trigger moved to their Switch 1 places%s%s",
             id, f.utf8, f.newline, f.blur, f.text_off, f.text_len,
             f.dict_entries ? "; the user dictionary is left off" : "",
             f.text_check ? "; the text check is left off" : "");
}


/* Switch 1 library applet IDs (libnx AppletId); a Switch 2 ID is named by
   the Switch 1 ID applet_id_s1 sends. */
static const char *applet_name(uint32_t id)
{
    static const char *const k_names[] = {
        "account auth", "amiibo",   "controller",   "data erase",  "error",       "network",
        "user select",  "keyboard", "Mii editor",   "web",         "shop",        "photo viewer",
        "settings",     "offline web", "login share", "web auth",  "My Page"};
    uint32_t s1 = applet_id_s1(id);
    if (s1 == 0x22 || (s1 >= 0x50 && s1 <= 0x52)) {
        return "user select (newer mode)";
    }
    if (s1 >= 0x0A && s1 < 0x0A + sizeof(k_names) / sizeof(k_names[0])) {
        return k_names[s1 - 0x0A];
    }
    return "unknown";
}

/* A result as the console shows it: 2<module>-<description>. */
static void result_text(uint32_t rc, char *out, size_t n)
{
    if (!rc) {
        o2n_strlcpy(out, "success", n);
    } else {
        o2n_snprintf(out, n, "0x%x, 2%03u-%04u", rc, rc & 0x1FFu, (rc >> 9) & 0x1FFFu);
    }
}

typedef struct {
    uint64_t addr, size;
} FirstBuf;

static void first_buf(void *ctx, uint64_t addr, uint64_t size)
{
    FirstBuf *f = (FirstBuf *)ctx;
    if (!f->size) {
        f->addr = addr;
        f->size = size;
    }
}

static void applet_dump(const O2nIpcCall *c, const char *what)
{
    if (!applet_line()) {
        return;
    }
    uint64_t n = c->buf_size < APPLET_DUMP ? c->buf_size : APPLET_DUMP;
    char hex[APPLET_DUMP * 2 + APPLET_DUMP / 4 + 1];
    bool ok = n && g_readable && g_readable(c->buf_addr, n);
    if (ok) {
        const uint8_t *b = (const uint8_t *)(uintptr_t)c->buf_addr;
        size_t p = 0;
        for (uint64_t k = 0; k < n; k++) {
            p += (size_t)o2n_snprintf(hex + p, sizeof(hex) - p, "%s%02x",
                                      k && !(k % 4) ? " " : "", b[k]);
        }
    }
    O2N_INFO("applet 0x%x: storage %s at +0x%lx, 0x%lx bytes%s%s", g_applet_id, what,
             (unsigned long)c->buf_off, (unsigned long)c->buf_size, ok ? ": " : "",
             ok ? hex : (n ? " (not readable here)" : ""));
}

/* The request side; the payload is valid only here. */
static void applet_begin(O2nIpcCall *c, const void *msg, size_t cap)
{
    const uint8_t *p = c->req.payload;
    size_t n = c->req.payload_size;
    uint32_t cmd = c->req.cmd, id = __atomic_load_n(&g_applet_id, __ATOMIC_RELAXED);
    if (!p || !c->req.cmif || c->req.control) {
        return;
    }
    if (c->iface == O2N_IF_AM_APPLET_CREATOR) {
        if ((cmd == 0 || cmd == 3) && n >= 8) {
            id = o2n_rd32(p);
            __atomic_store_n(&g_applet_id, id, __ATOMIC_RELAXED);
            if (applet_line()) {
                O2N_INFO("applet: the game creates library applet 0x%x (%s), mode %u "
                         "(ILibraryAppletCreator %u)",
                         id, applet_name(id), o2n_rd32(p + 4), cmd);
            }
            if (id > 0xFF && applet_id_s1(id) == id) {
                O2N_ERR("applet: 0x%x is not a Switch 1 applet ID and its Switch 1 ID is not "
                        "known; sent unchanged",
                        id);
            }
        } else if ((cmd == 10 || cmd == 12) && n >= 8 && applet_line()) {
            O2N_INFO("applet 0x%x: a storage of 0x%lx bytes (ILibraryAppletCreator %u)", id,
                     (unsigned long)o2n_rd64(p), cmd);
        } else if (cmd == 11 && n >= 16 && applet_line()) {
            O2N_INFO("applet 0x%x: a transfer memory storage of 0x%lx bytes, writable %u", id,
                     (unsigned long)o2n_rd64(p + 8), p[0]);
        }
    } else if (c->iface == O2N_IF_AM_LA_ACCESSOR) {
        const char *what = cmd == 10    ? "Start"
                           : cmd == 20  ? "RequestExit"
                           : cmd == 25  ? "Terminate"
                           : cmd == 100 ? "PushInData"
                           : cmd == 103 ? "PushInteractiveInData"
                                        : NULL;
        if (what && applet_line()) {
            if (c->req.num_in_objects) {
                O2N_INFO("applet 0x%x: %s (storage object %u)", id, what, c->req.in_objects[0]);
            } else {
                O2N_INFO("applet 0x%x: %s", id, what);
            }
        }
    } else if (c->iface == O2N_IF_AM_STORAGE_ACCESSOR && (cmd == 10 || cmd == 11) && n >= 8) {
        FirstBuf f = {0, 0};
        o2n_ipc_buffers(msg, cap, first_buf, &f);
        c->buf_off = o2n_rd64(p);
        c->buf_addr = f.addr;
        c->buf_size = f.size;
        if (cmd == 10) {
            kbd_config_write(c);
            applet_dump(c, "write");
        }
    }
}

/* --- am messages ------------------------------------------------------------ */

/* The messages am sends the game (ICommonStateGetter ReceiveMessage) and its
   focus state (GetCurrentFocusState) with the uptime, so a gap in the frame
   pacing report can be matched with HOME, the Capture button, a mode change
   or an exit request. */
#define AM_LINES 64u
static uint64_t (*g_clock_ms)(void);
static void (*g_focus_hook)(int focus);
static uint32_t g_am_lines;
static int g_focus = -1;
static int g_op_mode = -1, g_perf_mode = -1;
static int g_console_mode = O2N_CONSOLE_AUTO;

int o2n_ipc_operation_mode(void)
{
    return __atomic_load_n(&g_op_mode, __ATOMIC_RELAXED);
}

void o2n_ipc_set_console_mode(int mode)
{
    if (mode != O2N_CONSOLE_HANDHELD && mode != O2N_CONSOLE_DOCKED) {
        mode = O2N_CONSOLE_AUTO;
    }
    __atomic_store_n(&g_console_mode, mode, __ATOMIC_RELAXED);
}

void o2n_ipc_set_clock(uint64_t (*ms)(void))
{
    g_clock_ms = ms;
}

void o2n_ipc_set_focus_hook(void (*fn)(int focus))
{
    g_focus_hook = fn;
}

void o2n_ipc_set_boost_hook(void (*fn)(bool on))
{
    g_boost_hook = fn;
}

static const char *am_message_name(uint32_t m)
{
    switch (m) {
    case 4:
        return "exit request";
    case 15:
        return "focus state changed";
    case 16:
        return "resume";
    case 30:
        return "operation mode changed";
    case 31:
        return "performance mode changed";
    case 51:
        return "request to display";
    case 90:
        return "Capture button short press";
    case 92:
        return "screenshot taken";
    case 93:
        return "recording saved";
    default:
        return "unknown";
    }
}

/* console_mode handheld or docked: am's answers that tell the game the
   console mode become that mode's, before the game reads them (and before
   am_note records them): GetOperationMode (5, u8: 0 handheld, 1 docked),
   GetPerformanceMode (6, u32: 0 normal, 1 boost) and
   GetDefaultDisplayResolution (60, two s32: 1280x720 handheld, 1920x1080
   docked). The messages that say the mode changed (30, 31) and the
   resolution change event (61) still come: the game asks again and gets
   the same answer. Each change of the console's own answer is logged. */
static void am_force_mode(const O2nIpcCall *c, void *msg, size_t cap, const O2nIpcMsg *resp)
{
    int force = __atomic_load_n(&g_console_mode, __ATOMIC_RELAXED);
    if (force == O2N_CONSOLE_AUTO || c->iface != O2N_IF_AM_COMMON_STATE || c->local ||
        !c->req.cmif || c->req.control || resp->result || !resp->payload) {
        return;
    }
    uint32_t cmd = c->req.cmd;
    uint32_t need = cmd == 5 ? 1u : cmd == 6 ? 4u : cmd == 60 ? 8u : 0u;
    const uint8_t *base = msg;
    if (!need || resp->payload_size < need || resp->payload < base ||
        resp->payload + need > base + cap) {
        return;
    }
    uint8_t *p = (uint8_t *)msg + (resp->payload - base);
    bool docked = force == O2N_CONSOLE_DOCKED;
    char was[24], told[24];
    int real;
    const char *what;
    if (cmd == 5) {
        what = "GetOperationMode";
        real = p[0];
        o2n_snprintf(was, sizeof(was), "%d (%s)", real,
                     real == 0 ? "handheld" : real == 1 ? "docked" : "unknown");
        o2n_snprintf(told, sizeof(told), "%s", docked ? "1 (docked)" : "0 (handheld)");
        p[0] = docked ? 1 : 0;
    } else if (cmd == 6) {
        what = "GetPerformanceMode";
        real = (int)o2n_rd32(p);
        o2n_snprintf(was, sizeof(was), "%d (%s)", real,
                     real == 0 ? "normal" : real == 1 ? "boost" : "unknown");
        o2n_snprintf(told, sizeof(told), "%s", docked ? "1 (boost)" : "0 (normal)");
        o2n_wr32(p, docked ? 1u : 0u);
    } else {
        what = "GetDefaultDisplayResolution";
        real = (int)o2n_rd32(p);
        o2n_snprintf(was, sizeof(was), "%dx%d", real, (int)o2n_rd32(p + 4));
        o2n_snprintf(told, sizeof(told), "%s", docked ? "1920x1080" : "1280x720");
        o2n_wr32(p, docked ? 1920u : 1280u);
        o2n_wr32(p + 4, docked ? 1080u : 720u);
    }
    static int last[3] = {-1, -1, -1};
    int k = cmd == 5 ? 0 : cmd == 6 ? 1 : 2;
    if (real != __atomic_exchange_n(&last[k], real, __ATOMIC_RELAXED) &&
        __atomic_fetch_add(&g_am_lines, 1, __ATOMIC_RELAXED) < AM_LINES) {
        O2N_INFO("am: %s: the console answers %s, the game is told %s (console_mode %s)", what,
                 was, told, docked ? "docked" : "handheld");
    }
}

static void am_note(const O2nIpcCall *c, const O2nIpcMsg *resp)
{
    if (c->iface != O2N_IF_AM_COMMON_STATE || !c->req.cmif || c->req.control || !resp ||
        resp->result || !resp->payload || resp->payload_size < 4) {
        return;
    }
    uint64_t up = g_clock_ms ? g_clock_ms() : 0;
    if (c->req.cmd == 1) {
        uint32_t m = o2n_rd32(resp->payload);
        if (__atomic_fetch_add(&g_am_lines, 1, __ATOMIC_RELAXED) < AM_LINES) {
            O2N_INFO("am: message %u (%s) to the game at uptime %lu ms", m, am_message_name(m),
                     (unsigned long)up);
        }
    } else if (c->req.cmd == 9) {
        int f = resp->payload[0];
        if (f != __atomic_exchange_n(&g_focus, f, __ATOMIC_RELAXED)) {
            if (__atomic_fetch_add(&g_am_lines, 1, __ATOMIC_RELAXED) < AM_LINES) {
                O2N_INFO("am: focus state %d (%s) at uptime %lu ms", f,
                         f == 1   ? "in focus"
                         : f == 2 ? "out of focus: an applet over the game"
                         : f == 3 ? "background: HOME or another applet in front"
                                  : "unknown",
                         (unsigned long)up);
            }
            if (g_focus_hook) {
                g_focus_hook(f);
            }
        }
    } else if (c->req.cmd == 5 || c->req.cmd == 6) {
        /* GetOperationMode (u8) and GetPerformanceMode (u32), each logged
           when it changes. The game picks its render sizes by them. */
        bool op = c->req.cmd == 5;
        int v = op ? resp->payload[0] : (int)o2n_rd32(resp->payload);
        if (v != __atomic_exchange_n(op ? &g_op_mode : &g_perf_mode, v, __ATOMIC_RELAXED) &&
            __atomic_fetch_add(&g_am_lines, 1, __ATOMIC_RELAXED) < AM_LINES) {
            O2N_INFO("am: %s %d (%s) at uptime %lu ms", op ? "operation mode" : "performance mode",
                     v,
                     op ? (v == 0 ? "handheld" : v == 1 ? "docked" : "unknown")
                        : (v == 0 ? "normal" : v == 1 ? "boost (docked)" : "unknown"),
                     (unsigned long)up);
        }
    }
}

/* The response side. */
static void applet_end(const O2nIpcCall *c, uint32_t result)
{
    if (!c->parsed || !c->req.cmif || c->req.control || !c->req.domain) {
        return;
    }
    uint32_t cmd = c->req.cmd, id = __atomic_load_n(&g_applet_id, __ATOMIC_RELAXED);
    char rs[32];
    result_text(result, rs, sizeof(rs));
    if (c->iface == O2N_IF_AM_APPLET_CREATOR && (cmd == 0 || cmd == 3) && applet_line()) {
        O2N_INFO("applet 0x%x: created: %s", id, rs);
    } else if (c->iface == O2N_IF_AM_LA_ACCESSOR) {
        const char *what = cmd == 30    ? "GetResult (how the applet ended)"
                           : cmd == 10  ? "Start"
                           : cmd == 101 ? "PopOutData"
                           : cmd == 104 ? "PopInteractiveOutData"
                                        : NULL;
        if (what && (cmd == 30 || result) && applet_line()) {
            O2N_INFO("applet 0x%x: %s: %s", id, what, rs);
        }
    } else if (c->iface == O2N_IF_AM_STORAGE_ACCESSOR && cmd == 11 && !result) {
        applet_dump(c, "read");
    }
}

/* --- am and fsp-srv: the game's save data sizes ------------------------------
   GetSaveDataSize (26) and GetSaveDataSizeMax (28) answer two s64: the
   account save and its journal, the max from the title's control data.
   ExtendSaveData (25) takes a u8 save data type, padding, the user (16
   bytes), then the two new sizes. A game that grows its save asks for these
   and for the free space in the save (IFileSystem GetFreeSpaceSize, 11)
   around its saves. A line for each size the console answers (when it
   changes), each growth the game asks for and its result, and the first
   free space answers. */
static uint64_t g_save_sizes[2][2];
static uint8_t g_save_seen[2];
static uint32_t g_free_lines;

static void save_begin(const O2nIpcCall *c)
{
    const uint8_t *p = c->req.payload;
    if (c->iface == O2N_IF_AM_APP_FUNCS && c->req.cmd == 25 && p && c->req.payload_size >= 40) {
        O2N_INFO("save data: the game grows its save (type %u) to %lu KiB, its journal to %lu "
                 "KiB (ExtendSaveData)",
                 p[0], (unsigned long)(o2n_rd64(p + 24) >> 10),
                 (unsigned long)(o2n_rd64(p + 32) >> 10));
    }
}

static void save_end(const O2nIpcCall *c, uint32_t result, const uint8_t *p, size_t n)
{
    uint32_t cmd = c->req.cmd;
    if (c->iface == O2N_IF_AM_APP_FUNCS && cmd == 25) {
        O2N_INFO("save data: ExtendSaveData answered 0x%x", result);
    } else if (c->iface == O2N_IF_AM_APP_FUNCS && (cmd == 26 || cmd == 28) && result == 0 && p &&
               n >= 16) {
        int k = cmd == 28;
        uint64_t size = o2n_rd64(p), journal = o2n_rd64(p + 8);
        if (g_save_seen[k] && g_save_sizes[k][0] == size && g_save_sizes[k][1] == journal) {
            return;
        }
        g_save_seen[k] = 1;
        g_save_sizes[k][0] = size;
        g_save_sizes[k][1] = journal;
        if (k) {
            O2N_INFO("save data: the console lets the save grow to %lu KiB, its journal to %lu "
                     "KiB (GetSaveDataSizeMax)",
                     (unsigned long)(size >> 10), (unsigned long)(journal >> 10));
        } else {
            O2N_INFO("save data: the save is %lu KiB, its journal %lu KiB (GetSaveDataSize)",
                     (unsigned long)(size >> 10), (unsigned long)(journal >> 10));
        }
    } else if (c->iface == O2N_IF_FS_FILESYSTEM && cmd == 11 && result == 0 && p && n >= 8) {
        uint32_t k = __atomic_add_fetch(&g_free_lines, 1, __ATOMIC_RELAXED);
        if (k <= 32 || (k & 63) == 0) {
            O2N_INFO("ipc %s.%u IFileSystem GetFreeSpaceSize: %lu KiB free (answer %u)", c->name,
                     c->req.object_id, (unsigned long)(o2n_rd64(p) >> 10), k);
        }
    }
}

void o2n_ipc_begin(O2nIpcCall *c, uint32_t handle, const void *msg, size_t cap)
{
    o2n_memset(c, 0, sizeof(*c));
    c->handle = handle;
    c->sent_as = -1;
    o2n_ipc_handle_name(handle, c->name, sizeof(c->name));
    c->parsed = o2n_ipc_parse(msg, cap, O2N_IPC_REQUEST, &c->req) == 0;
    if (c->parsed && o2n_strcmp(c->name, "sm:") == 0 && c->req.cmd == 1 &&
        (c->req.tipc || (c->req.cmif && !c->req.control)) && c->req.payload_size >= 8) {
        c->sm_get = true;
        o2n_memcpy(c->sm_name, c->req.payload, 8);
        c->sm_name[8] = 0;
        for (int k = 0; k < 8; k++) {
            char ch = c->sm_name[k];
            if (ch && (ch < 0x20 || ch > 0x7E)) {
                c->sm_name[k] = '?';
            }
        }
        /* Before the send: sm makes a request for a service that was never
           registered (a Switch 2 one) wait until it is, so without this line
           a game stuck there leaves no trace of which service it asked for. */
        O2N_INFO("ipc sm: asking for \"%s\"", c->sm_name);
    }
    /* Domain Close requests carry only the domain header (no CMIF header). */
    if (c->parsed && c->req.domain && !c->req.control) {
        c->iface = obj_iface(handle, c->req.object_id, &c->image);
    }
    /* One real getter exchange, raw, so a rejected local reply can be compared
       with what am sends: IApplicationProxy GetApplicationFunctions. */
    if (c->iface == O2N_IF_AM_PROXY && c->req.domain_cmd == 1 && c->req.cmd == 20 && cap >= 64 &&
        !__atomic_exchange_n(&g_dumped, 1, __ATOMIC_RELAXED)) {
        o2n_memcpy(g_dump_req, msg, 64);
        c->dump = true;
    }
    if (c->parsed && c->req.domain && c->req.domain_cmd == 1) {
        applet_begin(c, msg, cap);
        if (c->req.cmif && !c->req.control) {
            save_begin(c);
        }
    }
    if (c->parsed && !c->req.control && !o2n_memcmp(c->name, "bsd:", 4) && c->req.payload_size >= 4) {
        unsigned cmd=c->req.cmd;
        if(cmd==26 || cmd==22 || cmd==23 || cmd==27)
            O2N_INFO("P316: BSD lifecycle cmd %u arg %u",cmd,o2n_rd32(c->req.payload));
        static unsigned requests;
        if ((cmd==13 || cmd==14 || cmd==16 || cmd==18 || cmd==2) && __atomic_fetch_add(&requests,1,__ATOMIC_RELAXED)<18) {
            FirstBuf buf = {0};
            int n=walk_buffers(msg,cap,true,first_buf,&buf);
            O2N_INFO("P316: BSD request %u arg0 %u buffers %d bytes %lu",cmd,o2n_rd32(c->req.payload),n,(unsigned long)buf.size);
            if ((cmd==13 || cmd==14) && buf.size>=8 && g_readable && g_readable(buf.addr,8)) {
                const uint8_t *b=(const uint8_t *)(uintptr_t)buf.addr;
                O2N_INFO("P316: length %u family %u port nonzero %u localhost %u",b[0],b[1],(unsigned)(b[2]||b[3]),(unsigned)(o2n_rd32(b+4)==0x0100007fu));
            }
        }
    }
    c->req.payload = NULL;
}

/* A CMIF domain reply: HIPC header without special header, padding to the
   16-byte boundary, the domain out header (object count), the CMIF out
   header, the output data (size a multiple of 4), then the output object
   IDs. The data word count leaves 16 bytes for the alignment padding, as
   servers do. */
static bool write_reply(void *msg, size_t cap, uint32_t result, const uint8_t *data,
                        uint32_t data_size, const uint32_t *objs, uint32_t n_objs)
{
    size_t used = 48 + (size_t)data_size + 4 * (size_t)n_objs;
    if (cap < used + 8 || (data_size & 3)) {
        return false;
    }
    uint8_t *b = (uint8_t *)msg;
    o2n_memset(b, 0, used + 8);
    o2n_wr32(b, 0);
    o2n_wr32(b + 4, (uint32_t)((used + 3) / 4));
    o2n_wr32(b + 16, n_objs);
    o2n_wr32(b + 32, MAGIC_SFCO);
    o2n_wr32(b + 36, 0);
    o2n_wr32(b + 40, result);
    o2n_wr32(b + 44, 0);
    if (data_size) {
        o2n_memcpy(b + 48, data, data_size);
    }
    for (uint32_t k = 0; k < n_objs; k++) {
        o2n_wr32(b + 48 + data_size + 4 * k, objs[k]);
    }
    return true;
}

/* A plain-session CMIF reply: HIPC header, a special header with the move
   handles, padding to the 16-byte boundary, the CMIF out header and the
   output data. Same data word count rule as write_reply. */
static bool write_plain_reply_h(void *msg, size_t cap, uint32_t result, const uint8_t *data,
                                uint32_t data_size, const uint32_t *handles, uint32_t n_copies,
                                uint32_t n_moves)
{
    uint32_t n = n_copies + n_moves;
    size_t s = 8 + (n ? 4 + 4 * (size_t)n : 0);
    size_t a = O2N_ALIGN_UP(s, 16);
    size_t used = a + 16 + (size_t)data_size;
    if (cap < used || (data_size & 3) || n_copies > 15 || n_moves > 15) {
        return false;
    }
    uint8_t *b = (uint8_t *)msg;
    o2n_memset(b, 0, used);
    o2n_wr32(b, 0);
    o2n_wr32(b + 4, (uint32_t)((32 + data_size) / 4) | (n ? 0x80000000u : 0));
    if (n) {
        o2n_wr32(b + 8, (n_copies << 1) | (n_moves << 5));
        for (uint32_t k = 0; k < n; k++) {
            o2n_wr32(b + 12 + 4 * k, handles[k]);
        }
    }
    o2n_wr32(b + a, MAGIC_SFCO);
    o2n_wr32(b + a + 8, result);
    if (data_size) {
        o2n_memcpy(b + a + 16, data, data_size);
    }
    return true;
}

static bool write_plain_reply(void *msg, size_t cap, uint32_t result, const uint8_t *data,
                              uint32_t data_size, const uint32_t *moves, uint32_t n_moves)
{
    return write_plain_reply_h(msg, cap, result, data, data_size, moves, 0, n_moves);
}

/* sm GetServiceHandle(name) on the game's sm session, built in msg (the
   game's request there has been read). TIPC, which sm speaks since 12.0.0
   and the game's own requests use. Returns the session in *out, or the
   kernel / sm result. */
static uint32_t sm_get(const O2nIpcCall *c, void *msg, size_t cap, const char *name,
                       uint32_t *out)
{
    uint32_t sm = sm_handle();
    if (!sm || !c->send || cap < 16) {
        O2N_ERR("ipc %s: cannot open %s: %s", c->name, name,
                !sm ? "no sm: session of the game is known" : "no send function (not on the gate)");
        return O2N_IPC_RC_UNKNOWN_COMMAND;
    }
    uint8_t *b = (uint8_t *)msg;
    o2n_memset(b, 0, 16);
    o2n_wr32(b, 16 + 1); /* TIPC request 1: GetServiceHandle */
    o2n_wr32(b + 4, 2);  /* the 8-byte name */
    for (unsigned k = 0; k < 8 && name[k]; k++) {
        b[8 + k] = (uint8_t)name[k];
    }
    uint32_t rc = c->send(c->send_ctx, sm, msg, cap);
    if (rc) {
        return rc;
    }
    O2nIpcMsg r;
    if (o2n_ipc_parse(msg, cap, O2N_IPC_RESPONSE_TIPC, &r) != 0) {
        return O2N_IPC_RC_UNKNOWN_COMMAND;
    }
    if (r.result) {
        return r.result;
    }
    if (r.num_move < 1 || r.num_copy + r.num_move > O2N_IPC_MAX_HANDLES) {
        return O2N_IPC_RC_UNKNOWN_COMMAND;
    }
    *out = r.handles[r.num_copy];
    return 0;
}

/* A CMIF command on the game's aud:u session (see k_aud_children). */
static bool aud_command(O2nIpcCall *c, void *msg, size_t cap)
{
    uint32_t cmd = c->req.cmd;
    uint32_t result = O2N_IPC_RC_UNKNOWN_COMMAND, h = 0;
    const char *child = cmd < O2N_ARRAY_SIZE(k_aud_children) ? k_aud_children[cmd] : NULL;
    if (child) {
        result = sm_get(c, msg, cap, child, &h);
    }
    if (!write_plain_reply(msg, cap, result, NULL, 0, &h, h ? 1 : 0)) {
        return false;
    }
    if (h) {
        char nm[O2N_IPC_NAME_MAX];
        o2n_snprintf(nm, sizeof(nm), "%s", child);
        o2n_ipc_name_handle(h, nm);
    }
    uint32_t bit = 1u << (cmd < 31 ? cmd : 31);
    if (!(__atomic_fetch_or(&g_aud_logged, bit, __ATOMIC_RELAXED) & bit) || result) {
        if (child && !result) {
            O2N_INFO("ipc %s command %u: answered with a %s session (0x%x), the Switch 1 "
                     "service whose root interface it returns",
                     c->name, cmd, child, h);
        } else if (child) {
            O2N_ERR("ipc %s command %u: opening %s for it failed: 0x%x", c->name, cmd, child,
                    result);
        } else {
            O2N_INFO("ipc %s command %u%s has no Switch 1 service; answered with 0x%x", c->name,
                     cmd, cmd == 3 ? " (spatial downmix)" : "", result);
        }
    }
    c->local = true;
    return true;
}

/* --- pl:u: the Switch 2 built-in font commands ---------------------------
   The Switch 2 SDK's pl:u proxy (nn::pl::sharedresource, the vtable that
   GetPlatformSharedResourceManager installs) keeps the Switch 1 commands 0
   to 6 and adds 2000, 2010, 2020 and 2100. A Switch 1 pl:u closes the
   session on 2010 (kernel 0xf601, and the SDK then aborts with 0x25a0b).
   The runtime answers the new ones from Switch 1 commands on the same
   session:
     2000  (no arguments) -> copy handle: the font shared memory, u32 its
           size. nn::pl::GetBuiltInFontData maps it once, with that size.
           Switch 1 command 4 (GetSharedMemoryNativeHandle) gives the
           handle; the size is 0x1100000, the size libnx maps it with
           (pl.c).
     2010  (u8 font type, u8 flag) -> u8 loaded at 0, then a 12-byte font
           entry at 4: u8 type, u8 a flag bit (bit 0), 2 bytes, u32 offset
           in the shared memory, u32 size. GetBuiltInFontData fills the
           caller's {type, flag, address = shared memory + offset, size}
           from it, as the Switch 1 SDK makes a font's address from command
           3. Switch 1 commands 1 (GetLoadState: 1 loaded), 3
           (GetSharedMemoryAddressOffset) and 2 (GetSize) give the rest, for
           the same type number: types 0 to 5 are the Switch 1 shared font
           types in the same order (nxnative's notes, from a Switch 2 game's
           font file table). A type the Switch 1 service rejects gets its
           error. The flag argument is not used and the flag bit is 0
           (meaning unknown).
     2020  (A buffer: the font types, one byte each; u64 language code, u8
           flag) -> B buffer: one 12-byte entry (as 2010's) per font, u8
           loaded at 0, u32 entry count at 4 (GetBuiltInFontDataSet: at most
           6 types; it fills the caller's fonts from the first count
           entries). Each type is asked as 2010 asks it; a type the Switch 1
           service rejects or has not loaded is left out, and loaded is
           whether any entry was written (as nxnative answers it).
     2100  RequestLoadNxFont: the game hands over a buffer as transfer
           memory for the Switch 1 fonts and gets a new session object back.
           Not implemented (it needs that object's interface): answered with
           0x1ba0a and logged, as is any other command from 2000 up.
   The Switch 1 font calls of the Switch 2 SDK (GetSharedFontLoadState,
   GetSharedFontAddress, GetSharedFontSize) go through 2010 too. Commands
   below 2000 are Switch 1 commands and go to the service. */
#define PL_SHMEM_SIZE 0x1100000u

static uint32_t g_pl_logged;       /* bit per answered command kind */
static uint32_t g_pl_types_logged; /* bit per font type */

/* One Switch 1 pl:u command with an optional u32 argument, sent on the
   game's session; *out gets the first u32 of the reply (if wanted) and *h
   its first copy handle (if wanted). */
static uint32_t pl_call(const O2nIpcCall *c, void *msg, size_t cap, uint32_t cmd, bool has_arg,
                        uint32_t arg, uint32_t *out, uint32_t *h)
{
    if (!c->send || cap < 0x40) {
        return O2N_IPC_RC_UNKNOWN_COMMAND;
    }
    uint8_t *b = (uint8_t *)msg;
    o2n_memset(b, 0, 0x40);
    o2n_wr32(b, 4);                     /* Request */
    o2n_wr32(b + 4, has_arg ? 9 : 8);   /* padding, CMIF header, the argument */
    o2n_wr32(b + 16, MAGIC_SFCI);
    o2n_wr32(b + 24, cmd);
    o2n_wr32(b + 32, arg);
    uint32_t rc = c->send(c->send_ctx, c->handle, msg, cap);
    if (rc) {
        return rc;
    }
    O2nIpcMsg r;
    if (o2n_ipc_parse(msg, cap, O2N_IPC_RESPONSE_CMIF, &r) != 0 || !r.cmif) {
        return O2N_IPC_RC_UNKNOWN_COMMAND;
    }
    if (r.result) {
        return r.result;
    }
    if (out) {
        if (!r.payload || r.payload_size < 4) {
            return O2N_IPC_RC_UNKNOWN_COMMAND;
        }
        *out = o2n_rd32(r.payload);
    }
    if (h) {
        if (r.num_copy < 1) {
            return O2N_IPC_RC_UNKNOWN_COMMAND;
        }
        *h = r.handles[0];
    }
    return 0;
}

/* The n-th A (kind 0) or B (kind 1) buffer descriptor of a request. */
static bool ab_desc(const void *msg, size_t cap, unsigned kind, unsigned n, uint64_t *addr,
                    uint64_t *size)
{
    const uint8_t *b = (const uint8_t *)msg;
    if (cap < 8) {
        return false;
    }
    uint32_t h0 = o2n_rd32(b), h1 = o2n_rd32(b + 4);
    unsigned n_x = (h0 >> 16) & 15, n_a = (h0 >> 20) & 15, n_b = (h0 >> 24) & 15;
    if (n >= (kind ? n_b : n_a)) {
        return false;
    }
    size_t off = 8;
    if (h1 >> 31) {
        if (off + 4 > cap) {
            return false;
        }
        uint32_t sh = o2n_rd32(b + off);
        off += 4 + ((sh & 1) ? 8 : 0) + 4 * (((sh >> 1) & 15) + ((sh >> 5) & 15));
    }
    off += 8 * (size_t)n_x + 12 * (size_t)((kind ? n_a : 0) + n);
    if (off + 12 > cap) {
        return false;
    }
    uint32_t w0 = o2n_rd32(b + off), w1 = o2n_rd32(b + off + 4), w2 = o2n_rd32(b + off + 8);
    *addr = (uint64_t)w1 | ((uint64_t)((w2 >> 28) & 0xF) << 32) |
            ((uint64_t)((w2 >> 2) & 0x3FFFFF) << 36);
    *size = (uint64_t)w0 | ((uint64_t)((w2 >> 24) & 0xF) << 32);
    return true;
}

#define PL_SET_MAX 16u /* types asked at most in one 2020 (the SDK sends 6) */
#define PL_ENTRY 12u

/* One font as 2010 and 2020 answer it: Switch 1 commands 1, 3, 2. */
static uint32_t pl_font(const O2nIpcCall *c, void *msg, size_t cap, uint32_t type,
                        uint32_t *state, uint32_t *offset, uint32_t *size)
{
    *state = *offset = *size = 0;
    uint32_t result = pl_call(c, msg, cap, 1, true, type, state, NULL);
    if (!result && *state == 1) {
        result = pl_call(c, msg, cap, 3, true, type, offset, NULL);
    }
    if (!result && *state == 1) {
        result = pl_call(c, msg, cap, 2, true, type, size, NULL);
    }
    return result;
}

static void pl_entry(uint8_t *e, uint32_t type, uint32_t offset, uint32_t size)
{
    o2n_memset(e, 0, PL_ENTRY);
    e[0] = (uint8_t)type;
    o2n_wr32(e + 4, offset);
    o2n_wr32(e + 8, size);
}

static bool pl_command(O2nIpcCall *c, void *msg, size_t cap)
{
    uint32_t cmd = c->req.cmd;
    uint32_t result = O2N_IPC_RC_UNKNOWN_COMMAND;
    if (cmd == 2000) {
        uint32_t h = 0;
        result = pl_call(c, msg, cap, 4, false, 0, NULL, &h);
        uint8_t out[4];
        o2n_wr32(out, PL_SHMEM_SIZE);
        if (!write_plain_reply_h(msg, cap, result, result ? NULL : out, result ? 0 : 4, &h,
                                 result ? 0 : 1, 0)) {
            return false;
        }
        if (!(__atomic_fetch_or(&g_pl_logged, 1u, __ATOMIC_RELAXED) & 1u) || result) {
            if (result) {
                O2N_ERR("ipc %s command 2000 (Switch 2: the built-in font shared memory): "
                        "Switch 1 command 4 failed: 0x%x", c->name, result);
            } else {
                O2N_INFO("ipc %s command 2000 (Switch 2: the built-in font shared memory): "
                         "answered with the Switch 1 font shared memory (command 4), size 0x%x",
                         c->name, PL_SHMEM_SIZE);
            }
        }
    } else if (cmd == 2010) {
        O2nIpcMsg m;
        if (o2n_ipc_parse(msg, cap, O2N_IPC_REQUEST, &m) != 0 || !m.payload ||
            m.payload_size < 2) {
            return false;
        }
        uint32_t type = m.payload[0];
        uint32_t state, offset, size;
        result = pl_font(c, msg, cap, type, &state, &offset, &size);
        uint8_t out[16];
        o2n_memset(out, 0, sizeof(out));
        out[0] = state == 1;
        pl_entry(out + 4, type, offset, size);
        if (!write_plain_reply(msg, cap, result, result ? NULL : out, result ? 0 : 16, NULL, 0)) {
            return false;
        }
        uint32_t tbit = 1u << (type < 31 ? type : 31);
        if (!(__atomic_fetch_or(&g_pl_types_logged, tbit, __ATOMIC_RELAXED) & tbit) || result) {
            if (result) {
                O2N_ERR("ipc %s command 2010 (Switch 2: built-in font data) for font type %u: "
                        "the Switch 1 font commands failed: 0x%x", c->name, type, result);
            } else {
                O2N_INFO("ipc %s command 2010 (Switch 2: built-in font data) for font type %u: "
                         "answered from Switch 1 font type %u: %s, offset 0x%x, size 0x%x",
                         c->name, type, type, state == 1 ? "loaded" : "not loaded", offset, size);
            }
        }
    } else if (cmd == 2020) {
        uint64_t ta = 0, ts = 0, ea = 0, es = 0;
        uint8_t types[PL_SET_MAX];
        uint32_t nt = 0, cap_e = 0, k = 0, skipped = 0;
        bool ok = ab_desc(msg, cap, 0, 0, &ta, &ts) && ab_desc(msg, cap, 1, 0, &ea, &es);
        if (ok) {
            nt = ts < PL_SET_MAX ? (uint32_t)ts : PL_SET_MAX;
            cap_e = (uint32_t)(es / PL_ENTRY);
            if (cap_e > PL_SET_MAX) {
                cap_e = PL_SET_MAX;
            }
            ok = (!nt || (g_readable && g_readable(ta, nt))) &&
                 (!cap_e || (g_writable && g_writable(ea, (uint64_t)cap_e * PL_ENTRY)));
        }
        if (!ok) {
            result = O2N_IPC_RC_UNKNOWN_COMMAND;
            if (first_seen(O2N_IF_NONE, cmd, 8)) {
                O2N_ERR("ipc %s command 2020 (Switch 2: built-in fonts for a list of types): "
                        "its buffers are missing or not accessible; answered with 0x%x",
                        c->name, result);
            }
        } else {
            o2n_memcpy(types, (const void *)(uintptr_t)ta, nt);
            result = 0;
            for (uint32_t i = 0; i < nt && k < cap_e; i++) {
                uint32_t state, offset, size;
                uint32_t rc = pl_font(c, msg, cap, types[i], &state, &offset, &size);
                if (rc || state != 1) {
                    skipped++;
                    continue;
                }
                pl_entry((uint8_t *)(uintptr_t)(ea + (uint64_t)k * PL_ENTRY), types[i], offset,
                         size);
                k++;
            }
            if (first_seen(O2N_IF_NONE, cmd, skipped ? 10 : 9)) {
                O2N_INFO("ipc %s command 2020 (Switch 2: built-in fonts for a list of types): "
                         "%u type(s) asked, %u answered from the Switch 1 font types of the same "
                         "number, %u left out (rejected or not loaded)",
                         c->name, nt, k, skipped);
            }
        }
        uint8_t out[8];
        o2n_memset(out, 0, sizeof(out));
        out[0] = k > 0;
        o2n_wr32(out + 4, k);
        if (!write_plain_reply(msg, cap, result, result ? NULL : out, result ? 0 : 8, NULL, 0)) {
            return false;
        }
    } else {
        if (!write_plain_reply(msg, cap, result, NULL, 0, NULL, 0)) {
            return false;
        }
        if (first_seen(O2N_IF_NONE, cmd, 7)) {
            O2N_ERR("ipc %s command %u: a Switch 2 pl:u command the runtime does not implement%s; "
                    "answered with 0x%x",
                    c->name, cmd, cmd == 2100 ? " (RequestLoadNxFont)" : "", result);
        }
    }
    c->local = true;
    return true;
}

/* --- aoc:u while DLC is served (o2n_ipc_set_dlc) ---------------------------
   The SDK's proxy keeps aoc:u a plain session. o2n_dlc_aoc (o2n/dlc.h)
   names the commands answered here from the DLC served; the others go to
   the service. Count and List add the DLC the console has installed for
   the game: the runtime asks the service with ListAddOnContent on the
   game's session first. */
static uint32_t g_aoc_logged;     /* bit per answered command */
static uint32_t g_aoc_err_logged; /* bit per command answered with an error */
static uint32_t g_aoc_domain_logged;
static uint32_t g_aoc_sys_logged; /* the console's list could not be read */

/* Installed DLC asked for at most, and per request. */
#define AOC_SYS_MAX 128u
#define AOC_SYS_CHUNK 32u

/* Switch 1 ListAddOnContent(u32 offset, u32 count, u64 pid placeholder),
   the process ID in the special header, one B buffer of s32: count indices
   from offset into out. Returns the result; *written is how many. */
static uint32_t aoc_list_call(const O2nIpcCall *c, void *msg, size_t cap, uint32_t offset,
                              int32_t *out, uint32_t count, uint32_t *written)
{
    *written = 0;
    if (!c->send || cap < 0x50) {
        return O2N_IPC_RC_UNKNOWN_COMMAND;
    }
    uint8_t *b = (uint8_t *)msg;
    uint64_t a = (uint64_t)(uintptr_t)out, size = (uint64_t)count * 4;
    o2n_memset(b, 0, 0x50);
    o2n_wr32(b, 4 | (1u << 24));       /* Request, one B buffer */
    o2n_wr32(b + 4, 12 | 0x80000000u); /* data words; a special header */
    o2n_wr32(b + 8, 1);                /* send the process ID (at 12) */
    o2n_wr32(b + 20, (uint32_t)size);
    o2n_wr32(b + 24, (uint32_t)a);
    o2n_wr32(b + 28, (uint32_t)(((a >> 36) & 0x3FFFFF) << 2) |
                         (uint32_t)(((size >> 32) & 0xF) << 24) |
                         (uint32_t)(((a >> 32) & 0xF) << 28));
    o2n_wr32(b + 32, MAGIC_SFCI);
    o2n_wr32(b + 40, 3);
    o2n_wr32(b + 48, offset);
    o2n_wr32(b + 52, count);
    uint32_t rc = c->send(c->send_ctx, c->handle, msg, cap);
    if (rc) {
        return rc;
    }
    O2nIpcMsg r;
    if (o2n_ipc_parse(msg, cap, O2N_IPC_RESPONSE_CMIF, &r) != 0 || !r.cmif) {
        return O2N_IPC_RC_UNKNOWN_COMMAND;
    }
    if (r.result) {
        return r.result;
    }
    if (!r.payload || r.payload_size < 4) {
        return O2N_IPC_RC_UNKNOWN_COMMAND;
    }
    uint32_t n = o2n_rd32(r.payload);
    *written = n < count ? n : count;
    return 0;
}

/* The DLC the console has installed for the game, at most AOC_SYS_MAX
   indices into sys; how many. A list that cannot be read is empty (logged
   once): the game then sees the DLC served only. */
static uint32_t aoc_installed(const O2nIpcCall *c, void *msg, size_t cap, int32_t *sys)
{
    uint32_t n = 0;
    while (c->send && n < AOC_SYS_MAX) {
        uint32_t want = AOC_SYS_MAX - n < AOC_SYS_CHUNK ? AOC_SYS_MAX - n : AOC_SYS_CHUNK;
        uint32_t got = 0;
        uint32_t rc = aoc_list_call(c, msg, cap, n, sys + n, want, &got);
        if (rc) {
            if (!__atomic_exchange_n(&g_aoc_sys_logged, 1, __ATOMIC_RELAXED)) {
                O2N_ERR("ipc %s: the console's list of installed DLC could not be read "
                        "(0x%x); the game sees the DLC served only",
                        c->name, rc);
            }
            return 0;
        }
        n += got;
        if (got < want) {
            break;
        }
    }
    return n;
}

static uint32_t aoc_bit(uint32_t cmd)
{
    return cmd < 31 ? 1u << cmd : 1u << 31;
}

static const char *aoc_name(uint32_t cmd)
{
    switch (cmd) {
    case 2:
        return "CountAddOnContent";
    case 3:
        return "ListAddOnContent";
    case 5:
        return "GetAddOnContentBaseId";
    case 7:
        return "PrepareAddOnContent";
    case 11:
        return "NotifyMountAddOnContent";
    case 12:
        return "NotifyUnmountAddOnContent";
    case 50:
        return "CheckAddOnContentMountStatus";
    default:
        return "?";
    }
}

static bool aoc_command(O2nIpcCall *c, void *msg, size_t cap)
{
    const O2nDlcSet *s = dlc_served();
    O2nIpcMsg m;
    if (!s || o2n_ipc_parse(msg, cap, O2N_IPC_REQUEST, &m) != 0 || !m.cmif) {
        return false;
    }
    uint32_t cmd = c->req.cmd;
    O2nAocReq r;
    if (o2n_dlc_aoc(s, cmd, m.payload, m.payload ? m.payload_size : 0, &r) == O2N_AOC_FORWARD) {
        return false;
    }
    uint8_t out[8];
    uint32_t out_size = 0, result = 0;
    uint32_t h0 = o2n_rd32(msg), h1 = o2n_rd32((const uint8_t *)msg + 4); /* for the error line */
    char what[96];
    what[0] = 0;
    /* The game's B buffer, read before the service is asked on msg. */
    uint64_t ba = 0, bs = 0;
    bool have_b = r.answer == O2N_AOC_LIST && ab_desc(msg, cap, 1, 0, &ba, &bs);
    int32_t sys[AOC_SYS_MAX];
    uint32_t nsys = r.answer == O2N_AOC_COUNT || (r.answer == O2N_AOC_LIST && have_b)
                        ? aoc_installed(c, msg, cap, sys)
                        : 0;
    if (r.answer == O2N_AOC_COUNT) {
        uint32_t n = o2n_dlc_count(s, sys, nsys);
        o2n_wr32(out, n);
        out_size = 4;
        o2n_snprintf(what, sizeof(what), "%u (%u served, %u installed on the console)", n,
                     s->count, nsys);
    } else if (r.answer == O2N_AOC_BASE) {
        o2n_wr64(out, s->base);
        out_size = 8;
        o2n_snprintf(what, sizeof(what), "%016lx", (unsigned long)s->base);
    } else if (r.answer == O2N_AOC_LIST) {
        /* The indices go straight into the game's B buffer; at most every
           served and installed one fits. */
        bool ok = have_b;
        uint64_t most = (uint64_t)O2N_DLC_MAX + AOC_SYS_MAX;
        uint32_t room = !ok ? 0 : bs / 4 < most ? (uint32_t)(bs / 4) : (uint32_t)most;
        uint32_t want = r.count < room ? r.count : room;
        ok = ok && (!want || (g_writable && g_writable(ba, (uint64_t)want * 4)));
        if (!ok) {
            result = O2N_IPC_RC_UNKNOWN_COMMAND;
        } else {
            uint32_t n =
                o2n_dlc_list(s, sys, nsys, r.offset, want, (uint8_t *)(uintptr_t)ba, want);
            o2n_wr32(out, n);
            out_size = 4;
            o2n_snprintf(what, sizeof(what),
                         "%u written from offset %u (%u asked, room for %u; %u installed on "
                         "the console)",
                         n, r.offset, r.count, room, nsys);
        }
    } else if (cmd == 7) {
        o2n_snprintf(what, sizeof(what), "index %d served", (int)r.index);
    } else if (cmd == 11 || cmd == 12) {
        o2n_snprintf(what, sizeof(what), "%016lx served", (unsigned long)r.data_id);
    } else {
        o2n_snprintf(what, sizeof(what), "done");
    }
    if (!write_plain_reply(msg, cap, result, result ? NULL : out, result ? 0 : out_size, NULL,
                           0)) {
        return false;
    }
    uint32_t bit = aoc_bit(cmd);
    if (result) {
        if (!(__atomic_fetch_or(&g_aoc_err_logged, bit, __ATOMIC_RELAXED) & bit)) {
            O2N_ERR("ipc %s command %u %s: its B buffer is missing or not writable (header "
                    "0x%08x 0x%08x); answered with 0x%x",
                    c->name, cmd, aoc_name(cmd), h0, h1, result);
        }
    } else if (!(__atomic_fetch_or(&g_aoc_logged, bit, __ATOMIC_RELAXED) & bit)) {
        O2N_INFO("ipc %s command %u %s: answered by the runtime from the DLC served: %s", c->name,
                 cmd, aoc_name(cmd), what);
    }
    c->local = true;
    return true;
}

/* --- ldr:ro (o2n_ipc_set_ro) ---------------------------------------------
   The SDK's proxy (nn::ro) sends plain CMIF requests, each with the process
   ID (the kernel's special header) and a placeholder for it as the first
   argument word:
     0  MapManualLoadModuleMemory(nro_address, nro_size, bss_address, bss_size)
          -> the module's address
     1  UnmapManualLoadModuleMemory(module address)
     2  RegisterModuleInfo(nrr_address, nrr_size)
     3  UnregisterModuleInfo(nrr_address)
     4  RegisterProcessHandle(copy handle: the process)
     10 RegisterProcessModuleInfo(nrr_address, nrr_size, copy handle)
   The copy handles stay the game's: nothing is sent, so nothing moves. */
static O2nIpcFn g_ro_serve;
static O2nIpcRunFn g_ro_run;
static uint32_t g_ro_timeout_ms;
static uint32_t g_ro_logged; /* bit per command */

void o2n_ipc_set_ro(O2nIpcFn serve, O2nIpcRunFn run, uint32_t timeout_ms)
{
    g_ro_run = run;
    g_ro_timeout_ms = timeout_ms;
    __atomic_store_n(&g_ro_serve, serve, __ATOMIC_RELEASE);
}

/* A control request (QueryPointerBufferSize) on the real session: one round
   trip to the system's ro, which answers it without any state. */
static void ro_round_trip(O2nIpcCall *c, void *msg, size_t cap)
{
    if (!c->send || cap < 0x40) {
        return;
    }
    uint8_t *m = (uint8_t *)msg;
    o2n_memset(m, 0, 0x40);
    o2n_wr32(m, 5);     /* Control */
    o2n_wr32(m + 4, 8); /* padding, CMIF header, no arguments */
    o2n_wr32(m + 16, MAGIC_SFCI);
    o2n_wr32(m + 24, 3); /* QueryPointerBufferSize */
    c->send(c->send_ctx, c->handle, msg, cap);
}

static bool ro_command(O2nIpcCall *c, void *msg, size_t cap)
{
    static const uint8_t k_args[11] = {4, 1, 2, 1, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 2};
    static const char *const k_names[11] = {
        "MapManualLoadModuleMemory", "UnmapManualLoadModuleMemory", "RegisterModuleInfo",
        "UnregisterModuleInfo", "RegisterProcessHandle", NULL, NULL, NULL, NULL, NULL,
        "RegisterProcessModuleInfo"};
    uint32_t cmd = c->req.cmd;
    uint32_t n = cmd < 11 ? k_args[cmd] : 0xff;
    const char *what = cmd < 11 && k_names[cmd] ? k_names[cmd] : "unknown";
    uint32_t result = O2N_IPC_RC_UNKNOWN_COMMAND;
    O2nIpcRoReq q;
    o2n_memset(&q, 0, sizeof(q));
    q.cmd = cmd;
    const char *why = NULL;
    O2nIpcMsg m;
    if (n == 0xff) {
        why = "a command ldr:ro does not have";
    } else if (o2n_ipc_parse(msg, cap, O2N_IPC_REQUEST, &m) != 0 || !m.send_pid ||
               m.payload_size < 8 + 8 * (size_t)n) {
        why = "the request lacks the process ID or arguments";
    } else {
        for (uint32_t k = 0; k < n; k++) {
            q.arg[k] = o2n_rd64(m.payload + 8 + 8 * k);
        }
        if (cmd == 4) {
            ro_round_trip(c, msg, cap);
            result = 0;
        } else if (!__atomic_load_n(&g_ro_serve, __ATOMIC_ACQUIRE) || !g_ro_run) {
            why = "no ldr:ro in the runtime";
        } else {
            result = g_ro_run(g_ro_serve, &q, g_ro_timeout_ms);
        }
    }
    uint8_t out[8];
    uint32_t out_size = 0;
    if (cmd == 0 && result == 0) {
        o2n_wr64(out, q.out);
        out_size = 8;
    }
    if (!write_plain_reply(msg, cap, result, out, out_size, NULL, 0)) {
        return false;
    }
    uint32_t bit = 1u << (cmd < 31 ? cmd : 31);
    if (!(__atomic_fetch_or(&g_ro_logged, bit, __ATOMIC_RELAXED) & bit) || result) {
        if (why) {
            O2N_ERR("ipc %s command %u (%s): %s; answered with 0x%x", c->name, cmd, what, why,
                    result);
        } else {
            O2N_INFO("ipc %s command %u (%s, 0x%lx 0x%lx 0x%lx 0x%lx): answered by the runtime's "
                     "ldr:ro -> 0x%x%s",
                     c->name, cmd, what, (unsigned long)q.arg[0], (unsigned long)q.arg[1],
                     (unsigned long)q.arg[2], (unsigned long)q.arg[3], result,
                     cmd == 4 ? " (after one round trip to the system's ro)" : "");
        }
    }
    c->local = true;
    return true;
}

/* IStorage of a RomFS: the game's own (image 0) or a DLC's (image 1 +
   slot). Reads go to the image's read function, which may use the thread's
   message buffer: everything needed from the request is copied out first. */
static bool rom_storage_command(const O2nIpcCall *c, uint32_t cmd, const O2nIpcMsg *m,
                                uint8_t *out, uint32_t *out_size, uint32_t *result)
{
    const O2nIpcRomStorage *rs = NULL;
    const O2nDlcSet *dlc = c->image ? dlc_served() : NULL;
    uint32_t slot = c->image ? c->image - 1u : 0;
    if (!c->image) {
        rs = __atomic_load_n(&g_rom, __ATOMIC_ACQUIRE);
    } else if (dlc && slot < dlc->count) {
        rs = (const O2nIpcRomStorage *)dlc->items[slot].data;
    }
    if (!rs) {
        return false;
    }
    if (cmd == 4) { /* GetSize */
        o2n_wr64(out, rs->size);
        *out_size = 8;
        *result = 0;
        return true;
    }
    if (cmd == 2) { /* Flush: a read-only image has nothing to write back */
        *result = 0;
        return true;
    }
    if (cmd != 0 || m->payload_size < 16) {
        return false;
    }
    uint64_t off = o2n_rd64(m->payload), size = o2n_rd64(m->payload + 8);
    uint64_t addr = m->recv_addr, cap = m->num_recv ? m->recv_size : 0;
    if (size > cap) {
        size = cap;
    }
    if (!m->num_recv || !addr) {
        *result = O2N_FS_RC_NULLPTR_ARGUMENT; /* no buffer to read into */
    } else if ((int64_t)off < 0) {
        *result = O2N_FS_RC_INVALID_OFFSET;
    } else if (off > rs->size || size > rs->size - off) {
        *result = O2N_FS_RC_OUT_OF_RANGE;
    } else {
        *result = size ? rs->read(rs->ctx, off, addr, size) : 0;
    }
    if (!c->image) {
        if (__atomic_fetch_add(&g_rom_reads_logged, 1, __ATOMIC_RELAXED) < 16 || *result) {
            O2N_INFO("ipc %s.%u IStorage (RomFS) Read(0x%lx, 0x%lx) into 0x%lx (buffer 0x%lx, "
                     "mode %u) -> 0x%x",
                     c->name, c->req.object_id, (unsigned long)off, (unsigned long)size,
                     (unsigned long)addr, (unsigned long)cap, m->recv_mode, *result);
        }
    } else if (__atomic_fetch_add(&g_dlc_reads_logged[slot], 1, __ATOMIC_RELAXED) < DLC_LOGS ||
               *result) {
        O2N_INFO("ipc %s.%u IStorage (DLC %016lx RomFS) Read(0x%lx, 0x%lx) into 0x%lx (buffer "
                 "0x%lx) -> 0x%x",
                 c->name, c->req.object_id, (unsigned long)dlc->items[slot].id,
                 (unsigned long)off, (unsigned long)size, (unsigned long)addr,
                 (unsigned long)cap, *result);
    }
    return true;
}

/* Commands of local interfaces that the runtime implements. msg still holds
   the request. Returns false for the others, else sets *result. Names are
   the SDK functions that send them (nn::oe). */
static bool local_command(const O2nIpcCall *c, uint32_t cmd, const void *msg, size_t cap,
                          uint8_t *out, uint32_t *out_size, uint32_t *result)
{
    O2nIpcMsg m;
    if (o2n_ipc_parse(msg, cap, O2N_IPC_REQUEST, &m) != 0 || !m.cmif || !m.payload) {
        return false;
    }
    *out_size = 0;
    *result = 0;
    if (c->iface == O2N_IF_FS_ROM_STORAGE) {
        return rom_storage_command(c, cmd, &m, out, out_size, result);
    }
    if (c->iface == O2N_IF_AM_GFX_SCALING && cmd == 1050 && m.payload_size >= 1) {
        uint32_t on = m.payload[0] & 1;
        __atomic_store_n(&g_gfx_notify, on, __ATOMIC_RELAXED);
        if (first_seen(c->iface, cmd, 4)) {
            O2N_INFO("ipc %s IGraphicsScalingParametersFunctions 1050 "
                     "SetGraphicsScaleChangedNotificationEnabled(%u): done; the runtime's "
                     "graphics scale never changes, so the notification is never due",
                     c->name, on);
        }
        return true;
    }
    if (c->iface == O2N_IF_AM_GFX_SCALING && cmd == 10) {
        /* nn::oe::GetCurrentGraphicsScale accepts 10, 20 or 30 in the first
           word (scale 0, 1, 2) and aborts on anything else. The runtime
           reports the lowest. The other two words' meaning is unknown. */
        o2n_wr32(out, 10);
        o2n_wr32(out + 4, 0);
        o2n_wr32(out + 8, 0);
        *out_size = 12;
        if (first_seen(c->iface, cmd, 4)) {
            O2N_INFO("ipc %s IGraphicsScalingParametersFunctions 10 GetGraphicsScalingParameters: "
                     "reporting scale 10, the lowest the SDK accepts (a runtime choice); the "
                     "other 8 bytes are 0, meaning unknown",
                     c->name);
        }
        return true;
    }
    return false;
}

/* --- fsp-srv: an IFile Read into a buffer far larger than its file ---------
   IFile Read (0): u32 option, u32 padding, s64 offset, s64 size and one B
   buffer of size bytes; the reply's s64 is the bytes read, up to the end of
   the file. The kernel maps the whole buffer for the service, so with lazy
   memory the gate maps all of it first, also where the service writes
   nothing. A game may read a small file into a fixed buffer of hundreds of
   MiB (Pokopia reads a save file into 220 MiB): with the game's memory
   nearly full, that map fails, the kernel refuses the request and the SDK
   aborts. Only a request laid out as the SDK sends it is cut: a domain
   request with that one buffer, no special header and 40 bytes of CMIF data
   (header and arguments). Any other read of more than 16 MiB on an IFile is
   left as it is, with a log line that says why. */
#define FILE_READ_DATA 40u
#define CLIP_MSG_MAX 0x100u

static uint32_t g_clip_count, g_clip_kept;

static bool clip_kept(uint32_t handle, uint32_t obj, uint64_t size, const char *why,
                      uint32_t value)
{
    uint32_t n = __atomic_add_fetch(&g_clip_kept, 1, __ATOMIC_RELAXED);
    if (n <= 8 || (n & 255) == 0) {
        char name[O2N_IPC_NAME_MAX];
        o2n_ipc_handle_name(handle, name, sizeof(name));
        O2N_INFO("ipc %s.%u IFile Read into a buffer of %lu KiB not cut: %s (0x%x; %u such "
                 "reads so far)",
                 name, obj, (unsigned long)(size >> 10), why, value, n);
    }
    return false;
}

bool o2n_ipc_clip_file_read(uint32_t handle, void *msg, size_t cap, O2nIpcSendFn send,
                            void *send_ctx)
{
    uint8_t *b = (uint8_t *)msg;
    if (!send || cap < 0x50) {
        return false;
    }
    uint32_t h0 = o2n_rd32(b), h1 = o2n_rd32(b + 4);
    /* A Request (4; the Switch 2 SDK sends RequestWithContext, 6) with a B
       buffer. */
    uint32_t type = h0 & 0xFFFF;
    if ((type != 4 && type != 6) || !((h0 >> 24) & 15)) {
        return false;
    }
    O2nIpcMsg m;
    uint8_t image = 0;
    if (o2n_ipc_parse(msg, cap, O2N_IPC_REQUEST, &m) != 0 || !m.cmif || !m.domain ||
        m.control || m.domain_cmd != 1 || m.cmd != 0 || m.num_recv < 1 ||
        m.recv_size <= O2N_IPC_CLIP_READ_MIN ||
        obj_iface(handle, m.object_id, &image) != O2N_IF_FS_FILE) {
        return false;
    }
    uint32_t obj = m.object_id;
    uint64_t buf = m.recv_size;
    /* One B buffer and no other descriptor, special header or receive list:
       the B descriptor sits right after the header. */
    if ((h0 >> 16) != (1u << 8)) {
        return clip_kept(handle, obj, buf, "other buffers too", h0 >> 16);
    }
    if ((h1 >> 31) || ((h1 >> 10) & 15)) {
        return clip_kept(handle, obj, buf, "a special header or receive list", h1);
    }
    if (m.num_in_objects || !m.payload || m.payload < b + 32 || m.payload_size < 24) {
        return clip_kept(handle, obj, buf, "objects in the request or arguments too short",
                         (uint32_t)m.payload_size);
    }
    const uint8_t *dom = m.payload - 32; /* the domain header, then the CMIF header */
    uint32_t data = (uint32_t)dom[2] | ((uint32_t)dom[3] << 8);
    if (data != FILE_READ_DATA) {
        return clip_kept(handle, obj, buf, "CMIF data of another size", data);
    }
    size_t args = (size_t)(m.payload - b);
    int64_t offset = (int64_t)o2n_rd64(b + args + 8);
    uint64_t size = o2n_rd64(b + args + 16);
    size_t len = 8 + 12 + 4 * (size_t)(h1 & 0x3FF);
    if (offset < 0 || size != buf) {
        return clip_kept(handle, obj, buf, "a negative offset or a size not the buffer's",
                         (uint32_t)(size >> 10));
    }
    if (len > cap || len > CLIP_MSG_MAX) {
        return clip_kept(handle, obj, buf, "a longer message", (uint32_t)len);
    }
    uint8_t keep[CLIP_MSG_MAX];
    o2n_memcpy(keep, b, len);

    /* GetSize (4) on the same object, then the game's request back. */
    o2n_memset(b, 0, 0x50);
    o2n_wr32(b, 4);
    o2n_wr32(b + 4, 16);
    b[16] = 1;  /* SendMessage */
    b[18] = 16; /* data size: the CMIF header, no arguments */
    o2n_wr32(b + 20, obj);
    o2n_wr32(b + 32, MAGIC_SFCI);
    o2n_wr32(b + 40, 4);
    uint32_t rc = send(send_ctx, handle, msg, cap);
    O2nIpcMsg r;
    bool ok = rc == 0 && o2n_ipc_parse(msg, cap, O2N_IPC_RESPONSE_CMIF, &r) == 0 && r.cmif &&
              r.domain && r.payload && r.payload_size >= 8;
    uint32_t got = rc ? rc : ok ? r.result : 0;
    ok = ok && r.result == 0;
    int64_t file = ok ? (int64_t)o2n_rd64(r.payload) : -1;
    o2n_memcpy(b, keep, len);
    if (!ok || file < 0) {
        return clip_kept(handle, obj, buf, "GetSize failed (kernel or result code)", got);
    }
    if (offset >= file || (uint64_t)(file - offset) >= size) {
        return clip_kept(handle, obj, buf, "the file fills the buffer, or the read starts at "
                         "its end (KiB in the file)", (uint32_t)((uint64_t)file >> 10));
    }

    /* The B descriptor right after the header: size bits 0-31 in its first
       word, bits 32-35 in bits 24-27 of its third. */
    uint64_t cut = (uint64_t)(file - offset);
    uint32_t w2 = o2n_rd32(b + 16);
    o2n_wr32(b + 8, (uint32_t)cut);
    o2n_wr32(b + 16, (w2 & ~(0xFu << 24)) | (uint32_t)(((cut >> 32) & 0xF) << 24));
    o2n_wr64(b + args + 16, cut);
    uint32_t n = __atomic_add_fetch(&g_clip_count, 1, __ATOMIC_RELAXED);
    if (n <= 8 || (n & 255) == 0) {
        char name[O2N_IPC_NAME_MAX];
        o2n_ipc_handle_name(handle, name, sizeof(name));
        O2N_INFO("ipc %s.%u IFile Read at 0x%lx: buffer of %lu KiB cut to the %lu bytes the "
                 "file holds from there (%u reads cut so far)",
                 name, obj, (unsigned long)offset, (unsigned long)(size >> 10),
                 (unsigned long)cut, n);
    }
    return true;
}

/* --- fsp-srv: the game's clones share its one session ------------------------
   Atmosphère's ams.mitm takes at most 61 fsp-srv sessions at once for every
   program it intercepts (all but the system modules: homebrew sysmodules,
   the HOME menu, applets, games). The Switch 2 SDK clones its fsp-srv
   session 4 times (5 sessions). With the launcher's own, the game's
   process holds 8, too many for the HOME menu's album to start hbmenu over
   it: ams.mitm aborts when it cannot take a session, sm then waits on it
   for ever, and the console freezes. So CloneCurrentObject (control 2) and
   CloneCurrentObjectEx (control 4) on the game's fsp-srv session are
   answered here with the same handle: the clones share the session's
   domain anyway, and the kernel queues requests from several threads on
   one session. The game's RomFS does not go through these sessions (the
   runtime serves fsp-srv 200). A close of a shared session (the close
   request and the CloseHandle that follows) drops one reference. The last
   one closes it for real. */
static bool fs_clone(O2nIpcCall *c, void *msg, size_t cap)
{
    uint32_t h = c->handle, refs = 0;
    if (cap < 64 || !sess_alias_add(h, &refs)) {
        return false;
    }
    if (!write_plain_reply(msg, cap, 0, NULL, 0, &h, 1)) {
        o2n_ipc_release_alias(h);
        return false;
    }
    c->local = true;
    if (first_seen(O2N_IF_NONE, c->req.cmd, 8)) {
        O2N_INFO("ipc %s: clone (control %u) answered with the same session, so the game holds "
                 "one fsp-srv session in ams.mitm, not one per clone (%u extra references now)",
                 c->name, c->req.cmd, refs);
    }
    return true;
}

/* A session name without the ":<command>" parts that name clones and the
   sessions commands return ("fsp-srv:2:2" -> "fsp-srv", "audren:u:0" ->
   "audren:u"). */
static size_t service_len(const char *name)
{
    size_t n = o2n_strlen(name);
    for (;;) {
        size_t k = n;
        while (k > 0 && name[k - 1] >= '0' && name[k - 1] <= '9') {
            k--;
        }
        if (k == n || k < 2 || name[k - 1] != ':') {
            return n;
        }
        n = k - 1;
    }
}

void o2n_ipc_session_census(char *out, size_t outsz, uint32_t *total)
{
    enum { CENSUS_MAX = 64 };
    static char names[CENSUS_MAX][O2N_IPC_NAME_MAX];
    static uint16_t counts[CENSUS_MAX];
    uint32_t n = 0, all = 0, other = 0;
    o2n_spin_lock(&g_lock);
    for (unsigned k = 0; k < SESS_MAX; k++) {
        if (!g_sess[k].handle) {
            continue;
        }
        all++;
        size_t len = service_len(g_sess[k].name);
        uint32_t i = 0;
        while (i < n && !(o2n_strlen(names[i]) == len &&
                          o2n_memcmp(names[i], g_sess[k].name, len) == 0)) {
            i++;
        }
        if (i == n) {
            if (n == CENSUS_MAX) {
                other++;
                continue;
            }
            o2n_memcpy(names[n], g_sess[k].name, len);
            names[n][len] = 0;
            counts[n++] = 0;
        }
        counts[i]++;
    }
    o2n_spin_unlock(&g_lock);
    size_t used = 0;
    if (outsz) {
        out[0] = 0;
    }
    for (uint32_t i = 0; i < n && used + 1 < outsz; i++) {
        int w = o2n_snprintf(out + used, outsz - used, "%s%s %u", i ? ", " : "", names[i],
                             counts[i]);
        used += w > 0 ? (size_t)w : 0;
    }
    if (other && used + 1 < outsz) {
        o2n_snprintf(out + used, outsz - used, ", %u more", other);
    }
    *total = all;
}

static uint32_t g_fs_inflight;
static uint64_t g_fs_sent, g_fs_waited;
static uint32_t g_fs_wait_max_us;

bool o2n_ipc_fs_enter(void)
{
    __atomic_add_fetch(&g_fs_sent, 1, __ATOMIC_RELAXED);
    bool busy = __atomic_fetch_add(&g_fs_inflight, 1, __ATOMIC_RELAXED) != 0;
    if (busy) {
        __atomic_add_fetch(&g_fs_waited, 1, __ATOMIC_RELAXED);
    }
    return busy;
}

void o2n_ipc_fs_leave(uint32_t waited_us)
{
    __atomic_sub_fetch(&g_fs_inflight, 1, __ATOMIC_RELAXED);
    uint32_t cur = __atomic_load_n(&g_fs_wait_max_us, __ATOMIC_RELAXED);
    while (waited_us > cur && !__atomic_compare_exchange_n(&g_fs_wait_max_us, &cur, waited_us,
                                                           true, __ATOMIC_RELAXED,
                                                           __ATOMIC_RELAXED)) {
    }
}

void o2n_ipc_fs_stats(uint64_t *sent, uint64_t *waited, uint32_t *longest_us)
{
    *sent = __atomic_load_n(&g_fs_sent, __ATOMIC_RELAXED);
    *waited = __atomic_load_n(&g_fs_waited, __ATOMIC_RELAXED);
    *longest_us = __atomic_exchange_n(&g_fs_wait_max_us, 0, __ATOMIC_RELAXED);
}

/* With a packed title, whether IFileSystemProxy command cmd opens the
   title's own data (o2n_ipc_set_title_romfs; the numbers are libnx's:
   2 OpenDataFileSystemByCurrentProcess, 200 OpenDataStorageByCurrentProcess,
   210 OpenDataStorageByCurrentProcessForBatchRead, 212
   OpenDataStorageWithProgramIndexForBatchRead; a packed title is one
   program) and is answered as for a title without a RomFS instead. 200 is
   not while the runtime serves an image for it. Logs once per command. */
static bool title_data_refused(const O2nIpcCall *c, uint32_t cmd)
{
    if (!__atomic_load_n(&g_title_romfs, __ATOMIC_ACQUIRE) ||
        (cmd != 2 && cmd != 200 && cmd != 210 && cmd != 212) ||
        (cmd == 200 && __atomic_load_n(&g_rom, __ATOMIC_ACQUIRE) != NULL)) {
        return false;
    }
    if (first_seen(O2N_IF_FS_PROXY, cmd, 11)) {
        O2N_INFO("ipc %s IFileSystemProxy command %u: the title's own RomFS holds the game's "
                 "files (a packed title); not sent, answered with 0x%x as for a title without a "
                 "RomFS",
                 c->name, cmd, O2N_FS_RC_PARTITION_NOT_FOUND);
    }
    return true;
}

/* Offline GameChat adapted from P4rfa1t/Ounce2NX 2294afd7. */
/* nn::chat::Initialize aborts on a failed open. Keep this entire domain
   local, including clones. IDs are scoped to this session. The inactive
   chat state never signals the SDK's IsChatting event. */
enum { CHAT_USER = 1, CHAT_SHIM, CHAT_LAYOUT, CHAT_CAMERA };

static bool chat_command(O2nIpcCall *c, void *msg, size_t cap, uint32_t *close_out,
                         uint32_t *n_close)
{
    const O2nIpcMsg *r = &c->req;
    uint8_t *b = msg;
    uint32_t h = 0, obj = 0, rc = O2N_IPC_RC_UNKNOWN_COMMAND;
    c->local = true;
    c->local_kernel_rc = 0xd001; /* invalid message */
    if (!c->parsed) {
        return true;
    }
    if (r->type == 2) {
        c->local_kernel_rc = O2N_IPC_KERNEL_SESSION_CLOSED;
        return true;
    }
    bool clone = r->control && (r->cmd == 2 || r->cmd == 4);
    bool event = r->domain && r->domain_cmd == 1 &&
                 ((r->object_id == CHAT_SHIM && r->cmd >= 1 && r->cmd <= 7) ||
                  (r->object_id == CHAT_LAYOUT && r->cmd == 1));
    if (c->sm_get || clone || event) {
        if (cap < (r->tipc ? 20u : event ? 64u : 48u) || !c->make_idle_handle) {
            return true;
        }
        rc = c->make_idle_handle(&h);
        if (!rc && !event && !name_handle(h, "chat:u", SESS_CHAT)) {
            close_out[(*n_close)++] = h;
            rc = O2N_IPC_RC_UNKNOWN_COMMAND;
        }
        if (rc) {
            O2N_ERR("ipc chat:u: cannot create local handle (0x%x)", rc);
            c->local_kernel_rc = rc;
            return true;
        }
        if (c->sm_get) {
            O2N_INFO("ipc chat:u: local offline session h%x", h);
        }
        if (r->tipc) {
            o2n_wr32(b, 0);
            o2n_wr32(b + 4, 0x80000001u);
            o2n_wr32(b + 8, 1u << 5);
            o2n_wr32(b + 12, h);
            o2n_wr32(b + 16, 0);
        } else if (event) {
            /* One copy handle fits before the aligned domain reply. */
            write_reply(msg, cap, 0, NULL, 0, NULL, 0);
            o2n_wr32(b + 4, 0x8000000cu);
            o2n_wr32(b + 8, 1u << 1);
            o2n_wr32(b + 12, h);
        } else {
            write_plain_reply(msg, cap, 0, NULL, 0, &h, 1);
        }
        c->local_kernel_rc = 0;
        return true;
    }
    if (r->control && r->cmif) {
        uint8_t data[4] = {0};
        if (r->cmd == 0 || r->cmd == 3) { /* ConvertToDomain, QueryPointerBufferSize */
            o2n_wr32(data, r->cmd == 0 ? CHAT_USER : 0);
            rc = 0;
        }
        if (write_plain_reply(msg, cap, rc, data, rc ? 0 : 4, NULL, 0)) {
            c->local_kernel_rc = 0;
        }
        return true;
    }
    if (!r->domain) {
        return true;
    }
    if (r->domain_cmd == 2) {
        rc = 0;
    } else if (r->domain_cmd == 1 && r->cmif) {
        if (r->object_id == CHAT_USER) {
            switch (r->cmd) {
            case 0:
                obj = CHAT_SHIM;
                break;
            case 2:
                obj = CHAT_LAYOUT;
                break;
            case 3: /* Open virtual camera with PID and AppletResourceUserId. */
                if (r->send_pid && r->domain_data_size == 24 && r->payload_size >= 8) {
                    obj = CHAT_CAMERA;
                }
                break;
            case 23: /* SetScreenSharingMode(u32), no video is shared */
                if (r->domain_data_size == 20 && r->payload_size >= 4) {
                    rc = 0;
                }
                break;
            }
        } else if (r->object_id == CHAT_LAYOUT && r->cmd == 0) {
            rc = 0; /* initialize layout shim */
        }
        if (obj) {
            rc = 0;
        }
    }
    if (write_reply(msg, cap, rc, NULL, 0, &obj, obj ? 1 : 0)) {
        c->local_kernel_rc = 0;
    }
    return true;
}

/* Opus adapter from P4rfa1t/Ounce2NX a0986c0, adapted for the local IPC buffer walker. */
/* The old hwopus manager and decoder commands 0..9 stay on the real
   service. Manager 100 opens a different, asynchronous codec protocol.
   Its domain children use guest SDK software Opus and the SDK's I/O ring.
   No libnx service state, heap allocation or worker thread is required. */
const char *const o2n_opus_names[O2N_OPUS_SYMBOLS] = {
    "_ZN2nn5codec28GetOpusDecoderWorkBufferSizeEii",
    "_ZN2nn5codec21InitializeOpusDecoderEPNS0_15OpusDecoderTypeEiiPvm",
    "_ZN2nn5codec21DecodeOpusInterleavedEPNS0_15OpusDecoderTypeEPmPiPsmPKvm",
    "_ZN2nn5codec16ResetOpusDecoderEPNS0_15OpusDecoderTypeE",
    "_ZN2nn5codec39GetOpusMultiStreamDecoderWorkBufferSizeEiiii",
    "_ZN2nn5codec32InitializeOpusMultiStreamDecoderEPNS0_26OpusMultiStreamDecoderTypeEiiiiPKhPvm",
    "_ZN2nn5codec32DecodeOpusMultiStreamInterleavedEPNS0_26OpusMultiStreamDecoderTypeEPmPiPsmPKvm",
    "_ZN2nn5codec27ResetOpusMultiStreamDecoderEPNS0_26OpusMultiStreamDecoderTypeE",
};
uintptr_t o2n_opus_sdk[O2N_OPUS_SYMBOLS];

#ifdef __SWITCH__
extern uint64_t o2n_opus_call(uintptr_t fn, const uint64_t args[8], uintptr_t stack);
#else
static uint64_t o2n_opus_call(uintptr_t fn, const uint64_t args[8], uintptr_t stack)
{
    (void)stack;
    return ((uint64_t (*)(const uint64_t *))fn)(args);
}
#endif

#define OPUS_CLIENT 0x4f330001u
#define OPUS_MANAGER 0x4f331000u
#define OPUS_STACK (128u << 10)
#define OPUS_BAD 0x7dc6fu

typedef struct {
    uint32_t domain, reader, writer, connection;
    uint32_t count, stride, inputs, outputs, slots;
    uint8_t *work, *io, *ring;
    uintptr_t stack;
    bool busy;
} OpusManager;

static OpusManager g_opus[8];
static struct {
    uint32_t handle;
    uint64_t addr, size;
} g_opus_tm[32];

static void opus_reset(void)
{
    o2n_memset(g_opus, 0, sizeof(g_opus));
    o2n_memset(g_opus_tm, 0, sizeof(g_opus_tm));
}

void o2n_opus_transfer(uint32_t handle, uint64_t addr, uint64_t size)
{
    if (!handle || !addr || size < OPUS_STACK || addr > UINT64_MAX - size) {
        return;
    }
    o2n_spin_lock(&g_lock);
    for (unsigned i = 0; i < O2N_ARRAY_SIZE(g_opus_tm); i++) {
        if (!g_opus_tm[i].handle) {
            g_opus_tm[i].handle = handle;
            g_opus_tm[i].addr = addr;
            g_opus_tm[i].size = size;
            break;
        }
    }
    o2n_spin_unlock(&g_lock);
}

/* The title uses its only SM session. Keep the anonymous port as an
   idle waitable handle, with completion state protected by g_lock. */
static void opus_drop(OpusManager *m)
{
#ifdef __SWITCH__
    if (m->writer) {
        svcCloseHandle(m->writer);
    }
#endif
    m->writer = m->connection = m->reader = 0;
}

static void opus_close(uint32_t handle)
{
    o2n_spin_lock(&g_lock);
    for (unsigned i = 0; i < O2N_ARRAY_SIZE(g_opus_tm); i++) {
        if (g_opus_tm[i].handle == handle) {
            g_opus_tm[i].handle = 0;
        }
    }
    for (unsigned i = 0; i < O2N_ARRAY_SIZE(g_opus); i++) {
        if (g_opus[i].reader == handle) {
            opus_drop(&g_opus[i]);
        }
    }
    o2n_spin_unlock(&g_lock);
}

bool o2n_opus_clear(uint32_t handle, bool reset, uint32_t *rc)
{
    if (!handle) {
        return false;
    }
    o2n_spin_lock(&g_lock);
    for (unsigned i = 0; i < O2N_ARRAY_SIZE(g_opus); i++) {
        OpusManager *m = &g_opus[i];
        if (m->reader != handle) {
            continue;
        }
        *rc = 0;
        if (m->connection) {
            m->connection = 0;
        } else if (reset) {
            *rc = 0xfa01; /* InvalidState */
        }
        o2n_spin_unlock(&g_lock);
        return true;
    }
    o2n_spin_unlock(&g_lock);
    return false;
}

static uint32_t opus_signal(OpusManager *m)
{
    o2n_spin_lock(&g_lock);
    if (m->writer) m->connection = 1;
    o2n_spin_unlock(&g_lock);
    return 0;
}

/* -2 no local event, -1 local but pending, otherwise first ready index. */
int o2n_opus_ready(const uint32_t *handles, unsigned count)
{
    int ready = -2;
    o2n_spin_lock(&g_lock);
    for (unsigned i=0; i<count && ready<0; ++i) {
        for (unsigned j=0; j<O2N_ARRAY_SIZE(g_opus); ++j) {
            OpusManager *m=&g_opus[j];
            if (handles[i] && handles[i]==m->reader) {
                ready = m->connection ? (int)i : -1;
                break;
            }
        }
    }
    o2n_spin_unlock(&g_lock);
    return ready;
}

/* The 0x120 byte parameter is a tag, sample rate, channels, frame
   duration (ns), and for multistream the stream counts and channel map. */
static uint32_t opus_instance(const uint8_t *p, OpusManager *m, uint32_t id)
{
    uint32_t type = o2n_rd32(p), rate = o2n_rd32(p + 8), ch = o2n_rd32(p + 12);
    uint32_t streams = o2n_rd32(p + 24), stereo = o2n_rd32(p + 28);
    if ((type && rate != 8000 && rate != 12000 && rate != 16000 && rate != 24000 &&
         rate != 48000) || !ch || ch > 255 || type > 2 || (type == 1 && ch > 2) ||
        (type == 2 && (!streams || streams > 255 || stereo > streams || streams + stereo > 255))) {
        return 0;
    }
    unsigned k = type == 2 ? 4 : 0;
    uint64_t args[8] = {rate, ch, streams, stereo};
    if (type && (!o2n_opus_sdk[k] || !o2n_opus_sdk[k + 1] || !o2n_opus_sdk[k + 2] ||
                 !o2n_opus_sdk[k + 3])) {
        return 0;
    }
    uint64_t size = type ? o2n_opus_call(o2n_opus_sdk[k], args, 0) : 0;
    if (size > (1u << 24) || (type && !size)) {
        return 0;
    }
    if (!m) {
        return (uint32_t)size + 128;
    }
    if (id >= m->count || size + 128 > m->stride) {
        return 0;
    }
    uint8_t *d = m->work + (size_t)id * m->stride;
    o2n_memset(d, 0, 128);
    if (type) {
        uint64_t init[8] = {(uintptr_t)(d + 64), rate, ch, streams, stereo,
                            (uintptr_t)(p + 32), (uintptr_t)(d + 128), size};
        if (type == 1) {
            init[3] = init[6];
            init[4] = size;
        }
        if ((uint32_t)o2n_opus_call(o2n_opus_sdk[k + 1], init, m->stack)) {
            return 0;
        }
    }
    o2n_wr32(d, type + 1);
    o2n_wr32(d + 4, ch);
    return 1;
}

static uint32_t opus_submit(OpusManager *m, const uint8_t *tasks, uint64_t bytes)
{
    if (!bytes || bytes % 16 || bytes / 16 > m->slots) {
        return OPUS_BAD;
    }
    uint32_t tail = o2n_rd32(m->ring + 4);
    uint32_t head = __atomic_load_n((uint32_t *)(m->ring + 68), __ATOMIC_ACQUIRE);
    uint32_t n = m->slots + 1;
    if (tail >= n || head >= n || bytes / 16 > (head + n - tail - 1) % n) {
        return OPUS_BAD;
    }
    for (uint64_t pos = 0; pos < bytes; pos += 16) {
        const uint8_t *t = tasks + pos;
        uint32_t id = o2n_rd32(t) >> 16, buf = o2n_rd32(t + 4) & 65535;
        uint32_t len = o2n_rd32(t + 8);
        if (id >= m->count || buf >= m->slots || len > m->inputs) {
            return OPUS_BAD;
        }
    }
    for (uint64_t pos = 0; pos < bytes; pos += 16) {
        const uint8_t *t = tasks + pos;
        uint32_t id = o2n_rd32(t) >> 16, buf = o2n_rd32(t + 4) & 65535;
        uint32_t len = o2n_rd32(t + 8), result = OPUS_BAD, produced = 0;
        uint8_t *d = m->work + (size_t)id * m->stride;
        uint8_t *in = m->io + (size_t)buf * ((uint64_t)m->inputs + m->outputs);
        uint8_t *out = in + m->inputs;
        uint32_t tag = o2n_rd32(d), ch = o2n_rd32(d + 4);
        if (tag == 1 && len <= m->outputs) {
            o2n_memcpy(out, in, len);
            produced = len;
            result = 0;
        } else if ((tag == 2 || tag == 3) && ch && ch <= 255) {
            unsigned k = tag == 3 ? 4 : 0;
            uint64_t consumed = 0;
            int32_t frames = 0;
            uint64_t args[8] = {(uintptr_t)(d + 64), (uintptr_t)&consumed, (uintptr_t)&frames,
                                (uintptr_t)out, m->outputs, (uintptr_t)in, len};
            if (t[12]) {
                o2n_opus_call(o2n_opus_sdk[k + 3], args, m->stack);
            }
            if (!(uint32_t)o2n_opus_call(o2n_opus_sdk[k + 2], args, m->stack) &&
                frames >= 0 && (uint64_t)frames * ch * 2 <= m->outputs) {
                produced = (uint32_t)frames * ch * 2;
                result = 0;
            }
        }
        uint8_t *entry = m->ring + 128 + tail * 64;
        o2n_memcpy(entry, t, 8);
        o2n_wr64(entry + 8, 0);
        o2n_wr32(entry + 16, produced);
        o2n_wr32(entry + 20, result);
        tail = (tail + 1) % n;
    }
    __atomic_store_n((uint32_t *)(m->ring + 4), tail, __ATOMIC_RELEASE);
    return opus_signal(m);
}

static uint32_t opus_open(O2nIpcCall *c, const uint8_t *p, uint32_t domain,
                          uint32_t *obj, uint32_t *reader, uint32_t *id)
{
    uint64_t tm = o2n_rd64(p + 96), addr = o2n_rd64(p + 104), size = o2n_rd64(p + 112);
    uint32_t io = o2n_rd32(p + 36), ring = o2n_rd32(p + 44);
    uint32_t stride = o2n_rd32(p + 52), count = o2n_rd32(p + 56);
    uint32_t input = o2n_rd32(p + 60), output = o2n_rd32(p + 64), slots = o2n_rd32(p + 68);
    if (o2n_rd32(p) != 1 || !count || count > 65535 || !slots || slots > 255 ||
        !input || !output || stride < 128 || ((addr | io | ring | stride) & 63) ||
        tm < OPUS_STACK || (uint64_t)stride * count > tm - OPUS_STACK ||
        !addr || addr > UINT64_MAX - size || size > UINT32_MAX ||
        io + ((uint64_t)input + output) * slots > ring ||
        ring + 128ull + (slots + 1ull) * 64 > size ||
        (g_writable && !g_writable(addr, size))) {
        return OPUS_BAD;
    }
    uint32_t rc = OPUS_BAD;
    o2n_spin_lock(&g_lock);
    uintptr_t base = 0;
    for (unsigned i = 0; i < O2N_ARRAY_SIZE(g_opus_tm); i++) {
        if (g_opus_tm[i].handle == c->req.handles[0] && g_opus_tm[i].size == tm &&
            g_opus_tm[i].addr + tm == addr) {
            base = g_opus_tm[i].addr;
            break;
        }
    }
    for (unsigned i = 0; base && i < O2N_ARRAY_SIZE(g_opus); i++) {
        OpusManager *m = &g_opus[i];
        if (m->domain || m->busy) {
            continue;
        }
        uint32_t writer = 0;
#ifdef __SWITCH__
        rc = svcCreatePort(reader, &writer, 1, false, NULL);
#else
        rc = c->make_idle_handle ? c->make_idle_handle(reader) : OPUS_BAD;
        writer = *reader;
#endif
        if (!rc) {
            m->domain = domain;
            m->writer = writer;
            m->reader = *reader;
            m->count = count;
            m->stride = stride;
            m->inputs = input;
            m->outputs = output;
            m->slots = slots;
            m->work = (uint8_t *)base;
            m->stack = base + OPUS_STACK;
            m->work += OPUS_STACK;
            m->io = (uint8_t *)(uintptr_t)(addr + io);
            m->ring = (uint8_t *)(uintptr_t)(addr + ring);
            *id = i;
            *obj = OPUS_MANAGER + i;
        }
        break;
    }
    o2n_spin_unlock(&g_lock);
    return rc;
}

static bool opus_command(O2nIpcCall *c, void *msg, size_t cap)
{
    O2nIpcMsg r;
    if (!c->parsed || !c->req.domain || c->req.control ||
        o2n_memcmp(c->name, "hwopus", 6) || (c->name[6] && c->name[6] != ':') ||
        o2n_ipc_parse(msg, cap, O2N_IPC_REQUEST, &r)) {
        return false;
    }
    bool client = r.object_id == OPUS_CLIENT;
    uint32_t index = r.object_id - OPUS_MANAGER;
    bool manager = index < O2N_ARRAY_SIZE(g_opus);
    if (!client && !manager && !(r.domain_cmd == 1 && r.cmd == 100)) {
        return false;
    }
    c->local = true;
    c->local_kernel_rc = 0xd001;
    if (cap < 64) {
        return true;
    }
    uint32_t rc = O2N_IPC_RC_UNKNOWN_COMMAND, obj = 0, reader = 0, value = 0, length = 0;
    uint32_t domain = domain_make(c->handle);
    FirstBuf buf = {0};
    int buffers = walk_buffers(msg, cap, true, first_buf, &buf);
    bool input = buffers == 1 && buf.addr && buf.size <= 255 * 16 &&
                 (!g_readable || g_readable(buf.addr, buf.size));
    bool valid = r.domain_cmd == 1 && r.cmif && !r.num_in_objects && !r.num_move &&
                 r.domain_data_size >= 16 && r.domain_data_size - 16u <= r.payload_size;
    if (domain && !client && !manager && valid && r.domain_data_size == 16 && !r.num_copy) {
        obj = OPUS_CLIENT;
        rc = 0;
        if (first_seen(O2N_IF_NONE, 100, 10)) {
            O2N_INFO("ipc hwopus: local asynchronous codec client using SDK software decoders");
        }
    } else if (domain && client) {
        if (r.domain_cmd == 2) {
            rc = 0;
        } else if (valid && !r.num_copy && r.cmd == 0 && input && buf.size == 0x120) {
            value = opus_instance((const uint8_t *)(uintptr_t)buf.addr, NULL, 0);
            length = 4;
            rc = value ? 0 : OPUS_BAD;
        } else if (valid && !r.num_copy && r.cmd == 1 && r.domain_data_size == 20) {
            value = OPUS_STACK;
            length = 4;
            rc = 0;
        } else if (valid && r.cmd == 10 && r.num_copy == 2 && r.domain_data_size == 144) {
            rc = opus_open(c, r.payload, domain, &obj, &reader, &value);
            length = 4;
        }
    } else if (domain && manager) {
        OpusManager *m = &g_opus[index];
        o2n_spin_lock(&g_lock);
        bool acquired = !m->busy && m->domain == domain;
        if (acquired) {
            m->busy = true;
        }
        o2n_spin_unlock(&g_lock);
        if (acquired) {
            if (valid && !r.num_copy) {
                if (r.cmd == 0 && r.domain_data_size == 20 && input && buf.size == 0x120) {
                    rc = opus_instance((const uint8_t *)(uintptr_t)buf.addr, m,
                                       o2n_rd32(r.payload)) ? 0 : OPUS_BAD;
                } else if (r.cmd == 1 && r.domain_data_size == 20) {
                    uint32_t id = o2n_rd32(r.payload);
                    if (id < m->count) {
                        o2n_wr32(m->work + (size_t)id * m->stride, 0);
                        rc = 0;
                    }
                } else if (r.cmd == 10 && input) {
                    rc = opus_submit(m, (const uint8_t *)(uintptr_t)buf.addr, buf.size);
                }
            }
            o2n_spin_lock(&g_lock);
            if (r.domain_cmd == 2) {
                opus_drop(m);
                m->domain = 0;
                rc = 0;
            }
            m->busy = false;
            o2n_spin_unlock(&g_lock);
        }
    }
    uint8_t data[4];
    if ((client || manager) && r.domain_cmd == 1 &&
        first_seen(O2N_IF_NONE, (r.cmd & 0xff) | (manager ? 256 : 0) | (rc ? 512 : 0), 14)) {
        O2N_INFO("ipc hwopus: %s cmd %u result 0x%x input %lu bytes",
                 client ? "client" : "manager", r.cmd, rc, (unsigned long)buf.size);
    }
    o2n_wr32(data, value);
    if (write_reply(msg, cap, rc, data, rc ? 0 : length, &obj, obj ? 1 : 0)) {
        if (reader) {
            uint8_t *b = msg;
            o2n_wr32(b + 4, 0x8000000eu);
            o2n_wr32(b + 8, 2);
            o2n_wr32(b + 12, reader);
        }
        c->local_kernel_rc = 0;
    }
    return true;
}

bool o2n_ipc_local(O2nIpcCall *c, void *msg, size_t cap, uint32_t *close_out, uint32_t *n_close)
{
    *n_close = 0;
    if (opus_command(c, msg, cap)) {
        return true;
    }
    if ((c->sm_get && o2n_strcmp(c->sm_name, "chat:u") == 0) ||
        (c->parsed && sess_kind(c->handle) == SESS_CHAT)) {
        return chat_command(c, msg, cap, close_out, n_close);
    }
    /* The close request of a shared fsp-srv session: the session stays open
       for the game's other references (fs_clone). */
    if (c->parsed && c->req.type == 2 && sess_aliases(c->handle)) {
        c->local = true;
        c->local_kernel_rc = O2N_IPC_KERNEL_SESSION_CLOSED; /* as a real close ends */
        return true;
    }
    uint8_t kind = c->parsed && c->req.cmif && !c->req.tipc ? sess_kind(c->handle) : SESS_PLAIN;
    c->fs = kind == SESS_FS;
    if (kind == SESS_FS && c->req.control && (c->req.cmd == 2 || c->req.cmd == 4)) {
        return fs_clone(c, msg, cap);
    }
    /* A packed title's own data on fsp-srv before it is a domain (the domain
       form is below): never sent. */
    if (kind == SESS_FS && !c->req.control && !c->req.domain &&
        title_data_refused(c, c->req.cmd)) {
        if (!write_plain_reply(msg, cap, O2N_FS_RC_PARTITION_NOT_FOUND, NULL, 0, NULL, 0)) {
            return false;
        }
        for (uint32_t k = c->req.num_copy; k < c->req.num_copy + c->req.num_move &&
                                           k < O2N_IPC_MAX_HANDLES;
             k++) {
            close_out[(*n_close)++] = c->req.handles[k];
        }
        c->local = true;
        return true;
    }
    if (kind == SESS_RO && !c->req.control && !c->req.domain) {
        return ro_command(c, msg, cap);
    }
    if (kind == SESS_PL && !c->req.control && !c->req.domain && c->req.cmd >= 2000) {
        return pl_command(c, msg, cap);
    }
    if (kind == SESS_AOC) {
        if (c->req.domain || (c->req.control && c->req.cmd == 0)) {
            if (!__atomic_exchange_n(&g_aoc_domain_logged, 1, __ATOMIC_RELAXED)) {
                O2N_ERR("ipc %s: a domain request on the game's aoc:u session, which the runtime "
                        "answers on a plain session only (the SDK's proxy is plain); it goes to "
                        "the service, which does not know the DLC served",
                        c->name);
            }
            return false;
        }
        if (!c->req.control) {
            return aoc_command(c, msg, cap);
        }
    }
    if (kind == SESS_AUD) {
        if (c->req.control) {
            if (c->req.cmd == 0 && first_seen(O2N_IF_NONE, 0, 6)) {
                O2N_ERR("ipc %s: the game makes its aud:u session a domain, which the "
                        "runtime's aud:u bridge does not expect (the SDK's proxy is plain)",
                        c->name);
            }
            return false; /* to the session's real service */
        }
        if (!c->req.domain) {
            return aud_command(c, msg, cap);
        }
    }
    if (!c->parsed || c->req.control || c->req.tipc || !c->req.domain) {
        return false;
    }
    if (c->req.domain_cmd != 2 && !c->req.cmif) {
        return false;
    }
    uint32_t id = c->req.object_id;
    bool local_target = is_local_id(id);
    uint32_t cmd = c->sent_as >= 0 ? (uint32_t)c->sent_as : c->req.cmd;
    uint32_t result = O2N_IPC_RC_UNKNOWN_COMMAND;
    uint32_t out_obj = 0;
    O2nIface out_iface = O2N_IF_NONE; /* NONE: the command's child interface */
    uint8_t out_image = 0;
    uint8_t out_data[16];
    uint32_t out_size = 0;

    if (c->req.domain_cmd == 2) {
        /* Close: a local object is closed here; a real one goes to the
           service (and is dropped from the table on its reply). */
        if (!local_target) {
            return false;
        }
        obj_del(c->handle, id);
        result = 0;
    } else if (c->req.domain_cmd != 1) {
        return false;
    } else {
        bool passes_local = false;
        for (uint32_t k = 0; k < c->req.num_in_objects && k < 4; k++) {
            passes_local |= is_local_id(c->req.in_objects[k]);
        }
        O2nIface iface = c->iface;
        if (passes_local && !local_target) {
            if (first_seen(iface, cmd, 3)) {
                O2N_ERR("ipc %s.%u %s command %u passes a runtime-local object to the service; "
                        "answered here with 0x%x",
                        c->name, id, o2n_iface_name(iface), cmd, result);
            }
        } else if (local_target || o2n_iface_local(iface)) {
            uint32_t lrc;
            if (local_command(c, cmd, msg, cap, out_data, &out_size, &lrc)) {
                result = lrc;
            } else if (first_seen(iface, cmd, 1)) {
                O2N_INFO("ipc %s.%u %s command %u: runtime-local object; not implemented, "
                         "answered with 0x%x",
                         c->name, id, o2n_iface_name(iface), cmd, result);
            }
        } else {
            /* fsp-srv 202 OpenDataStorageByDataId for a DLC served: a local
               IStorage of its image. Any other data ID goes on as before. */
            const O2nDlcSet *dlc = iface == O2N_IF_FS_PROXY && cmd == 202 ? dlc_served() : NULL;
            O2nIpcMsg m;
            uint64_t data_id = 0;
            uint8_t storage = 0;
            int slot = dlc && o2n_ipc_parse(msg, cap, O2N_IPC_REQUEST, &m) == 0 && m.payload
                           ? o2n_dlc_data_storage(dlc, m.payload, m.payload_size, &data_id,
                                                  &storage)
                           : -1;
            if (slot >= 0) {
                out_obj = local_id_new();
                out_iface = O2N_IF_FS_ROM_STORAGE;
                out_image = (uint8_t)(slot + 1);
                result = 0;
                if (__atomic_fetch_add(&g_dlc_opens_logged[slot], 1, __ATOMIC_RELAXED) <
                    DLC_LOGS) {
                    O2N_INFO("ipc %s.%u %s command 202 OpenDataStorageByDataId(storage %u, "
                             "%016lx): answered by the runtime, local IStorage object 0x%x of "
                             "the DLC's RomFS",
                             c->name, id, o2n_iface_name(iface), storage, (unsigned long)data_id,
                             out_obj);
                }
                goto reply;
            }
            /* A packed title's own data is the game's files, not the game's
               RomFS: never sent (o2n_ipc_set_title_romfs). */
            if (iface == O2N_IF_FS_PROXY && title_data_refused(c, cmd)) {
                result = O2N_FS_RC_PARTITION_NOT_FOUND;
                goto reply;
            }
            O2nCmdClass cls = o2n_iface_classify(iface, cmd);
            if (iface == O2N_IF_NONE || cls == O2N_CMD_SWITCH1) {
                return false;
            }
            if (cls == O2N_CMD_RUNTIME) {
                O2nIface child = o2n_iface_child(iface, cmd);
                bool ready = child == O2N_IF_FS_ROM_STORAGE &&
                             __atomic_load_n(&g_rom, __ATOMIC_ACQUIRE) != NULL;
                if (!ready) {
                    if (first_seen(iface, cmd, 5)) {
                        O2N_INFO("ipc %s.%u %s command %u: the runtime has nothing to serve "
                                 "it with; sending it",
                                 c->name, id, o2n_iface_name(iface), cmd);
                    }
                    return false;
                }
                out_obj = local_id_new();
                result = 0;
                O2N_INFO("ipc %s.%u %s command %u: answered by the runtime, local %s object 0x%x",
                         c->name, id, o2n_iface_name(iface), cmd, o2n_iface_name(child), out_obj);
                goto reply;
            }
            if (cls == O2N_CMD_UNCLASSIFIED) {
                if (first_seen(iface, cmd, 2)) {
                    O2N_INFO("ipc %s.%u %s command %u is in neither the Switch 1 nor the "
                             "Switch 2 table; sending it",
                             c->name, id, o2n_iface_name(iface), cmd);
                }
                return false;
            }
            O2nIface child = o2n_iface_child(iface, cmd);
            if (child != O2N_IF_NONE && o2n_iface_local(child)) {
                out_obj = local_id_new();
                result = 0;
                O2N_INFO("ipc %s.%u %s command %u (Switch 2 only): local %s object 0x%x", c->name,
                         id, o2n_iface_name(iface), cmd, o2n_iface_name(child), out_obj);
            } else if (first_seen(iface, cmd, 0)) {
                O2N_INFO("ipc %s.%u %s command %u is Switch 2 only; not sent, answered with "
                         "0x%x",
                         c->name, id, o2n_iface_name(iface), cmd, result);
            }
        }
    }
reply:
    if (!write_reply(msg, cap, result, out_data, out_size, &out_obj, out_obj ? 1 : 0)) {
        return false;
    }
    if (out_obj) {
        obj_set_image(c->handle, out_obj,
                      out_iface != O2N_IF_NONE ? out_iface : o2n_iface_child(c->iface, cmd),
                      out_image);
    }
    /* A real send moves these handles to the service; here they are closed. */
    for (uint32_t k = c->req.num_copy; k < c->req.num_copy + c->req.num_move &&
                                       k < O2N_IPC_MAX_HANDLES;
         k++) {
        close_out[(*n_close)++] = c->req.handles[k];
    }
    c->local = true;
    return true;
}

static void dump_words(const char *what, const uint8_t *b)
{
    char line[16 * 9 + 1];
    size_t p = 0;
    for (unsigned k = 0; k < 16; k++) {
        p += (size_t)o2n_snprintf(line + p, sizeof(line) - p, "%s%08x", k ? " " : "",
                                  o2n_rd32(b + 4 * k));
    }
    O2N_INFO("ipc raw %s: %s", what, line);
}

static const char *kind_of(const O2nIpcMsg *r)
{
    if (r->tipc) {
        return "tipc";
    }
    if (r->control) {
        return "ctrl";
    }
    if (r->type == 2) {
        return "close";
    }
    return r->cmif ? "cmif" : "hipc";
}

void o2n_ipc_end(O2nIpcCall *c, uint32_t kernel_rc, void *msg, size_t cap, int trace_mode)
{
    if (c->scratch) {
        if (g_scratch_free) {
            g_scratch_free(c->scratch);
        }
        c->scratch = NULL;
    }
    O2nIpcMsg resp;
    bool have_resp = false;
    uint32_t result = kernel_rc;
    if (kernel_rc == 0 && c->parsed && c->req.type != 2) {
        int mode = c->req.tipc ? O2N_IPC_RESPONSE_TIPC : O2N_IPC_RESPONSE_CMIF;
        have_resp = o2n_ipc_parse(msg, cap, mode, &resp) == 0 && (resp.cmif || resp.tipc);
        if (have_resp) {
            result = resp.result;
            if (!result && !c->req.control && !o2n_memcmp(c->name,"bsd:",4) &&
                resp.payload && resp.payload_size >= 8) {
                static unsigned seen;
                if (__atomic_fetch_add(&seen,1,__ATOMIC_RELAXED)<48 ||
                    c->req.cmd==26 || c->req.cmd==22 || c->req.cmd==23 ||
                    c->req.cmd==27 || c->req.cmd==2)
                    O2N_INFO("P316: BSD cmd %u ret %d errno %u", c->req.cmd,
                             (int32_t)o2n_rd32(resp.payload), o2n_rd32(resp.payload+4));
            }
        }
    }
    if (c->parsed && !c->req.control && !o2n_memcmp(c->name,"bsd:",4) &&
        c->req.cmd==26 && (result || !have_resp || !resp.payload || resp.payload_size<8))
        O2N_INFO("P316: BSD close no result kernel %x result %x",kernel_rc,result);
    /* A close request ends with the kernel's "connection closed" (0xf601)
       once the server has closed the session: the expected answer (libnx
       ignores it), not a failure. The game still gets the kernel's result. */
    bool closed = c->parsed && c->req.type == 2 && kernel_rc == O2N_IPC_KERNEL_SESSION_CLOSED;
    bool fail = result != 0 && !closed;
    c->result = result;

    /* ConvertCurrentObjectToDomain answers with the root object's ID. */
    if (have_resp && result == 0 && c->req.control && c->req.cmd == 0 && resp.payload &&
        resp.payload_size >= 4) {
        uint32_t d = domain_make(c->handle);
        uint32_t root = o2n_rd32(resp.payload);
        O2nIface k = o2n_iface_root(c->name);
        obj_set(c->handle, root, k);
        if (k != O2N_IF_NONE) {
            O2N_INFO("ipc %s: domain %u, root object %u (%s)", c->name, d, root,
                     o2n_iface_name(k));
        }
    }
    /* Follow the objects that known getters return (no other output data,
       so the ID is the first word after the CMIF header). */
    if (have_resp && result == 0 && !c->local && resp.domain && resp.num_out_objects >= 1 &&
        resp.payload && resp.payload_size >= 4) {
        uint32_t cmd = c->sent_as >= 0 ? (uint32_t)c->sent_as : c->req.cmd;
        O2nIface child = o2n_iface_child(c->iface, cmd);
        /* A real object never gets a local interface: the service answered
           a call the runtime could have answered (fsp-srv 200 without a
           RomFS), so its object is the service's. fs getters return the
           object and nothing else: one of no known interface (an IDirectory)
           may take the ID of an IFile whose close was not seen, which then
           loses its interface. */
        bool fs_parent = c->iface == O2N_IF_FS_PROXY || c->iface == O2N_IF_FS_FILESYSTEM;
        if (child == O2N_IF_NONE && fs_parent) {
            obj_del(c->handle, o2n_rd32(resp.payload));
        } else if (child != O2N_IF_NONE && !o2n_iface_local(child)) {
            obj_set(c->handle, o2n_rd32(resp.payload), child);
        }
    }
    if (kernel_rc == 0 && !c->local && c->req.domain && c->req.domain_cmd == 2) {
        obj_del(c->handle, c->req.object_id);
    }
    if (have_resp && result == 0 && !c->local && c->iface == O2N_IF_AM_APP_FUNCS &&
        c->req.cmd == 21 && resp.payload && resp.payload_size >= 8 &&
        resp.payload >= (const uint8_t *)msg && resp.payload + 8 <= (const uint8_t *)msg + cap) {
        desired_language((uint8_t *)msg + (resp.payload - (const uint8_t *)msg));
    }
    if (have_resp && !c->local &&
        (c->iface == O2N_IF_AM_APP_FUNCS || c->iface == O2N_IF_FS_FILESYSTEM)) {
        bool inside = resp.payload && resp.payload >= (const uint8_t *)msg &&
                      resp.payload + resp.payload_size <= (const uint8_t *)msg + cap;
        save_end(c, result, inside ? resp.payload : NULL, inside ? resp.payload_size : 0);
    }
    if (c->dump) {
        dump_words("request", g_dump_req);
        if (kernel_rc == 0 && cap >= 64) {
            dump_words("response", (const uint8_t *)msg);
        }
    }

    /* Name sessions the response hands out (a local answer named its own). */
    if (have_resp && result == 0 && resp.num_move > 0 && !c->local) {
        uint32_t h = resp.handles[resp.num_copy < O2N_IPC_MAX_HANDLES ? resp.num_copy : 0];
        if (c->sm_get) {
            o2n_ipc_name_handle(h, c->sm_name);
            if (c->aud_open) {
                sess_set_kind(h, SESS_AUD);
            } else if (o2n_strcmp(c->sm_name, "ldr:ro") == 0) {
                sess_set_kind(h, SESS_RO);
            } else if (o2n_strcmp(c->sm_name, "pl:u") == 0) {
                sess_set_kind(h, SESS_PL);
            } else if (o2n_strcmp(c->sm_name, "fsp-srv") == 0) {
                sess_set_kind(h, SESS_FS);
            } else if (o2n_strcmp(c->sm_name, "aoc:u") == 0 && dlc_served()) {
                sess_set_kind(h, SESS_AOC);
            }
        } else if (!resp.domain) {
            char sub[O2N_IPC_NAME_MAX];
            o2n_snprintf(sub, sizeof(sub), "%s:%u", c->name, c->req.cmd);
            o2n_ipc_name_handle(h, sub);
            /* CloneCurrentObject (2) and CloneCurrentObjectEx (4). */
            if (c->req.control && (c->req.cmd == 2 || c->req.cmd == 4)) {
                domain_share(c->handle, h);
                if (sess_kind(c->handle) != SESS_PLAIN) {
                    sess_set_kind(h, sess_kind(c->handle));
                }
            }
        }
    }

    if (kernel_rc == 0 && !closed) {
        applet_end(c, result);
        if (have_resp) {
            am_force_mode(c, msg, cap, &resp);
        }
        am_note(c, have_resp ? &resp : NULL);
    }
    if (trace_mode == O2N_TRACE_OFF) {
        uint32_t a, b;
        count(key_of(c->name, &c->req), c, fail, &a, &b, &c->streak);
        return;
    }
    uint32_t calls, fails;
    count(key_of(c->name, &c->req), c, fail, &calls, &fails, &c->streak);
    bool show = trace_mode == O2N_TRACE_ALL || calls < 3 || (fail && fails < 6);
    if (!show) {
        return;
    }
    char who[80];
    if (c->req.domain && c->iface != O2N_IF_NONE) {
        o2n_snprintf(who, sizeof(who), "%s.%u %s", c->name, c->req.object_id,
                     o2n_iface_name(c->iface));
    } else if (c->req.domain) {
        o2n_snprintf(who, sizeof(who), "%s.%u", c->name, c->req.object_id);
    } else {
        o2n_strlcpy(who, c->name, sizeof(who));
    }
    char extra[48] = "";
    if (c->local) {
        o2n_strlcpy(extra, c->req.domain_cmd == 2 ? " (close object, local)" : " (local)",
                    sizeof(extra));
    } else if (c->sent_as >= 0) {
        o2n_snprintf(extra, sizeof(extra), " (sent as %d)", c->sent_as);
    } else if (c->sm_get) {
        o2n_snprintf(extra, sizeof(extra), " \"%s\"", c->sm_name);
    } else if (c->req.domain && c->req.domain_cmd == 2) {
        o2n_strlcpy(extra, " (close object)", sizeof(extra));
    }
    char hs[48] = "";
    if (have_resp && (resp.num_copy || resp.num_move || resp.num_out_objects)) {
        o2n_snprintf(hs, sizeof(hs), " [copy %u move %u obj %u]", resp.num_copy, resp.num_move,
                     resp.num_out_objects);
    }
    int level = fail ? O2N_LOG_INFO : O2N_LOG_DEBUG;
    if (calls == 0) {
        level = O2N_LOG_INFO; /* first use of every command is always shown */
    }
    if (closed) {
        o2n_log(level, "ipc %s close: connection closed (kernel 0x%x, the usual answer to a close)",
                who, kernel_rc);
    } else if (kernel_rc != 0) {
        o2n_log(level, "ipc %s %s %u%s: kernel 0x%x", who, kind_of(&c->req), c->req.cmd, extra,
                kernel_rc);
    } else if (!c->parsed || !have_resp) {
        o2n_log(level, "ipc %s %s %u%s: done (type %u)", who, kind_of(&c->req), c->req.cmd,
                extra, c->req.type);
    } else {
        o2n_log(level, "ipc %s %s %u%s -> 0x%x%s", who, kind_of(&c->req), c->req.cmd, extra,
                result, hs);
    }
}
