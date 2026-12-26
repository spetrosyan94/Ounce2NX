#pragma once

/* NSO0 module headers and segment loading. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "o2n/codec.h"

#define O2N_NSO_HEADER_SIZE 0x100
#define O2N_NSO_INPUT_SIZE (64u << 10)

typedef struct {
    uint32_t file_off;
    uint32_t mem_off;
    uint32_t size;      /* decompressed size */
    uint32_t file_size; /* stored size */
    bool compressed;
    bool hashed;
    uint8_t hash[32];
} O2nNsoSegment;

typedef struct {
    uint32_t flags;
    O2nNsoSegment seg[3]; /* text, ro, data */
    uint32_t bss_size;
    uint8_t module_id[32]; /* build ID is the first 16 bytes */
    /* Dynamic string and symbol tables, as offsets into the ro segment
       (0 = absent). */
    uint32_t dynstr_off, dynstr_size;
    uint32_t dynsym_off, dynsym_size;
} O2nNsoHeader;

/* Validates magic, flag bits and segment bounds against file_size. */
int o2n_nso_parse(const uint8_t *hdr, size_t hdrlen, uint64_t file_size, O2nNsoHeader *out,
                  char *err, size_t errsz);

/* Bytes the module occupies once mapped: image plus BSS, page aligned. */
uint64_t o2n_nso_image_size(const O2nNsoHeader *h);

/* Decodes into a zeroed arena and verifies segment hashes. Scratch is
 * reused across segments. Returns -2 for a read failure, -1 for bad data. */
int o2n_nso_load(const O2nNsoHeader *h, O2nReadAt read, void *ctx, uint64_t filelen,
                 uint8_t *dst, size_t dstcap, uint8_t *scratch, size_t scratch_size,
                 char *err, size_t errsz);

void o2n_build_id_hex(const uint8_t module_id[32], char out[33]);
