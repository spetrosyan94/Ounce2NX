#include "o2n/nso.h"

#include "o2n/codec.h"
#include "o2n/util.h"

static int fail(char *err, size_t errsz, const char *msg, uint64_t a, uint64_t b)
{
    if (err && errsz) {
        o2n_snprintf(err, errsz, msg, (unsigned long long)a, (unsigned long long)b);
    }
    return -1;
}

int o2n_nso_parse(const uint8_t *hdr, size_t hdrlen, uint64_t file_size, O2nNsoHeader *out,
                  char *err, size_t errsz)
{
    if (hdrlen < O2N_NSO_HEADER_SIZE) {
        return fail(err, errsz, "NSO header truncated (%llu bytes)", hdrlen, 0);
    }
    if (o2n_memcmp(hdr, "NSO0", 4) != 0) {
        return fail(err, errsz, "not an NSO0 module", 0, 0);
    }
    o2n_memset(out, 0, sizeof(*out));
    out->flags = o2n_rd32(hdr + 0xC);
    if (out->flags & ~0x3Fu) {
        /* Bits above 5 are not part of the documented NSO0 format. */
        return fail(err, errsz, "NSO flags 0x%llx have unknown bits", out->flags, 0);
    }
    uint64_t prev_end = 0;
    for (int i = 0; i < 3; i++) {
        O2nNsoSegment *s = &out->seg[i];
        s->file_off = o2n_rd32(hdr + 0x10 + i * 0x10);
        s->mem_off = o2n_rd32(hdr + 0x14 + i * 0x10);
        s->size = o2n_rd32(hdr + 0x18 + i * 0x10);
        s->file_size = o2n_rd32(hdr + 0x60 + i * 4);
        s->compressed = (out->flags >> i) & 1;
        s->hashed = (out->flags >> (3 + i)) & 1;
        o2n_memcpy(s->hash, hdr + 0xA0 + i * 0x20, 32);
        if (!s->compressed && s->file_size != s->size) {
            return fail(err, errsz, "segment %llu stored size differs from its size", i, 0);
        }
        if ((uint64_t)s->file_off + s->file_size > file_size) {
            return fail(err, errsz, "segment %llu extends past the end of the file", i, 0);
        }
        if (s->mem_off & 0xFFF) {
            return fail(err, errsz, "segment %llu is not page aligned (0x%llx)", i, s->mem_off);
        }
        if (s->mem_off < prev_end) {
            return fail(err, errsz, "segment %llu overlaps the previous one", i, 0);
        }
        prev_end = (uint64_t)s->mem_off + s->size;
    }
    if (out->seg[0].mem_off != 0) {
        return fail(err, errsz, "text does not start at offset 0", 0, 0);
    }
    out->bss_size = o2n_rd32(hdr + 0x3C);
    o2n_memcpy(out->module_id, hdr + 0x40, 32);
    out->dynstr_off = o2n_rd32(hdr + 0x90);
    out->dynstr_size = o2n_rd32(hdr + 0x94);
    out->dynsym_off = o2n_rd32(hdr + 0x98);
    out->dynsym_size = o2n_rd32(hdr + 0x9C);
    if ((uint64_t)out->dynstr_off + out->dynstr_size > out->seg[1].size ||
        (uint64_t)out->dynsym_off + out->dynsym_size > out->seg[1].size) {
        return fail(err, errsz, "dynamic symbol tables extend past the ro segment", 0, 0);
    }
    if (o2n_nso_image_size(out) > 0x80000000ULL) {
        return fail(err, errsz, "module image is larger than 2 GiB", 0, 0);
    }
    return 0;
}

uint64_t o2n_nso_image_size(const O2nNsoHeader *h)
{
    uint64_t end = (uint64_t)h->seg[2].mem_off + h->seg[2].size + h->bss_size;
    return O2N_ALIGN_UP(end, 0x1000);
}

int o2n_nso_load(const O2nNsoHeader *h, O2nReadAt read, void *ctx, uint64_t filelen,
                 uint8_t *dst, size_t dstcap, uint8_t *scratch, size_t scratch_size,
                 char *err, size_t errsz)
{
    static const char *const names[3] = {"text", "ro", "data"};
    if (o2n_nso_image_size(h) > dstcap) {
        return fail(err, errsz, "destination too small (0x%llx < 0x%llx)", dstcap,
                    o2n_nso_image_size(h));
    }
    for (int i = 0; i < 3; i++) {
        const O2nNsoSegment *s = &h->seg[i];
        if ((uint64_t)s->file_off + s->file_size > filelen) {
            return fail(err, errsz, "segment %llu truncated", i, 0);
        }
        uint8_t *out = dst + s->mem_off;
        if (s->compressed) {
            long n = o2n_lz4_stream(read, ctx, s->file_off, s->file_size, scratch,
                                    scratch_size, out, s->size);
            if (n == -2) {
                return -2;
            }
            if (n != (long)s->size) {
                if (err && errsz) {
                    o2n_snprintf(err, errsz, "%s: LZ4 decoded %ld of %u bytes", names[i], n,
                                 s->size);
                }
                return -1;
            }
        } else if (s->size && !read(ctx, s->file_off, out, s->size)) {
            return -2;
        }
        if (s->hashed) {
            uint8_t digest[32];
            o2n_sha256(out, s->size, digest);
            if (o2n_memcmp(digest, s->hash, 32) != 0) {
                if (err && errsz) {
                    o2n_snprintf(err, errsz, "%s: SHA-256 mismatch", names[i]);
                }
                return -1;
            }
        }
    }
    return 0;
}

void o2n_build_id_hex(const uint8_t module_id[32], char out[33])
{
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[i * 2] = hex[module_id[i] >> 4];
        out[i * 2 + 1] = hex[module_id[i] & 15];
    }
    out[32] = 0;
}
