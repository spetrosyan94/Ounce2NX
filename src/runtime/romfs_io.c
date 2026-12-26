#include <string.h>
/* RomFS reads on game threads (GAME_THREAD_OBJS: -mgeneral-regs-only, no
   libnx or libc state). See o2n/romfs_io.h. */

#include <switch/arm/counter.h>
#include <switch/arm/tls.h>
#include <switch/kernel/svc.h>
#include <switch/types.h>

#include "o2n/ipc.h"
#include "o2n/log.h"
#include "o2n/romfs_io.h"
#include "o2n/spin.h"
#include "o2n/util.h"

#define MAGIC_SFCI 0x49434653u
#define IPC_BUFFER 0x100
_Static_assert(IPC_BUFFER == O2N_ROMFS_MSG_SIZE, "one message buffer size");
#define FS_PATH_BUF 0x301 /* FS_MAX_PATH: the path buffer IFileSystem takes */

/* Unusual reads logged, each kind up to this many times. */
#define ODD_LOGS 8

/* The game's own RomFS (image 0), and every image served by number, for
   the recent-read log. */
static O2nRomfsServe g_base;
static O2nRomfsServe *g_serves[O2N_ROMFS_IMAGES] = {&g_base};
/* The base game's per-entry state of files opened when first read
   (o2n_romfs_io_set_lazy), for o2n_romfs_io_lazy_close. */
static O2nRomfsLazy *g_base_lazy;
static uint32_t g_short_logged, g_pad_logged, g_end_logged, g_touched;
static uint64_t g_reads, g_bytes;
static uint64_t sf_in,sf_out,sf_err,sf_start,sf_end,sf_off,sf_len,sf_rc,sf_bin,sf_bout;
#define SF_GET(x) __atomic_load_n(&(x),__ATOMIC_RELAXED)
#define SF_SET(x,y) __atomic_store_n(&(x),(y),__ATOMIC_RELAXED)
#define SF_INC(x) __atomic_add_fetch(&(x),1,__ATOMIC_RELAXED)
/* Observed overlap at read entry, not proof of device contention. */
uint32_t sf_writers, sf_shader_writers, sf_write_seq;
static uint32_t sf_sd[4][8][257];
static uint64_t sf_us[4][8], sf_bytes[4][8];
static void sf_sdreport(void) {
    for(unsigned w=0;w<4;w++) for(unsigned k=0;k<8;k++){
        uint32_t bins[257],total=0,cum=0;
        for(unsigned j=0;j<257;j++){bins[j]=SF_GET(sf_sd[w][k][j]);total+=bins[j];}
        if(!total) continue;
        unsigned p=0;
        for(;p<257;p++){cum+=bins[p];if((uint64_t)cum*100>=(uint64_t)95*total) break;}
        O2N_INFO("P316: SD %u %u %u %lu %lu %u",w,k,total,(unsigned long)SF_GET(sf_bytes[w][k]),(unsigned long)SF_GET(sf_us[w][k]),p);
    }
}
bool sf_recent_read(void)
{
    uint64_t end = SF_GET(sf_end);
    return SF_GET(sf_in) != SF_GET(sf_out) || (end && armGetSystemTick()-end < 38400u);
}
void sf_report(void) {
    sf_sdreport();
    uint64_t a=SF_GET(sf_start),b=SF_GET(sf_end),now=armGetSystemTick();
    O2N_INFO("P316: FS in %lu out %lu errors %lu lastRc %lx file %lu/%lu startAgeMs %lu endAgeMs %lu off %lx size %lx",SF_GET(sf_in),SF_GET(sf_out),SF_GET(sf_err),SF_GET(sf_rc),SF_GET(sf_bin),SF_GET(sf_bout),a?(now-a)/19200:0,b?(now-b)/19200:0,SF_GET(sf_off),SF_GET(sf_len));
}

static uint64_t g_read_ticks, g_read_max; /* time in reads; the longest since asked */
/* The overlay pack (o2n/romfs.h), base game only: its ranges, its file
   object, which ranges were read already (each one's first read is
   logged), bytes served. */
static const O2nRovl *g_ovl;
static uint32_t g_novl;
static O2nRomfsHandle g_ovl_pack;
static uint8_t g_ovl_seen[O2N_ROVL_MAX];
static uint64_t g_ovl_bytes;
/* Files opened when first read, of every image: under g_lazy_lock, which
   file each open slot holds (z NULL: free) and the image it belongs to,
   where the sweep for one to close goes on, and the opens and closes so
   far. */
typedef struct {
    const O2nRomfsServe *s;
    O2nRomfsLazy *z;
} Slot;
static O2nSpin g_lazy_lock = O2N_SPIN_INIT;
static Slot g_slot[O2N_ROMFS_LAZY_OPEN];
static uint32_t g_hand, g_lazy_opens, g_lazy_closes, g_open_failed;

/* Recent reads, a ring indexed by a running count; seq is the count + 1 of
   the read an entry holds, written last, so a reader can skip an entry
   that is being rewritten. off holds the image number in its top byte. */
typedef struct {
    uint64_t addr, off;
    uint32_t size, seq;
} Recent;
#define RECENT_IMAGE_SHIFT 56
static Recent g_recent[O2N_ROMFS_RECENT];
static const char *name_of(const O2nRomfsServe *s, uint32_t entry);
static uint32_t g_recent_next;

static void note_recent(uint32_t image, uint64_t off, uint64_t addr, uint64_t size)
{
    uint32_t n = __atomic_fetch_add(&g_recent_next, 1, __ATOMIC_RELAXED);
    Recent *r = &g_recent[n % O2N_ROMFS_RECENT];
    __atomic_store_n(&r->seq, 0, __ATOMIC_RELAXED);
    r->addr = addr;
    r->off = off | ((uint64_t)image << RECENT_IMAGE_SHIFT);
    r->size = size > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)size;
    __atomic_store_n(&r->seq, n + 1, __ATOMIC_RELEASE);
}

static void log_one_recent(const char *why, uint32_t ago, const Recent *r)
{
    uint32_t image = (uint32_t)(r->off >> RECENT_IMAGE_SHIFT);
    uint64_t off = r->off & ((1ull << RECENT_IMAGE_SHIFT) - 1);
    const O2nRomfsServe *s =
        image < O2N_ROMFS_IMAGES ? __atomic_load_n(&g_serves[image], __ATOMIC_ACQUIRE) : NULL;
    const O2nRomfsImage *img = s ? __atomic_load_n(&s->img, __ATOMIC_ACQUIRE) : NULL;
    char which[32] = "";
    if (image) {
        o2n_snprintf(which, sizeof(which), " of DLC image %u", image);
    }
    O2nRomfsSpan sp;
    if (img && o2n_romfs_span(img, off, r->size ? r->size : 1, &sp) &&
        sp.kind == O2N_ROMFS_SPAN_FILE) {
        O2N_INFO("romfs: %s read %u reads ago: 0x%x bytes of %s%s at +0x%lx into 0x%lx..0x%lx",
                 why, ago, r->size, name_of(s, img->files[sp.file].entry), which,
                 (unsigned long)sp.file_off, (unsigned long)r->addr,
                 (unsigned long)(r->addr + r->size));
    } else {
        O2N_INFO("romfs: %s read %u reads ago: 0x%x bytes at image 0x%lx%s (not file data) into "
                 "0x%lx..0x%lx",
                 why, ago, r->size, (unsigned long)off, which, (unsigned long)r->addr,
                 (unsigned long)(r->addr + r->size));
    }
}

void o2n_romfs_io_log_recent(uint64_t lo, uint64_t hi, uint32_t max, uint32_t latest)
{
    if (!__atomic_load_n(&g_base.img, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&g_recent_next, __ATOMIC_ACQUIRE)) {
        return;
    }
    uint32_t next = __atomic_load_n(&g_recent_next, __ATOMIC_ACQUIRE);
    uint32_t have = next < O2N_ROMFS_RECENT ? next : O2N_ROMFS_RECENT;
    uint32_t shown = 0;
    for (uint32_t ago = 1; ago <= have && shown < max; ago++) {
        uint32_t n = next - ago;
        Recent r = g_recent[n % O2N_ROMFS_RECENT];
        if (__atomic_load_n(&g_recent[n % O2N_ROMFS_RECENT].seq, __ATOMIC_ACQUIRE) != n + 1 ||
            r.seq != n + 1) {
            continue;
        }
        if (r.addr < hi && r.addr + r.size > lo) {
            log_one_recent("nearby", ago, &r);
            shown++;
        }
    }
    O2N_INFO("romfs: %u of the last %u reads wrote into 0x%lx..0x%lx", shown, have,
             (unsigned long)lo, (unsigned long)hi);
    for (uint32_t ago = 1; ago <= have && ago <= latest; ago++) {
        uint32_t n = next - ago;
        Recent r = g_recent[n % O2N_ROMFS_RECENT];
        if (r.seq == n + 1) {
            log_one_recent("latest", ago, &r);
        }
    }
}

void o2n_romfs_io_stats(uint64_t *reads, uint64_t *bytes)
{
    *reads = __atomic_load_n(&g_reads, __ATOMIC_RELAXED);
    *bytes = __atomic_load_n(&g_bytes, __ATOMIC_RELAXED);
}

uint64_t o2n_romfs_io_ticks(void)
{
    return __atomic_load_n(&g_read_ticks, __ATOMIC_RELAXED);
}

uint64_t o2n_romfs_io_take_max(void)
{
    return __atomic_exchange_n(&g_read_max, 0, __ATOMIC_RELAXED);
}

void o2n_romfs_io_files(uint32_t *read, uint32_t *total)
{
    const O2nRomfsImage *img = __atomic_load_n(&g_base.img, __ATOMIC_ACQUIRE);
    *read = __atomic_load_n(&g_touched, __ATOMIC_RELAXED);
    *total = img ? img->file_count : 0;
}

O2nRomfsServe *o2n_romfs_io_base(void)
{
    return &g_base;
}

void o2n_romfs_io_set(const O2nRomfsImage *img, const O2nRomfsHandle *handles,
                      const char *const *names, O2nRomfsFileStat *stats)
{
    g_base.handles = handles;
    g_base.names = names;
    g_base.stats = stats;
    __atomic_store_n(&g_base.img, img, __ATOMIC_RELEASE);
}

void o2n_romfs_io_set_holes(const O2nRomfsHole *holes, uint32_t n)
{
    g_base.holes = holes;
    g_base.nholes = holes ? n : 0;
}

void o2n_romfs_io_add(O2nRomfsServe *s)
{
    if (s->image > 0 && s->image < O2N_ROMFS_IMAGES) {
        __atomic_store_n(&g_serves[s->image], s, __ATOMIC_RELEASE);
    }
}

static const char *name_of(const O2nRomfsServe *s, uint32_t entry)
{
    return s && s->names && s->names[entry] ? s->names[entry] : "?";
}

/* A domain Close of object on session (the domain header only, as libnx's
   cmifMakeCloseRequest); its reply is not read. */
static void raw_close(uint32_t session, uint32_t object)
{
    uint8_t *m = (uint8_t *)armGetTls();
    o2n_memset(m, 0, IPC_BUFFER);
    o2n_wr32(m, 4u);    /* Request */
    o2n_wr32(m + 4, 8); /* 16 bytes of alignment slack and the domain header */
    uint8_t *p = m + 16;
    p[0] = 2; /* Close */
    o2n_wr32(p + 4, object);
    svcSendSyncRequest(session);
}

void o2n_romfs_io_drop(const O2nRomfsServe *s)
{
    o2n_spin_lock(&g_lazy_lock);
    for (uint32_t k = 0; k < O2N_ROMFS_LAZY_OPEN; k++) {
        if (!g_slot[k].z || g_slot[k].s != s) {
            continue;
        }
        uint32_t obj = __atomic_exchange_n(&g_slot[k].z->object, 0, __ATOMIC_SEQ_CST);
        if (obj) {
            raw_close(s->fs_session, obj);
            g_lazy_closes++;
        }
        g_slot[k].z = NULL;
        g_slot[k].s = NULL;
    }
    o2n_spin_unlock(&g_lazy_lock);
}

void o2n_romfs_io_set_lazy(O2nRomfsLazy *lazy, uint32_t session, uint32_t fs_object,
                           const char *root)
{
    if (!lazy) {
        o2n_romfs_io_drop(&g_base);
    }
    g_base.fs_session = session;
    g_base.fs_object = fs_object;
    g_base.root = root;
    g_base_lazy = lazy;
}

void o2n_romfs_io_set_overlay(const O2nRovl *ov, uint32_t n, const O2nRomfsHandle *pack)
{
    g_ovl_pack = *pack;
    g_novl = n < O2N_ROVL_MAX ? n : O2N_ROVL_MAX;
    __atomic_store_n(&g_ovl, ov, __ATOMIC_RELEASE);
}

/* The file whose data ends at or before off, nearest to it (for a padding
   read: the file the padding follows), or -1. files[] is sorted by offset. */
static int64_t file_before(const O2nRomfsImage *img, uint64_t off)
{
    uint32_t lo = 0, hi = img->file_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (img->files[mid].offset < off) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo ? (int64_t)img->files[lo - 1].entry : -1;
}

/* Counts one read of a file's data, and logs the file's first read (images
   with per-file counters: the base game's). */
static void count_file(const O2nRomfsServe *s, const O2nRomfsImage *img, const O2nRomfsSpan *sp,
                       bool new_read)
{
    if (!s->stats) {
        return;
    }
    uint32_t e = img->files[sp->file].entry;
    O2nRomfsFileStat *st = &s->stats[e];
    if (new_read) {
        __atomic_add_fetch(&st->reads, 1, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&st->bytes, sp->len, __ATOMIC_RELAXED);
    if (__atomic_exchange_n(&st->seen, 1, __ATOMIC_RELAXED) == 0) {
        uint32_t n = __atomic_add_fetch(&g_touched, 1, __ATOMIC_RELAXED);
        O2N_INFO("romfs: first read of %s: 0x%lx bytes at +0x%lx of 0x%lx (file %u of %u "
                 "read)",
                 name_of(s, e), (unsigned long)sp->len, (unsigned long)sp->file_off,
                 (unsigned long)img->files[sp->file].size, n, img->file_count);
    }
}

void o2n_romfs_io_report(void)
{
    const O2nRomfsImage *img = __atomic_load_n(&g_base.img, __ATOMIC_ACQUIRE);
    bool base = img && g_base.stats, dlc = false;
    for (uint32_t i = 1; i < O2N_ROMFS_IMAGES; i++) {
        dlc |= __atomic_load_n(&g_serves[i], __ATOMIC_ACQUIRE) != NULL;
    }
    if (base) {
        O2N_INFO("romfs: %u of %u files read so far:",
                 __atomic_load_n(&g_touched, __ATOMIC_RELAXED), img->file_count);
    }
    if ((base && g_base_lazy) || dlc) {
        O2N_INFO("romfs: %u files opened at a read so far, %u closed for others, %u opens failed",
                 __atomic_load_n(&g_lazy_opens, __ATOMIC_RELAXED),
                 __atomic_load_n(&g_lazy_closes, __ATOMIC_RELAXED),
                 __atomic_load_n(&g_open_failed, __ATOMIC_RELAXED));
    }
    if (base && g_novl) {
        O2N_INFO("romfs: %lu KiB served from %s so far",
                 (unsigned long)(__atomic_load_n(&g_ovl_bytes, __ATOMIC_RELAXED) >> 10),
                 O2N_ROVL_NAME);
    }
    for (uint32_t i = 1; i < O2N_ROMFS_IMAGES; i++) {
        const O2nRomfsServe *s = __atomic_load_n(&g_serves[i], __ATOMIC_ACQUIRE);
        if (s) {
            O2N_INFO("romfs: DLC %016lx (image %u): %lu reads, %lu KiB so far",
                     (unsigned long)s->id, i,
                     (unsigned long)__atomic_load_n(&s->reads, __ATOMIC_RELAXED),
                     (unsigned long)(__atomic_load_n(&s->bytes, __ATOMIC_RELAXED) >> 10));
        }
    }
    for (uint32_t i = 0; base && i < img->file_count; i++) {
        uint32_t e = img->files[i].entry;
        uint64_t n = __atomic_load_n(&g_base.stats[e].reads, __ATOMIC_RELAXED);
        if (n) {
            O2N_INFO("romfs:   %s: %lu reads, %lu KiB of %lu KiB", name_of(&g_base, e),
                     (unsigned long)n,
                     (unsigned long)(__atomic_load_n(&g_base.stats[e].bytes, __ATOMIC_RELAXED) >>
                                     10),
                     (unsigned long)(img->files[i].size >> 10));
        }
    }
}

/* One IStorage::Read on a packed title's own RomFS (o2n_romfs_storage_read_msg,
   built in the thread's message buffer). */
static uint32_t storage_read(const O2nRomfsHandle *h, uint64_t off, uint64_t addr, uint64_t size)
{
    uint8_t *m = (uint8_t *)armGetTls();
    o2n_romfs_storage_read_msg(m, h->object, off, addr, size);
    uint32_t rc = svcSendSyncRequest(h->session);
    if (rc) {
        return rc;
    }
    O2nIpcMsg r;
    if (o2n_ipc_parse(m, IPC_BUFFER, O2N_IPC_RESPONSE_CMIF, &r) != 0 || !r.cmif) {
        return O2N_FS_RC_OUT_OF_RANGE;
    }
    return r.result;
}

/* The request libnx's fsFileRead sends: IFile command 0 with (u32 option,
   u32 pad, s64 offset, s64 size) and one receive buffer (map alias,
   non-secure allowed), on the domain object if there is one. It is built in
   the thread's message buffer; the caller has read what it needs from it. */
uint32_t o2n_romfs_file_read(const O2nRomfsHandle *h, uint64_t off, uint64_t addr, uint64_t size,
                             uint64_t *got)
{
    if (h->storage) {
        uint32_t rc = storage_read(h, h->base + off, addr, size);
        *got = rc ? 0 : size;
        return rc;
    }
    uint8_t *m = (uint8_t *)armGetTls();
    bool domain = h->object != 0;
    o2n_memset(m, 0, IPC_BUFFER);
    o2n_wr32(m, 4u | (1u << 24)); /* Request, one receive buffer */
    /* Data words: 16 bytes of alignment slack, the domain header, the CMIF
       header and 24 bytes of arguments. */
    o2n_wr32(m + 4, domain ? 18 : 14);
    o2n_wr32(m + 8, (uint32_t)size);
    o2n_wr32(m + 12, (uint32_t)addr);
    o2n_wr32(m + 16, 1u | (uint32_t)(((addr >> 36) & 0x3FFFFF) << 2) |
                         (uint32_t)(((size >> 32) & 0xF) << 24) |
                         (uint32_t)(((addr >> 32) & 0xF) << 28));
    uint8_t *p = m + 32; /* the data words start at 20; 16-byte aligned */
    if (domain) {
        p[0] = 1;  /* SendMessage */
        p[2] = 40; /* CMIF header and arguments */
        o2n_wr32(p + 4, h->object);
        p += 16;
    }
    o2n_wr32(p, MAGIC_SFCI);
    o2n_wr32(p + 8, 0); /* Read */
    o2n_wr64(p + 24, off);
    o2n_wr64(p + 32, size);
    uint32_t rc = svcSendSyncRequest(h->session);
    if (rc) {
        return rc;
    }
    O2nIpcMsg r;
    if (o2n_ipc_parse(m, IPC_BUFFER, O2N_IPC_RESPONSE_CMIF, &r) != 0 || !r.cmif) {
        return O2N_FS_RC_OUT_OF_RANGE;
    }
    if (r.result) {
        return r.result;
    }
    *got = r.payload && r.payload_size >= 8 ? o2n_rd64(r.payload) : 0;
    return 0;
}

/* The request libnx's fsFsOpenFile sends: IFileSystem command 8 with (u32
   mode) and the path in one pointer (X) buffer of FS_MAX_PATH bytes, on the
   SD card's domain object. The new file object's ID into *obj. Built in the
   thread's message buffer, like o2n_romfs_file_read. */
static uint32_t raw_open(const O2nRomfsServe *s, const char *path, uint32_t *obj)
{
    uint8_t *m = (uint8_t *)armGetTls();
    uint64_t a = (uint64_t)(uintptr_t)path;
    o2n_memset(m, 0, IPC_BUFFER);
    o2n_wr32(m, 4u | (1u << 16)); /* Request, one pointer (X) buffer */
    /* Data words: 16 bytes of alignment slack, the domain header, the CMIF
       header and 4 bytes of arguments. */
    o2n_wr32(m + 4, 13);
    /* The X descriptor: index 0, address bits 36..41 and 32..35, size. */
    o2n_wr32(m + 8, (uint32_t)(((a >> 36) & 0x3F) << 6) | (uint32_t)(((a >> 32) & 0xF) << 12) |
                        ((uint32_t)FS_PATH_BUF << 16));
    o2n_wr32(m + 12, (uint32_t)a);
    uint8_t *p = m + 16; /* the data words start at 16: aligned */
    p[0] = 1;            /* SendMessage */
    p[2] = 20;           /* CMIF header and arguments */
    o2n_wr32(p + 4, s->fs_object);
    p += 16;
    o2n_wr32(p, MAGIC_SFCI);
    o2n_wr32(p + 8, 8);  /* OpenFile */
    o2n_wr32(p + 16, 1); /* FsOpenMode_Read */
    uint32_t rc = svcSendSyncRequest(s->fs_session);
    if (rc) {
        return rc;
    }
    O2nIpcMsg r;
    if (o2n_ipc_parse(m, IPC_BUFFER, O2N_IPC_RESPONSE_CMIF, &r) != 0 || !r.cmif) {
        return O2N_FS_RC_OUT_OF_RANGE;
    }
    if (r.result) {
        return r.result;
    }
    /* The object's ID follows the (empty) reply data. */
    *obj = r.domain && r.num_out_objects >= 1 && r.payload && r.payload_size >= 4
               ? o2n_rd32(r.payload)
               : 0;
    return *obj ? 0 : O2N_FS_RC_OUT_OF_RANGE;
}

static bool path_add(char *buf, size_t *n, const char *s)
{
    for (; *s; s++) {
        if (*n + 1 >= FS_PATH_BUF) {
            return false;
        }
        buf[(*n)++] = *s;
    }
    return true;
}

/* The card path of the file z stands for into buf (FS_PATH_BUF bytes,
   zero-filled after the path): root/name, root/name.o2n-parts/part, or
   root/part for a packed RomFS's data part. False without a root or when it
   is too long. */
static bool lazy_path(const O2nRomfsServe *s, const O2nRomfsLazy *z, char *buf)
{
    o2n_memset(buf, 0, FS_PATH_BUF);
    size_t n = 0;
    if (!s->root || !path_add(buf, &n, s->root) || !path_add(buf, &n, "/")) {
        return false;
    }
    if (z->name && !path_add(buf, &n, z->name)) {
        return false;
    }
    if (z->part < 0) {
        return z->name != NULL;
    }
    char num[16];
    o2n_snprintf(num, sizeof(num), "%s%d", z->name ? O2N_ROMFS_PARTS_SUFFIX "/" : "",
                 (int)z->part);
    return path_add(buf, &n, num);
}

/* A free slot for one more file opened when first read; when all are
   taken, closes the least recently read one no read uses now (a clock
   sweep: a file read since the hand last passed it gets another round).
   -1 if each is in use. Under g_lazy_lock. */
static int lazy_slot(void)
{
    for (uint32_t k = 0; k < O2N_ROMFS_LAZY_OPEN; k++) {
        if (!g_slot[k].z) {
            return (int)k;
        }
    }
    for (uint32_t n = 0; n < 3 * O2N_ROMFS_LAZY_OPEN; n++) {
        uint32_t k = g_hand;
        g_hand = (g_hand + 1) % O2N_ROMFS_LAZY_OPEN;
        O2nRomfsLazy *z = g_slot[k].z;
        if (__atomic_exchange_n(&z->used, 0, __ATOMIC_RELAXED) ||
            __atomic_load_n(&z->refs, __ATOMIC_SEQ_CST)) {
            continue;
        }
        /* Taken away first, then checked again: a read takes its reference
           before it loads the object, so one that got the object before it
           went still holds a reference here, and gets it back. */
        uint32_t obj = __atomic_exchange_n(&z->object, 0, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&z->refs, __ATOMIC_SEQ_CST)) {
            __atomic_store_n(&z->object, obj, __ATOMIC_SEQ_CST);
            continue;
        }
        raw_close(g_slot[k].s->fs_session, obj);
        g_lazy_closes++;
        g_slot[k].z = NULL;
        g_slot[k].s = NULL;
        return (int)k;
    }
    return -1;
}

/* Opens the file z stands for unless another read did meanwhile; its
   object into *obj. */
static uint32_t lazy_open(const O2nRomfsServe *s, O2nRomfsLazy *z, uint32_t *obj)
{
    char path[FS_PATH_BUF];
    bool named = lazy_path(s, z, path);
    uint32_t rc = named ? 0 : O2N_FS_RC_OUT_OF_RANGE;
    if (rc == 0) {
        o2n_spin_lock(&g_lazy_lock);
        *obj = __atomic_load_n(&z->object, __ATOMIC_SEQ_CST);
        if (!*obj) {
            int k = lazy_slot();
            rc = k < 0 ? O2N_FS_RC_OUT_OF_RANGE : raw_open(s, path, obj);
            if (rc == 0) {
                __atomic_store_n(&z->object, *obj, __ATOMIC_SEQ_CST);
                g_slot[k].s = s;
                g_slot[k].z = z;
                g_lazy_opens++;
            }
        }
        o2n_spin_unlock(&g_lazy_lock);
    }
    if (rc && __atomic_fetch_add(&g_open_failed, 1, __ATOMIC_RELAXED) < ODD_LOGS) {
        O2N_ERR("romfs: opening %s at its read: 0x%x (%u files opened so, %u closed for others)",
                z->part < 0 && z->name ? z->name : named ? path : "a data part",
                rc, __atomic_load_n(&g_lazy_opens, __ATOMIC_RELAXED),
                __atomic_load_n(&g_lazy_closes, __ATOMIC_RELAXED));
    }
    return rc;
}

void o2n_romfs_io_lazy_close(uint32_t entry)
{
    if (!g_base_lazy || !g_base_lazy[entry].lazy) {
        return;
    }
    O2nRomfsLazy *z = &g_base_lazy[entry];
    o2n_spin_lock(&g_lazy_lock);
    uint32_t obj = __atomic_exchange_n(&z->object, 0, __ATOMIC_SEQ_CST);
    if (obj) {
        raw_close(g_base.fs_session, obj);
        g_lazy_closes++;
        for (uint32_t k = 0; k < O2N_ROMFS_LAZY_OPEN; k++) {
            if (g_slot[k].z == z) {
                g_slot[k].z = NULL;
                g_slot[k].s = NULL;
            }
        }
    }
    o2n_spin_unlock(&g_lazy_lock);
}

void o2n_romfs_io_lazy_counts(uint32_t *opens, uint32_t *closes)
{
    *opens = __atomic_load_n(&g_lazy_opens, __ATOMIC_RELAXED);
    *closes = __atomic_load_n(&g_lazy_closes, __ATOMIC_RELAXED);
}

/* A handle on the object of the file z stands for, which stays open until
   the reference taken here is given back (lazy_give). */
static uint32_t lazy_take(const O2nRomfsServe *s, O2nRomfsLazy *z, O2nRomfsHandle *h)
{
    __atomic_add_fetch(&z->refs, 1, __ATOMIC_SEQ_CST);
    uint32_t obj = __atomic_load_n(&z->object, __ATOMIC_SEQ_CST);
    uint32_t rc = obj ? 0 : lazy_open(s, z, &obj);
    if (rc) {
        __atomic_sub_fetch(&z->refs, 1, __ATOMIC_SEQ_CST);
        return rc;
    }
    __atomic_store_n(&z->used, 1, __ATOMIC_RELAXED);
    o2n_memset(h, 0, sizeof(*h));
    h->session = s->fs_session;
    h->object = obj;
    return 0;
}

static void lazy_give(O2nRomfsLazy *z)
{
    __atomic_sub_fetch(&z->refs, 1, __ATOMIC_SEQ_CST);
}

/* One read of a file's data, within one part for a file in parts (the
   caller reads on from where it ends). A file or part opened when first
   read is opened here if it is not open. */
static uint32_t file_read(const O2nRomfsServe *s, const O2nRomfsHandle *h, uint64_t off,
                          uint64_t addr, uint64_t size, uint64_t *got, bool *open_failed)
{
    *open_failed = false;
    const O2nRomfsHandle *leaf = h;
    if (h->nparts) {
        /* The base of a handle in parts is its start in the run of parts;
           an IStorage handle's own base is added by o2n_romfs_file_read. */
        off += h->base;
        if (s->nholes) {
            uint64_t stored, room;
            bool hole = o2n_romfs_hole_at(s->holes, s->nholes, off, &stored, &room);
            size = size < room ? size : room;
            if (hole) {
                o2n_memset((void *)(uintptr_t)addr, 0, size);
                *got = size;
                return 0;
            }
            off = stored;
        }
        uint32_t k;
        uint64_t in, left;
        if (!o2n_romfs_part_at(h->part_sizes, h->nparts, off, &k, &in, &left)) {
            *got = 0;
            return 0;
        }
        leaf = &h->parts[k];
        off = in;
        size = size < left ? size : left;
    }
    if (!leaf->lazy) {
        return o2n_romfs_file_read(leaf, off, addr, size, got);
    }
    O2nRomfsHandle t;
    uint32_t rc = lazy_take(s, leaf->lazy, &t);
    if (rc) {
        *open_failed = true; /* lazy_open logged it, a few times at most */
        return rc;
    }
    rc = o2n_romfs_file_read(&t, off, addr, size, got);
    lazy_give(leaf->lazy);
    return rc;
}

/* [off, off + size) of file entry's own data into addr (no overlay). */
static uint32_t own_read(const O2nRomfsServe *s, uint32_t entry, uint64_t off, uint64_t addr,
                         uint64_t size)
{
    if (!s->handles) {
        return O2N_FS_RC_OUT_OF_RANGE;
    }
    const O2nRomfsHandle *h = &s->handles[entry];
    uint64_t done = 0;
    while (done < size) {
        uint64_t got = 0;
        bool open_failed;
        bool zip = s == &g_base && !strcmp(name_of(s,entry),"data.zip");
        unsigned w = (!!SF_GET(sf_writers)) | ((!!SF_GET(sf_shader_writers)) << 1);
        uint32_t serial=SF_GET(sf_write_seq);
        uint64_t began = armGetSystemTick();
        SF_INC(sf_bin); uint32_t rc = file_read(s, h, off + done, addr + done, size - done, &got, &open_failed); SF_INC(sf_bout);
        if(zip && !rc && got) {
            uint64_t us = armTicksToNs(armGetSystemTick()-began)/1000;
            if (got>524288) {
                uint32_t delta=SF_GET(sf_write_seq)-serial;
                O2N_INFO("P316: big %lx %lu %lu %u %u", (unsigned long)(off+done),
                         (unsigned long)got, (unsigned long)us, w, delta);
            }
            unsigned k = got<=65536 ? 0 : got==131072 ? 1 : got==524288 ? 2 :
                         got<524288 ? 3 : got==1048576 ? 4 : got==2097152 ? 5 :
                         got==4194304 ? 6 : 7;
            __atomic_fetch_add(&sf_bytes[w][k],got,__ATOMIC_RELAXED);
            __atomic_fetch_add(&sf_us[w][k],us,__ATOMIC_RELAXED);
            SF_INC(sf_sd[w][k][us>=256000 ? 256 : us/1000]);
        }
        if (rc && open_failed) {
            return rc;
        }
        if (rc) {
            O2N_ERR("romfs: IFile Read of file %u%s at 0x%lx (0x%lx bytes): 0x%x", entry,
                    s->image ? " of a DLC" : "", (unsigned long)(off + done),
                    (unsigned long)(size - done), rc);
            return rc;
        }
        if (got == 0) {
            if (!__atomic_exchange_n(&g_short_logged, 1, __ATOMIC_RELAXED)) {
                O2N_ERR("romfs: file %u%s ended at 0x%lx, before its size at boot", entry,
                        s->image ? " of a DLC" : "", (unsigned long)(off + done));
            }
            return O2N_FS_RC_OUT_OF_RANGE;
        }
        done += got;
    }
    return 0;
}

/* size bytes of the overlay pack at pack into addr: range k of file entry,
   file offset off. */
static uint32_t pack_read(uint32_t entry, uint32_t k, uint64_t off, uint64_t pack, uint64_t addr,
                          uint64_t size)
{
    if (k < O2N_ROVL_MAX && !__atomic_exchange_n(&g_ovl_seen[k], 1, __ATOMIC_RELAXED)) {
        O2N_INFO("romfs: %s: first read of overlay range %u (at +0x%lx), served from %s",
                 name_of(&g_base, entry), k, (unsigned long)off, O2N_ROVL_NAME);
    }
    uint64_t done = 0;
    while (done < size) {
        uint64_t got = 0;
        uint32_t rc = o2n_romfs_file_read(&g_ovl_pack, pack + done, addr + done, size - done, &got);
        if (rc || got == 0) {
            O2N_ERR("romfs: %s read at 0x%lx (0x%lx bytes, for %s): 0x%x, %lu bytes",
                    O2N_ROVL_NAME, (unsigned long)(pack + done), (unsigned long)(size - done),
                    name_of(&g_base, entry), rc, (unsigned long)got);
            return rc ? rc : O2N_FS_RC_OUT_OF_RANGE;
        }
        done += got;
    }
    __atomic_add_fetch(&g_ovl_bytes, size, __ATOMIC_RELAXED);
    return 0;
}

uint32_t o2n_romfs_io_read_file(uint32_t entry, uint64_t off, uint64_t addr, uint64_t size)
{
    return own_read(&g_base, entry, off, addr, size);
}

uint32_t o2n_romfs_io_read_entry(const O2nRomfsServe *s, uint32_t entry, uint64_t off,
                                 uint64_t addr, uint64_t size)
{
    return own_read(s, entry, off, addr, size);
}

static uint32_t sf_body(void *ctx, uint64_t off, uint64_t addr, uint64_t size)
{
    O2nRomfsServe *s = (O2nRomfsServe *)ctx;
    const O2nRomfsImage *img = s ? __atomic_load_n(&s->img, __ATOMIC_ACQUIRE) : NULL;
    if (!img) {
        return O2N_FS_RC_OUT_OF_RANGE;
    }
    const uint64_t asked = size, start = off;
    const uint64_t t0 = armGetSystemTick();
    int64_t last_entry = -1;
    note_recent(s->image, off, addr, size);
    /* The overlay pack replaces bytes of the base game's files only. */
    const O2nRovl *ov = s == &g_base ? __atomic_load_n(&g_ovl, __ATOMIC_ACQUIRE) : NULL;
    while (size) {
        O2nRomfsSpan sp;
        if (!o2n_romfs_span(img, off, size, &sp)) {
            if (__atomic_fetch_add(&g_end_logged, 1, __ATOMIC_RELAXED) < ODD_LOGS) {
                O2N_ERR("romfs: a read of [0x%lx, +0x%lx) runs past the image end (0x%lx)",
                        (unsigned long)start, (unsigned long)asked, (unsigned long)img->size);
            }
            return O2N_FS_RC_OUT_OF_RANGE;
        }
        if (sp.kind == O2N_ROMFS_SPAN_MEM) {
            o2n_memcpy((void *)(uintptr_t)addr, sp.mem, sp.len);
        } else if (sp.kind == O2N_ROMFS_SPAN_ZERO) {
            o2n_memset((void *)(uintptr_t)addr, 0, sp.len);
            /* The game's RomFS reader reads a file's exact range; padding
               in a read means an offset the image does not have. */
            if (off >= O2N_ROMFS_PARTITION &&
                __atomic_fetch_add(&g_pad_logged, 1, __ATOMIC_RELAXED) < ODD_LOGS) {
                int64_t e = file_before(img, off);
                O2N_INFO("romfs: a read of [0x%lx, +0x%lx) covers 0x%lx padding bytes at 0x%lx "
                         "(after %s)",
                         (unsigned long)start, (unsigned long)asked, (unsigned long)sp.len,
                         (unsigned long)off, e >= 0 ? name_of(s, (uint32_t)e) : "the header");
            }
        } else {
            uint32_t e = img->files[sp.file].entry;
            count_file(s, img, &sp, last_entry != (int64_t)e);
            last_entry = e;
            uint64_t done = 0;
            while (done < sp.len) {
                uint64_t pack = UINT64_MAX, n = sp.len - done;
                uint32_t k = UINT32_MAX;
                if (ov) {
                    n = o2n_rovl_piece(ov, g_novl, e, sp.file_off + done, n, &pack, &k);
                }
                uint32_t rc = pack == UINT64_MAX
                                  ? own_read(s, e, sp.file_off + done, addr + done, n)
                                  : pack_read(e, k, sp.file_off + done, pack, addr + done, n);
                if (rc) {
                    return rc;
                }
                done += n;
            }
        }
        off += sp.len;
        addr += sp.len;
        size -= sp.len;
    }
    uint64_t dt = armGetSystemTick() - t0;
    __atomic_add_fetch(&g_read_ticks, dt, __ATOMIC_RELAXED);
    uint64_t m = __atomic_load_n(&g_read_max, __ATOMIC_RELAXED);
    while (dt > m &&
           !__atomic_compare_exchange_n(&g_read_max, &m, dt, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    __atomic_add_fetch(&g_reads, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_bytes, asked, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s->reads, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s->bytes, asked, __ATOMIC_RELAXED);
    return 0;
}

uint32_t o2n_romfs_io_read(void *ctx, uint64_t off, uint64_t addr, uint64_t size) {
    SF_INC(sf_in); SF_SET(sf_start,armGetSystemTick()); SF_SET(sf_off,off); SF_SET(sf_len,size);
    uint32_t rc=sf_body(ctx,off,addr,size);
    if(rc){ SF_INC(sf_err); SF_SET(sf_rc,rc); }
    SF_SET(sf_end,armGetSystemTick()); SF_INC(sf_out);
    return rc;
}
