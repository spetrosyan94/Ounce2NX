#pragma once
#include <stdint.h>
#include <stdbool.h>

// One observation per presented frame, independent of the level's scenery.
// The scene stretch precedes the HUD, so use completed frames for FSR.
typedef struct {
    uint64_t frame, matched;
    uint32_t target;
    unsigned bits, streak, loading;
    bool mission, menu;
    uint64_t geometry_frame, changed;
    uint32_t geometry, previous, motion;
} SfFlight;
// Pause keeps drawing the HUD. Sample geometry batches before compositing,
// excluding postprocessing, UI and rotating render target identifiers.
static inline void sf_geometry(SfFlight *d, uint64_t f,uint64_t ps,uint32_t count,uint32_t instances){
    if(d->geometry_frame!=f){
        // Do not reactivate on a short redraw of a paused scene.
        if(f!=d->geometry_frame+1) d->motion=0;
        d->motion=(d->motion<<1) | (d->geometry!=d->previous);
        uint32_t bits=d->motion & 0x3ffu;
        if(bits && __builtin_popcount(bits)>=4) d->changed=f;
        d->previous=d->geometry;
        d->geometry=0;
        d->geometry_frame=f;
    }
    d->geometry=d->geometry*16777619u ^ (uint32_t)ps ^ (count*31u+instances);
}
static inline void sf_observe(SfFlight *d, uint64_t f, uint64_t ps, uint64_t vs,
                              uint32_t count, uint32_t instances, uint32_t target) {
    if (!f || instances!=1) return;
    if (ps==0x35ebccc529cc58a9ull && vs==0x3ed1111fff79a0caull && count==3) {
        if (d->frame!=f || d->target!=target) {
            d->frame=f; d->target=target; d->bits=0; d->menu=false;
        }
        return;
    }
    if (d->frame!=f || d->target!=target || d->matched==f) return;
    // Only the first batch of each pair describes the HUD layout.
    // Later menu glyph runs can coincidentally have both flight counts.
    if (!(d->bits&1) && ps==0x08324eb8b7badfacull && vs==0x21c5500ba6d9957full)
        {
            if (count==6 || count==48) d->menu=true;
            d->bits|=(count==18 || count==30 || count==36)?1u:4u;
        }
    if (!(d->bits&2) && ps==0xaddc0a1ae6a278aeull && vs==0xa24aa4c63498e731ull)
        d->bits|=count==42?2u:4u;
    if (d->bits!=3) return;
    if (!d->matched || d->matched+1!=f) d->streak=1;
    else if (d->streak<3) ++d->streak;
    d->matched=f;
}
static inline bool sf_playing(const SfFlight *d,uint64_t f) {
    return d->streak>=3 && d->changed && f-d->changed<=12 && f-d->matched<=1;
}

// Startup boost has no mission UI. Wait for sustained loading UI during
// fast load, or actual play. Returning to the map disarms cinematics.
static inline void sf_context(SfFlight *d,uint64_t f,bool boost,bool playing) {
    if (playing) d->mission=true;
    else if (d->frame==f && d->menu) d->mission=false;
    if (boost && d->frame==f && d->bits && !d->menu) {
        if (d->loading<8) ++d->loading;
        if (d->loading==8) d->mission=true;
    } else d->loading=0;
}
// Full adds animated 3D scenes without changing flight-specific rendering.
// A static backdrop or retained flight HUD on pause is not a cutscene.
static inline unsigned sf_fg_scene(const SfFlight *d, uint64_t f, unsigned mode, bool flight) {
    if (!mode) return 0;
    if (flight && sf_playing(d,f)) return 1;
    if (mode!=2 || !d->mission || d->menu || !f || d->frame!=f || d->geometry_frame!=f ||
        !d->changed || f-d->changed>2 || (d->matched && f-d->matched<=12))
        return 0;
    return 2;
}

typedef struct { uint64_t last; unsigned kind, run; } SfWarmup;
static inline bool sf_ready(SfWarmup *s,uint64_t f,unsigned kind,bool clear) {
    if (!clear || !kind) { s->run=0; s->kind=0; return false; }
    if (!s->run || s->kind!=kind || s->last+1!=f) s->run=1;
    else if (s->run<24) ++s->run;
    s->last=f;
    s->kind=kind;
    return s->run>=(kind==2 ? 24u : 8u);
}
