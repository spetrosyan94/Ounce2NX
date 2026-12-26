#include <stdint.h>
#include <stdbool.h>
typedef struct __attribute__((may_alias)) {
    uint64_t off, size;
    uint32_t free_prev, free_next, prev, next;
} SfBlock;
_Static_assert(sizeof(SfBlock)==32, "node stride");

/* Only a newly split range, before publication of its handle, with
   the pool lock still held. Free-list identity and lengths stay fixed. */
static bool sf_place_high(SfBlock *nodes, uint32_t cap, uint32_t i, uint32_t j,
                          uint64_t span, uint64_t need, uint64_t payload) {
    if (!nodes || i>=cap || j>=cap || i==j || !payload || payload>(2ull<<20) ||
        span!=(200ull<<20) || need<payload || need-payload>65536) return false;
    SfBlock *lo=nodes+i, *hi=nodes+j;
    const uint32_t p=lo->prev, n=hi->next;
    if (lo->size != (need|(1ull<<63)) || lo->next!=j || hi->prev!=i ||
        lo->off>=span || need>span-lo->off || hi->off!=lo->off+need ||
        !hi->size || hi->size>span-hi->off) return false;
    const uint64_t end=hi->off+hi->size, cut=end-need;
    /* Move only when it keeps a wider hole in the middle.
       Preserve the lower edge for normal forward allocations. */
    if (lo->off<(16ull<<20) || lo->off>=(144ull<<20) || cut<(145ull<<20) ||
        hi->size<need || p>=cap || p==i || p==j || n==p || n==i || n==j) return false;
    const SfBlock *before=nodes+p;
    if (!(before->size>>63) || before->next!=i || before->off>=lo->off ||
        (before->size&~(1ull<<63))!=lo->off-before->off) return false;
    if (n==UINT32_MAX) {
        if (end!=span) return false;
    } else if (n>=cap || nodes[n].prev!=j || nodes[n].off!=end || !(nodes[n].size>>63)) {
        return false;
    }
    hi->off=lo->off;
    lo->off=cut;
    nodes[p].next=j;
    hi->prev=p;
    hi->next=i;
    lo->prev=j;
    lo->next=n;
    if (n!=UINT32_MAX) nodes[n].prev=i;
    return true;
}
/* One traversal of native class heads. No ownership changes. An allocation
   from the large hole is fine if a contiguous payload still fits afterwards. */
static unsigned sf_protect(const uint8_t *pool,const SfBlock *nodes,unsigned count,
                           uint64_t mask,unsigned first,uint64_t need) {
    const uint64_t span=200ull<<20, reserve=134283264;
    if (!nodes || count<192 || count>1024 || !need || need>=reserve || first>=208) return 0;
    unsigned safe=0,large=0,split=0;
    for(unsigned b=first;b<208;b++){
        if(!(mask&(1ull<<(b>>3))) || !(pool[0x28+(b>>3)]&(1u<<(b&7)))) continue;
        unsigned i=*(const uint32_t *)(pool+0x68+4*b);
        if(i>=count)return 0;
        uint64_t len=nodes[i].size,off=nodes[i].off;
        if(!len || off>=span || len>span-off || len<need)return 0;
        if(len>=reserve){
            if(len-need<reserve+65536)split=1;
            else large=b;
        }else if(!safe)safe=b;
    }
    if(!split)return 0;
    return safe?safe:large?large:UINT32_MAX;
}
