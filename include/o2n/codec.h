#pragma once

/* Decompression and hashing used by the NSO loader. */

#include <stddef.h>
#include <stdint.h>

/* Decodes one raw LZ4 block. Returns the number of bytes written, or -1 if
 * the input is malformed or would overflow dst. */
long o2n_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstcap);

/* Encodes n (<= O2N_LZ4_MAX_IN) bytes as one raw LZ4 block of at most cap
   bytes; tab is scratch of 1 << O2N_LZ4_HASH_LOG entries. Returns the size,
   or 0 if the block does not fit in cap. */
#define O2N_LZ4_MAX_IN 0x10000u /* 16-bit offsets and hash table positions */
#define O2N_LZ4_HASH_LOG 12
size_t o2n_lz4_compress(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, uint16_t *tab);

/* A SHA-256 state. On the console the streaming functions below run on the
   CPU's SHA-256 instructions through libnx's context, kept in `room`
   (codec.c); elsewhere they use the portable state. */
typedef struct {
    union {
        struct {
            uint32_t h[8];
            uint64_t total;
            uint8_t buf[64];
            size_t fill;
        };
        uint64_t room[16];
    };
} O2nSha256;

void o2n_sha256_init(O2nSha256 *c);
void o2n_sha256_update(O2nSha256 *c, const void *data, size_t len);
void o2n_sha256_final(O2nSha256 *c, uint8_t out[32]);
/* One-shot; uses the hardware SHA-256 on the console. */
void o2n_sha256(const void *data, size_t len, uint8_t out[32]);
