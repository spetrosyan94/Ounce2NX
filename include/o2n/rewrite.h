#pragma once

/*
 * A64 rewriter: makes Switch 2 module text executable on the Cortex-A57
 * (ARMv8.0-A).
 *
 * What changes, and why:
 *
 *   ret_pac  RETAA/RETAB -> RET; BRAA/BLRAA/... -> BR/BLR       in place
 *   nop      register forms of PAC, AUT and XPAC; STG (no writeback); SB -> NOP
 *   rcpc     LDAPR/LDAPRB/LDAPRH -> LDAR/LDARB/LDARH              in place
 *   lse      LD<op>/SWP/CAS (all sizes and orderings) -> LDXR/STXR stub;
 *            CASP (both sizes, all orderings) -> LDXP/STXP stub. With
 *            spin_entry a CAS that fails counts its try (o2n/spinsleep.h)
 *   udot     UDOT Vd.4S, Vn.16B, Vm.16B -> widening multiplies and pairwise sums
 *   svc      SVC #imm -> stub that calls the runtime's SVC gate
 *   tick     MRS CNTPCT_EL0/CNTVCT_EL0 -> stub that rescales the counter
 *            (Switch 2 SDKs convert ticks at 31.25 MHz; the Switch 1
 *            counter runs at 19.2 MHz)
 *
 * HINT-space instructions (PACIASP, PACIBSP, AUTIASP, AUTIBSP, PACIAZ, ...,
 * XPACLRI, BTI) already execute as NOP on ARMv8.0 and are left untouched.
 *
 * In-place rewrites keep the instruction size. Stubs live in a patch area
 * within B range (+-128 MiB) of every site: the site becomes `b stub`, and
 * the stub ends with `b site+4`. Stubs preserve every register and the
 * condition flags except the instruction's architectural outputs.
 *
 * Any other ARMv8.1+ encoding the rewriter recognises but cannot translate is
 * counted as unsupported; the caller must refuse to run such a module.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    O2N_SITE_RET_PAC = 0,
    O2N_SITE_NOP,
    O2N_SITE_RCPC,
    O2N_SITE_LSE,
    O2N_SITE_SVC,
    O2N_SITE_TICK,
    O2N_SITE_UDOT,
    O2N_SITE_KINDS,
} O2nSiteKind;

#define O2N_SITE_NONE (-1)
#define O2N_SITE_UNSUPPORTED (-2)

typedef struct {
    bool scale_ticks;    /* rewrite counter reads (Switch 2 modules) */
    uint64_t gate_entry; /* absolute address of o2n_svc_trampoline */
    uint64_t spin_entry; /* absolute address of o2n_spin_entry: CAS stubs count
                            the tries that fail the same way; 0: they do not */
    uint64_t spin_count; /* for o2n_rewrite_emit: where o2n_rewrite_spin_count
                            put the counter. o2n_rewrite_apply makes its own */
} O2nRewriteOptions;

typedef struct {
    uint32_t sites[O2N_SITE_KINDS];
    uint32_t cas; /* the CAS sites among the LSE ones */
    uint32_t unsupported;
    uint32_t first_unsupported_off; /* byte offset into text */
    uint32_t first_unsupported_insn;
    uint64_t patch_words; /* pass 1: upper bound; pass 2: used */
    uint8_t svc_seen[0x100 / 8];
} O2nRewriteStats;

typedef struct {
    uint32_t *text;      /* writable view of the module text */
    size_t text_words;
    uint64_t text_addr;  /* runtime address of text[0] */
    uint32_t *patch;     /* writable view of the patch area */
    size_t patch_cap;    /* words */
    size_t patch_used;   /* words; advanced by o2n_rewrite_apply */
    uint64_t patch_addr; /* runtime address of patch[0] */
} O2nRewriteTarget;

/* Classifies one instruction: an O2nSiteKind, O2N_SITE_NONE or
 * O2N_SITE_UNSUPPORTED. */
int o2n_rewrite_classify(uint32_t insn, const O2nRewriteOptions *opt);

/* Upper bound of patch words one site needs (0 for in-place rewrites). */
size_t o2n_rewrite_stub_words(uint32_t insn, const O2nRewriteOptions *opt);

/* Pass 1: counts sites and patch words. Does not write. */
void o2n_rewrite_scan(const uint32_t *text, size_t words, const O2nRewriteOptions *opt,
                      O2nRewriteStats *st);

/* Pass 2: rewrites text in place and appends stubs to the patch area.
 * Fails without a partial result being usable: on error the caller discards
 * the image. */
int o2n_rewrite_apply(O2nRewriteTarget *t, const O2nRewriteOptions *opt, O2nRewriteStats *st,
                      char *err, size_t errsz);

/* Emits the stub for one site at stub_addr. Returns the entry offset (words)
 * of the stub's first instruction, or -1. *used receives the words written.
 * Exposed for tests. */
long o2n_rewrite_emit(uint32_t insn, uint64_t site_addr, uint64_t stub_addr,
                      const O2nRewriteOptions *opt, uint32_t *out, size_t cap, size_t *used);

/* Writes the counter the CAS stubs of one module call (at most
 * O2N_REWRITE_SPIN_WORDS words) at addr, for opt->spin_entry. Returns its
 * address for opt->spin_count, or 0 if it does not fit. Exposed for tests. */
#define O2N_REWRITE_SPIN_WORDS 21u
uint64_t o2n_rewrite_spin_count(uint64_t addr, const O2nRewriteOptions *opt, uint32_t *out,
                                size_t cap, size_t *used);

/* In-place replacement for RET_PAC / NOP / RCPC sites. */
uint32_t o2n_rewrite_inplace(uint32_t insn);

const char *o2n_site_kind_name(int kind);
