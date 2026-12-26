#include "o2n/layout.h"

#include "o2n/util.h"

void o2n_layout_add(O2nArenaLayout *l, const char *name, const O2nNsoHeader *hdr)
{
    if (l->count >= O2N_MAX_MODULES) {
        return;
    }
    uint64_t off = 0;
    if (l->count) {
        const O2nModuleLayout *p = &l->mod[l->count - 1];
        off = p->stub_offset + p->stub_size;
    }
    O2nModuleLayout *m = &l->mod[l->count++];
    o2n_strlcpy(m->name, name, sizeof(m->name));
    m->hdr = *hdr;
    m->offset = off;
    m->size = o2n_nso_image_size(hdr);
    m->stub_offset = off + m->size;
    m->split_bytes = 0;
    m->stub_size = 0;
}

void o2n_layout_set_stubs(O2nArenaLayout *l, uint32_t index, uint64_t stub_words)
{
    O2nModuleLayout *m = &l->mod[index];
    uint64_t shift = O2N_ALIGN_UP(stub_words * 4, 0x1000) - m->stub_size;
    m->stub_size += shift;
    for (uint32_t k = index + 1; k < l->count; k++) {
        l->mod[k].offset += shift;
        l->mod[k].stub_offset += shift;
    }
}

void o2n_layout_finish(O2nArenaLayout *l, uint64_t patch_words)
{
    uint64_t end = 0;
    if (l->count) {
        const O2nModuleLayout *p = &l->mod[l->count - 1];
        end = p->stub_offset + p->stub_size;
    }
    l->patch_offset = O2N_ALIGN_UP(end, 0x1000);
    /* Slack for alignment padding the scan cannot predict exactly. */
    l->patch_size = O2N_ALIGN_UP(patch_words * 4 + 0x4000, 0x1000);
    l->total_size = l->patch_offset + l->patch_size;
}
