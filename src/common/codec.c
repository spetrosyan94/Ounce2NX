#include "o2n/codec.h"

#include "o2n/util.h"

#include <string.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

/* Copies n bytes, 8 at a time while they do not overlap the next 8 (an LZ4
   match closer than 8 repeats a pattern): fixed-size moves stay inline. */
#define LZ4_COPY(op, ip, n)                                                    \
    do {                                                                       \
        size_t i_ = 0;                                                         \
        if ((size_t)((op) - (ip)) >= 8) {                                      \
            for (; i_ + 8 <= (n); i_ += 8) {                                   \
                uint64_t v_;                                                   \
                __builtin_memcpy(&v_, (ip) + i_, 8);                           \
                __builtin_memcpy((op) + i_, &v_, 8);                           \
            }                                                                  \
        }                                                                      \
        for (; i_ < (n); i_++) {                                               \
            (op)[i_] = (ip)[i_];                                               \
        }                                                                      \
    } while (0)

/* n bytes in whole 8-byte moves, so up to 7 bytes past op + n are written
   (and read past ip + n): only with that room before the buffers' ends, and
   ip at least 8 bytes behind op when both are in the output. */
#define LZ4_WILD(op, ip, n)                                                    \
    do {                                                                       \
        for (size_t i_ = 0; i_ < (n); i_ += 8) {                               \
            uint64_t v_;                                                       \
            __builtin_memcpy(&v_, (ip) + i_, 8);                               \
            __builtin_memcpy((op) + i_, &v_, 8);                               \
        }                                                                      \
    } while (0)

/* Also the lazy heap's chunk decoder (zram.c), which runs in the exception
   entry: general registers only (the faulting thread's SIMD registers are
   resumed as they are) and no library calls. */
#if defined(__aarch64__) && !defined(__clang__)
__attribute__((target("general-regs-only"), optimize("no-tree-loop-distribute-patterns")))
#endif
long o2n_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstcap)
{
    const uint8_t *ip = src;
    const uint8_t *iend = src + srclen;
    uint8_t *op = dst;
    uint8_t *oend = dst + dstcap;

    while (ip < iend) {
        unsigned token = *ip++;
        size_t lit = token >> 4;
        if (lit == 15) {
            unsigned b;
            do {
                if (ip >= iend) {
                    return -1;
                }
                b = *ip++;
                lit += b;
            } while (b == 255);
        }
        if (lit > (size_t)(iend - ip) || lit > (size_t)(oend - op)) {
            return -1;
        }
        if ((size_t)(oend - op) >= lit + 8 && (size_t)(iend - ip) >= lit + 8) {
            LZ4_WILD(op, ip, lit);
        } else {
            LZ4_COPY(op, ip, lit);
        }
        op += lit;
        ip += lit;
        if (ip >= iend) {
            break; /* the last sequence has literals only */
        }
        if (iend - ip < 2) {
            return -1;
        }
        size_t off = (size_t)ip[0] | ((size_t)ip[1] << 8);
        ip += 2;
        if (off == 0 || off > (size_t)(op - dst)) {
            return -1;
        }
        size_t mlen = token & 15;
        if (mlen == 15) {
            unsigned b;
            do {
                if (ip >= iend) {
                    return -1;
                }
                b = *ip++;
                mlen += b;
            } while (b == 255);
        }
        mlen += 4;
        if (mlen > (size_t)(oend - op)) {
            return -1;
        }
        const uint8_t *m = op - off;
        if (off < 8) {
            /* A pattern of off bytes repeated (runs of zeros: off 1). Its
               bytes repeat at any multiple of off as well: after the first
               d - off bytes one at a time, the rest copies from d back, 8
               bytes at a time (d the first multiple of off from 8 on). */
            size_t d = off * ((8 + off - 1) / off), pre = d - off;
            if (pre > mlen) {
                pre = mlen;
            }
            for (size_t i = 0; i < pre; i++) {
                op[i] = m[i];
            }
            m = op + pre - d;
            if ((size_t)(oend - op) >= mlen + 8) {
                LZ4_WILD(op + pre, m, mlen - pre);
            } else {
                LZ4_COPY(op + pre, m, mlen - pre);
            }
        } else if ((size_t)(oend - op) >= mlen + 8) {
            LZ4_WILD(op, m, mlen);
        } else {
            LZ4_COPY(op, m, mlen);
        }
        op += mlen;
    }
    return (long)(op - dst);
}

/* LZ4 compression of blocks up to 64 KiB (greedy, one hash probe). */
typedef struct {
    O2nReadAt read;
    void *ctx;
    uint64_t offset;
    size_t remaining;
    uint8_t *scratch;
    size_t capacity;
    const uint8_t *next;
    size_t available;
    bool io_error;
} Lz4Input;

static bool lz4_fill(Lz4Input *in)
{
    if (in->available) {
        return true;
    }
    if (!in->remaining) {
        return false;
    }
    size_t n = in->remaining < in->capacity ? in->remaining : in->capacity;
    if (!in->read(in->ctx, in->offset, in->scratch, n)) {
        in->io_error = true;
        return false;
    }
    in->next = in->scratch;
    in->available = n;
    in->offset += n;
    in->remaining -= n;
    return true;
}

static bool lz4_byte(Lz4Input *in, unsigned *out)
{
    if (!lz4_fill(in)) {
        return false;
    }
    *out = *in->next++;
    in->available--;
    return true;
}

static bool lz4_length(Lz4Input *in, size_t *len, size_t limit)
{
    if (*len > limit) {
        return false;
    }
    if (*len == 15) {
        unsigned byte;
        do {
            if (!lz4_byte(in, &byte) || byte > limit - *len) {
                return false;
            }
            *len += byte;
        } while (byte == 255);
    }
    return true;
}

static long lz4_decode(Lz4Input *in, uint8_t *dst, size_t cap)
{
    size_t used = 0;
    while (in->available || in->remaining) {
        unsigned token, lo, hi;
        if (!lz4_byte(in, &token)) {
            goto bad;
        }
        size_t lit = token >> 4;
        if (!lz4_length(in, &lit, cap - used) || lit > in->available + in->remaining) {
            goto bad;
        }
        while (lit) {
            if (!lz4_fill(in)) {
                goto bad;
            }
            size_t n = lit < in->available ? lit : in->available;
            o2n_memcpy(dst + used, in->next, n);
            in->next += n;
            in->available -= n;
            used += n;
            lit -= n;
        }
        if (!in->available && !in->remaining) {
            break;
        }
        if (!lz4_byte(in, &lo) || !lz4_byte(in, &hi)) {
            goto bad;
        }
        size_t offset = lo | (hi << 8);
        size_t match = token & 15;
        if (!offset || offset > used || cap - used < 4 ||
            !lz4_length(in, &match, cap - used - 4)) {
            goto bad;
        }
        match += 4;
        /* Overlapping matches can use the bytes just written. */
        size_t end = used + match;
        for (; used < end; used++) {
            dst[used] = dst[used - offset];
        }
    }
    return (long)used;
bad:
    return in->io_error ? -2 : -1;
}

long o2n_lz4_stream(O2nReadAt read, void *ctx, uint64_t offset, size_t size,
                   uint8_t *scratch, size_t scratch_size, uint8_t *dst, size_t dstcap)
{
    if (!read || !scratch || !scratch_size || size > UINT64_MAX - offset) {
        return -1;
    }
    Lz4Input in = {.read = read, .ctx = ctx, .offset = offset, .remaining = size,
                   .scratch = scratch, .capacity = scratch_size};
    return lz4_decode(&in, dst, dstcap);
}

/* --- SHA-256 (FIPS 180-4) ------------------------------------------------ */

#define LZ4_MINMATCH 4
#define LZ4_LASTLITERALS 5 /* a block ends with at least this many literals */
#define LZ4_MFLIMIT 12     /* no match starts in the last 12 bytes */

static uint8_t *lz4_put_len(uint8_t *op, size_t len)
{
    for (; len >= 255; len -= 255) {
        *op++ = 255;
    }
    *op++ = (uint8_t)len;
    return op;
}

/* One sequence: nlit literals at lit, then (if mlen) a match of mlen bytes
   at distance off. NULL if it does not fit before oend. */
static uint8_t *lz4_put_seq(uint8_t *op, uint8_t *oend, const uint8_t *lit, size_t nlit,
                            size_t off, size_t mlen)
{
    size_t ml = mlen ? mlen - LZ4_MINMATCH : 0;
    if ((size_t)(oend - op) < 1 + nlit / 255 + 1 + nlit + 2 + ml / 255 + 1) {
        return NULL;
    }
    uint8_t *tok = op++;
    *tok = (uint8_t)((nlit < 15 ? nlit : 15) << 4);
    if (nlit >= 15) {
        op = lz4_put_len(op, nlit - 15);
    }
    memcpy(op, lit, nlit);
    op += nlit;
    if (mlen) {
        *op++ = (uint8_t)off;
        *op++ = (uint8_t)(off >> 8);
        *tok |= (uint8_t)(ml < 15 ? ml : 15);
        if (ml >= 15) {
            op = lz4_put_len(op, ml - 15);
        }
    }
    return op;
}

size_t o2n_lz4_compress(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, uint16_t *tab)
{
    if (n > O2N_LZ4_MAX_IN) {
        return 0;
    }
    uint8_t *op = dst, *oend = dst + cap;
    size_t ip = 0, anchor = 0;
    if (n > LZ4_MFLIMIT) {
        memset(tab, 0, sizeof(uint16_t) << O2N_LZ4_HASH_LOG);
        size_t limit = n - LZ4_MFLIMIT, mend = n - LZ4_LASTLITERALS;
        while (ip < limit) {
            uint32_t seq, rs;
            memcpy(&seq, src + ip, 4);
            uint32_t h = (seq * 2654435761u) >> (32 - O2N_LZ4_HASH_LOG);
            size_t ref = tab[h];
            tab[h] = (uint16_t)ip;
            memcpy(&rs, src + ref, 4);
            if (ref >= ip || rs != seq) {
                ip += 1 + ((ip - anchor) >> 6); /* faster through data that does not match */
                continue;
            }
            size_t m = ip + LZ4_MINMATCH, r = ref + LZ4_MINMATCH;
            for (;;) {
                uint64_t x, y;
                if (m + 8 > mend) {
                    while (m < mend && src[m] == src[r]) {
                        m++;
                        r++;
                    }
                    break;
                }
                memcpy(&x, src + m, 8);
                memcpy(&y, src + r, 8);
                if (x != y) {
                    m += (size_t)__builtin_ctzll(x ^ y) >> 3;
                    break;
                }
                m += 8;
                r += 8;
            }
            op = lz4_put_seq(op, oend, src + anchor, ip - anchor, ip - ref, m - ip);
            if (!op) {
                return 0;
            }
            ip = anchor = m;
        }
    }
    op = lz4_put_seq(op, oend, src + anchor, n - anchor, 0, 0);
    return op ? (size_t)(op - dst) : 0;
}

/* --- SHA-256 (FIPS 180-4) ------------------------------------------------ */

#ifdef __SWITCH__
/* libnx's context uses the A57's SHA-256 instructions: several times the
   speed of the portable code below, which hashed every new shader program
   (nvn.c shader_key) for seconds at a game's start. */
_Static_assert(sizeof(Sha256Context) <= sizeof(((O2nSha256 *)0)->room), "SHA-256 context room");

void o2n_sha256_init(O2nSha256 *c)
{
    sha256ContextCreate((Sha256Context *)c->room);
}

void o2n_sha256_update(O2nSha256 *c, const void *data, size_t len)
{
    sha256ContextUpdate((Sha256Context *)c->room, data, len);
}

void o2n_sha256_final(O2nSha256 *c, uint8_t out[32])
{
    sha256ContextGetHash((Sha256Context *)c->room, out);
}
#else

static const uint32_t k_sha_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
    0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
    0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
    0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
    0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
    0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
    0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(O2nSha256 *c, const uint8_t *p)
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | p[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    uint32_t e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t s1 = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + k_sha_k[i] + w[i];
        uint32_t s0 = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22);
        uint32_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = s0 + mj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = cc;
        cc = b;
        b = a;
        a = t1 + t2;
    }
    c->h[0] += a;
    c->h[1] += b;
    c->h[2] += cc;
    c->h[3] += d;
    c->h[4] += e;
    c->h[5] += f;
    c->h[6] += g;
    c->h[7] += h;
}

void o2n_sha256_init(O2nSha256 *c)
{
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    o2n_memcpy(c->h, iv, sizeof(iv));
    c->total = 0;
    c->fill = 0;
}

void o2n_sha256_update(O2nSha256 *c, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    c->total += len;
    if (c->fill) {
        size_t take = 64 - c->fill < len ? 64 - c->fill : len;
        o2n_memcpy(c->buf + c->fill, p, take);
        c->fill += take;
        p += take;
        len -= take;
        if (c->fill == 64) {
            sha_block(c, c->buf);
            c->fill = 0;
        }
    }
    while (len >= 64) {
        sha_block(c, p);
        p += 64;
        len -= 64;
    }
    if (len) {
        o2n_memcpy(c->buf, p, len);
        c->fill = len;
    }
}

void o2n_sha256_final(O2nSha256 *c, uint8_t out[32])
{
    uint64_t bits = c->total * 8;
    uint8_t pad = 0x80;
    o2n_sha256_update(c, &pad, 1);
    uint8_t zero = 0;
    while (c->fill != 56) {
        o2n_sha256_update(c, &zero, 1);
    }
    uint8_t len[8];
    for (int i = 0; i < 8; i++) {
        len[i] = (uint8_t)(bits >> (56 - 8 * i));
    }
    o2n_sha256_update(c, len, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(c->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)c->h[i];
    }
}

#endif

void o2n_sha256(const void *data, size_t len, uint8_t out[32])
{
#ifdef __SWITCH__
    sha256CalculateHash(out, data, len);
#else
    O2nSha256 c;
    o2n_sha256_init(&c);
    o2n_sha256_update(&c, data, len);
    o2n_sha256_final(&c, out);
#endif
}
