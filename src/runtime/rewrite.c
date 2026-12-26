#include "o2n/rewrite.h"

#include "o2n/spinsleep.h"
#include "o2n/util.h"

/* --- encodings ----------------------------------------------------------- */

#define A64_NOP 0xD503201Fu
#define A64_RET 0xD65F03C0u
#define A64_CLREX 0xD5033F5Fu
#define A64_UDF 0x00000000u

#define REG_ZR 31
#define REG_SP 31

#define COND_EQ 0x0
#define COND_NE 0x1
#define COND_LO 0x3
#define COND_HI 0x8
#define COND_LT 0xB
#define COND_GT 0xC

static uint32_t e_ldxr(unsigned sz, bool acq, unsigned rt, unsigned rn)
{
    return 0x085F7C00u | (sz << 30) | (acq ? 1u << 15 : 0) | (rn << 5) | rt;
}

static uint32_t e_stxr(unsigned sz, bool rel, unsigned ws, unsigned rt, unsigned rn)
{
    return 0x08007C00u | (sz << 30) | (rel ? 1u << 15 : 0) | (ws << 16) | (rn << 5) | rt;
}

/* LDXP/LDAXP and STXP/STLXP: a pair of W (x == false) or X registers. */
static uint32_t e_ldxp(bool x, bool acq, unsigned rt, unsigned rt2, unsigned rn)
{
    return 0x887F0000u | (x ? 1u << 30 : 0) | (acq ? 1u << 15 : 0) | (rt2 << 10) | (rn << 5) | rt;
}

static uint32_t e_stxp(bool x, bool rel, unsigned ws, unsigned rt, unsigned rt2, unsigned rn)
{
    return 0x88200000u | (x ? 1u << 30 : 0) | (rel ? 1u << 15 : 0) | (ws << 16) | (rt2 << 10) |
           (rn << 5) | rt;
}

static uint32_t e_alu(uint32_t op32, bool sf, unsigned rd, unsigned rn, unsigned rm)
{
    return op32 | (sf ? 0x80000000u : 0) | (rm << 16) | (rn << 5) | rd;
}

#define OP_ADD 0x0B000000u
#define OP_BIC 0x0A200000u
#define OP_EOR 0x4A000000u
#define OP_ORR 0x2A000000u
#define OP_SUBS 0x6B000000u

static uint32_t e_mov(bool sf, unsigned rd, unsigned rm)
{
    return e_alu(OP_ORR, sf, rd, REG_ZR, rm);
}

static uint32_t e_cmp(bool sf, unsigned rn, unsigned rm)
{
    return e_alu(OP_SUBS, sf, REG_ZR, rn, rm);
}

/* CCMP (register): flags of rn - rm if cond holds, else nzcv. */
static uint32_t e_ccmp(bool sf, unsigned rn, unsigned rm, unsigned nzcv, unsigned cond)
{
    return (sf ? 0xFA400000u : 0x7A400000u) | (rm << 16) | (cond << 12) | (rn << 5) | nzcv;
}

static uint32_t e_csel(bool sf, unsigned rd, unsigned rn, unsigned rm, unsigned cond)
{
    return (sf ? 0x9A800000u : 0x1A800000u) | (rm << 16) | (cond << 12) | (rn << 5) | rd;
}

/* sxtb/sxth/uxtb/uxth on W registers. */
static uint32_t e_ext(bool sign, unsigned sz, unsigned rd, unsigned rn)
{
    uint32_t base = sign ? 0x13000000u : 0x53000000u;
    uint32_t imms = sz == 0 ? 7 : 15;
    return base | (imms << 10) | (rn << 5) | rd;
}

static uint32_t e_stp_pre(unsigned rt, unsigned rt2, int off)
{
    return 0xA9800000u | (((uint32_t)(off / 8) & 0x7F) << 15) | (rt2 << 10) | (REG_SP << 5) | rt;
}

static uint32_t e_stp_off(unsigned rt, unsigned rt2, int off)
{
    return 0xA9000000u | (((uint32_t)(off / 8) & 0x7F) << 15) | (rt2 << 10) | (REG_SP << 5) | rt;
}

static uint32_t e_ldp_post(unsigned rt, unsigned rt2, int off)
{
    return 0xA8C00000u | (((uint32_t)(off / 8) & 0x7F) << 15) | (rt2 << 10) | (REG_SP << 5) | rt;
}

static uint32_t e_ldp_off(unsigned rt, unsigned rt2, int off)
{
    return 0xA9400000u | (((uint32_t)(off / 8) & 0x7F) << 15) | (rt2 << 10) | (REG_SP << 5) | rt;
}

static uint32_t e_ldr_off(unsigned rt, int off)
{
    return 0xF9400000u | ((uint32_t)(off / 8) << 10) | (REG_SP << 5) | rt;
}

static uint32_t e_str_off(unsigned rt, int off)
{
    return 0xF9000000u | ((uint32_t)(off / 8) << 10) | (REG_SP << 5) | rt;
}

static uint32_t e_stur(unsigned rt, int off)
{
    return 0xF8000000u | (((uint32_t)off & 0x1FFu) << 12) | (REG_SP << 5) | rt;
}

static uint32_t e_ldr_post(unsigned rt, int off)
{
    return 0xF8400400u | (((uint32_t)off & 0x1FFu) << 12) | (REG_SP << 5) | rt;
}

static uint32_t e_add_imm(unsigned rd, unsigned rn, unsigned imm12)
{
    return 0x91000000u | (imm12 << 10) | (rn << 5) | rd;
}

static uint32_t e_movz(bool sf, unsigned rd, unsigned imm16)
{
    return (sf ? 0xD2800000u : 0x52800000u) | (imm16 << 5) | rd;
}

static uint32_t e_mul(unsigned rd, unsigned rn, unsigned rm)
{
    return 0x9B007C00u | (rm << 16) | (rn << 5) | rd;
}

static uint32_t e_udiv(unsigned rd, unsigned rn, unsigned rm)
{
    return 0x9AC00800u | (rm << 16) | (rn << 5) | rd;
}

#define E_MRS_NZCV(rt) (0xD53B4200u | (rt))
#define E_MSR_NZCV(rt) (0xD51B4200u | (rt))

/* --- classification ------------------------------------------------------ */

static bool is_lse_amo(uint32_t i)
{
    return (i & 0x3F200C00u) == 0x38200000u;
}

static bool is_cas(uint32_t i)
{
    return (i & 0x3FA07C00u) == 0x08A07C00u;
}

static bool is_casp(uint32_t i)
{
    return (i & 0xBFA07C00u) == 0x08207C00u;
}

static bool is_tick_read(uint32_t i)
{
    uint32_t base = i & 0xFFFFFFE0u;
    return (base == 0xD53BE020u || base == 0xD53BE040u) && (i & 31) != REG_ZR;
}

int o2n_rewrite_classify(uint32_t i, const O2nRewriteOptions *opt)
{
    if ((i & 0xffe0fc00u) == 0x6e809400u) { /* UDOT Vd.4S, Vn.16B, Vm.16B */
        return O2N_SITE_UDOT;
    }
    /* Pointer authentication. */
    if ((i & 0xFFFFFBFFu) == 0xD65F0BFFu) { /* RETAA, RETAB */
        return O2N_SITE_RET_PAC;
    }
    if ((i & 0xFEDFF800u) == 0xD61F0800u) { /* BRAA(Z), BRAB(Z), BLRAA(Z), BLRAB(Z) */
        return O2N_SITE_RET_PAC;
    }
    if ((i & 0xFFFFC000u) == 0xDAC10000u) { /* PAC*, AUT* register forms */
        return O2N_SITE_NOP;
    }
    if ((i & 0xFFFFFBE0u) == 0xDAC143E0u) { /* XPACI, XPACD */
        return O2N_SITE_NOP;
    }
    if ((i & 0xFFE0FC00u) == 0x9AC03000u) { /* PACGA: becomes MOVZ Xd, #0 */
        return O2N_SITE_NOP;
    }
    if ((i & 0xFF200400u) == 0xF8200400u) { /* LDRAA, LDRAB */
        return O2N_SITE_UNSUPPORTED;
    }
    if ((i & 0xFFFFFBFFu) == 0xD69F0BFFu) { /* ERETAA/ERETAB: EL1 only */
        return O2N_SITE_UNSUPPORTED;
    }

    /* Memory tagging. Tags are always zero on the A57. */
    if ((i & 0xFFE00C00u) == 0xD9200800u) { /* STG, signed offset, no writeback */
        return O2N_SITE_NOP;
    }
    if ((i & 0xFF200000u) == 0xD9200000u) { /* other STG/STZG/ST2G/STZ2G/LDG forms */
        return O2N_SITE_UNSUPPORTED;
    }
    if ((i & 0xFFE0F800u) == 0x9AC01000u) { /* IRG, GMI */
        return O2N_SITE_UNSUPPORTED;
    }
    if ((i & 0x7FC0C000u) == 0x51800000u) { /* ADDG, SUBG */
        return O2N_SITE_UNSUPPORTED;
    }
    if (i == 0xD50330FFu) { /* SB: a speculation barrier, no architectural effect */
        return O2N_SITE_NOP;
    }

    /* Atomics and RCpc. */
    if (is_lse_amo(i)) {
        unsigned o3 = (i >> 15) & 1, opc = (i >> 12) & 7;
        unsigned a = (i >> 23) & 1, r = (i >> 22) & 1, rs = (i >> 16) & 31;
        if (!o3) {
            return O2N_SITE_LSE; /* LD<op> */
        }
        if (opc == 0) {
            return O2N_SITE_LSE; /* SWP */
        }
        if (opc == 4 && a && !r && rs == 31) {
            return O2N_SITE_RCPC; /* LDAPR */
        }
        return O2N_SITE_UNSUPPORTED;
    }
    if (is_cas(i)) {
        return O2N_SITE_LSE;
    }
    if (is_casp(i)) {
        /* An odd Rs or Rt is CONSTRAINED UNPREDICTABLE: refuse it. */
        return ((i >> 16) | i) & 1 ? O2N_SITE_UNSUPPORTED : O2N_SITE_LSE;
    }
    if ((i & 0x3F200C00u) == 0x19000000u) { /* LDAPUR*, STLUR* */
        return O2N_SITE_UNSUPPORTED;
    }

    if ((i & 0xFFE0001Fu) == 0xD4000001u) {
        return O2N_SITE_SVC;
    }
    if (opt && opt->scale_ticks && is_tick_read(i)) {
        return O2N_SITE_TICK;
    }
    return O2N_SITE_NONE;
}

uint32_t o2n_rewrite_inplace(uint32_t i)
{
    if ((i & 0xFFFFFBFFu) == 0xD65F0BFFu) {
        return A64_RET;
    }
    if ((i & 0xFEDFF800u) == 0xD61F0800u) {
        unsigned rn = (i >> 5) & 31;
        return ((i >> 21) & 1 ? 0xD63F0000u : 0xD61F0000u) | (rn << 5);
    }
    if ((i & 0xFFE0FC00u) == 0x9AC03000u) {
        /* PACGA's code is data the SDK stores beside saved registers
           (setjmp, fiber contexts) and compares with a code made again from
           the same registers later. Every code zero keeps each such pair
           equal. */
        return 0xD2800000u | (i & 31);
    }
    if (is_lse_amo(i)) { /* LDAPR{,B,H} -> LDAR{,B,H} */
        unsigned sz = i >> 30, rn = (i >> 5) & 31, rt = i & 31;
        return 0x08DFFC00u | (sz << 30) | (rn << 5) | rt;
    }
    return A64_NOP;
}

/* --- stub emission ------------------------------------------------------- */

typedef struct {
    uint32_t *out;
    size_t cap;
    size_t n;
    uint64_t base; /* runtime address of out[0] */
    bool overflow;
} Asm;

static void put(Asm *a, uint32_t w)
{
    if (a->n < a->cap) {
        a->out[a->n] = w;
    } else {
        a->overflow = true;
    }
    a->n++;
}

static uint64_t pc(const Asm *a)
{
    return a->base + a->n * 4;
}

/* `bits` is the immediate width minus one (25 for B): the reach is
 * +-2^bits instructions, +-2^(bits+2) bytes. */
static bool branch_ok(int64_t delta, unsigned bits)
{
    int64_t lim = (int64_t)1 << (bits + 2);
    return (delta & 3) == 0 && delta >= -lim && delta < lim;
}

static bool put_b(Asm *a, uint64_t target)
{
    int64_t d = (int64_t)(target - pc(a));
    if (!branch_ok(d, 25)) {
        return false;
    }
    put(a, 0x14000000u | ((uint32_t)(d >> 2) & 0x3FFFFFFu));
    return true;
}

static bool put_bl(Asm *a, uint64_t target)
{
    int64_t d = (int64_t)(target - pc(a));
    if (!branch_ok(d, 25)) {
        return false;
    }
    put(a, 0x94000000u | ((uint32_t)(d >> 2) & 0x3FFFFFFu));
    return true;
}

static void put_cbnz_w(Asm *a, unsigned rt, uint64_t target)
{
    int64_t d = (int64_t)(target - pc(a));
    put(a, 0x35000000u | (((uint32_t)(d >> 2) & 0x7FFFFu) << 5) | rt);
}

static void put_bcond(Asm *a, unsigned cond, uint64_t target)
{
    int64_t d = (int64_t)(target - pc(a));
    put(a, 0x54000000u | (((uint32_t)(d >> 2) & 0x7FFFFu) << 5) | cond);
}

/* Scratch registers: caller-saved ones that are not the instruction's
 * operands. Every scratch is saved and restored by the stub. */
static int pick_scratch_mask(unsigned *out, int count, uint32_t avoid)
{
    static const unsigned pool[] = {9, 10, 11, 12, 13, 14, 15, 16, 17};
    int n = 0;
    for (size_t k = 0; k < O2N_ARRAY_SIZE(pool) && n < count; k++) {
        unsigned r = pool[k];
        if (avoid & (1u << r)) {
            continue;
        }
        out[n++] = r;
    }
    return n == count ? 0 : -1;
}

static int pick_scratch(unsigned *out, int count, unsigned avoid0, unsigned avoid1,
                        unsigned avoid2)
{
    return pick_scratch_mask(out, count, (1u << avoid0) | (1u << avoid1) | (1u << avoid2));
}

/* Saves `count` scratch registers in 16-byte pairs and returns the frame
 * size. An odd last register is stored next to XZR and reloaded with a single
 * LDR: LDP with Rt == Rt2 is CONSTRAINED UNPREDICTABLE, and the Cortex-A57
 * raises an undefined-instruction exception for it, while qemu and LLVM
 * accept it. */
static int save_scratch(Asm *a, const unsigned *regs, int count)
{
    int pairs = (count + 1) / 2;
    int frame = pairs * 16;
    for (int p = 0; p < pairs; p++) {
        unsigned r2 = p * 2 + 1 < count ? regs[p * 2 + 1] : REG_ZR;
        put(a, p == 0 ? e_stp_pre(regs[0], r2, -frame) : e_stp_off(regs[p * 2], r2, p * 16));
    }
    return frame;
}

static void restore_scratch(Asm *a, const unsigned *regs, int count, int frame)
{
    int pairs = (count + 1) / 2;
    for (int p = pairs - 1; p >= 0; p--) {
        bool single = p * 2 + 1 >= count;
        unsigned r1 = regs[p * 2];
        if (p == 0) {
            put(a, single ? e_ldr_post(r1, frame) : e_ldp_post(r1, regs[1], frame));
        } else {
            put(a, single ? e_ldr_off(r1, p * 16) : e_ldp_off(r1, regs[p * 2 + 1], p * 16));
        }
    }
}

static bool emit_lse_amo(Asm *a, uint32_t i, uint64_t ret)
{
    unsigned sz = i >> 30, acq = (i >> 23) & 1, rel = (i >> 22) & 1;
    unsigned rs = (i >> 16) & 31, o3 = (i >> 15) & 1, opc = (i >> 12) & 7;
    unsigned rn = (i >> 5) & 31, rt = i & 31;
    bool swp = o3 != 0;
    bool minmax = !swp && opc >= 4;
    bool sf = sz == 3;
    bool narrow = sz < 2;

    unsigned r[8];
    int count = 3 + (rn == REG_SP) + (minmax ? 1 : 0) + (minmax && narrow ? 2 : 0);
    if (pick_scratch(r, count, rs, rt, rn) != 0) {
        return false;
    }
    unsigned t_old = r[0], t_new = r[1], t_st = r[2];
    int k = 3;
    unsigned t_addr = rn == REG_SP ? r[k++] : rn;
    unsigned t_flags = minmax ? r[k++] : 0;
    unsigned t_ca = minmax && narrow ? r[k++] : 0;
    unsigned t_cb = minmax && narrow ? r[k++] : 0;

    int frame = save_scratch(a, r, count);
    if (rn == REG_SP) {
        put(a, e_add_imm(t_addr, REG_SP, (unsigned)frame));
    }
    if (minmax) {
        put(a, E_MRS_NZCV(t_flags));
    }
    uint64_t loop = pc(a);
    put(a, e_ldxr(sz, acq, t_old, t_addr));
    unsigned src = t_new;
    if (swp) {
        src = rs;
    } else {
        switch (opc) {
        case 0:
            put(a, e_alu(OP_ADD, sf, t_new, t_old, rs));
            break;
        case 1:
            put(a, e_alu(OP_BIC, sf, t_new, t_old, rs));
            break;
        case 2:
            put(a, e_alu(OP_EOR, sf, t_new, t_old, rs));
            break;
        case 3:
            put(a, e_alu(OP_ORR, sf, t_new, t_old, rs));
            break;
        default: {
            bool sign = opc == 4 || opc == 5;
            static const unsigned cond[4] = {COND_GT, COND_LT, COND_HI, COND_LO};
            if (narrow) {
                if (sign) {
                    put(a, e_ext(true, sz, t_ca, t_old));
                } else {
                    put(a, e_mov(false, t_ca, t_old)); /* already zero-extended */
                }
                put(a, e_ext(sign, sz, t_cb, rs));
                put(a, e_cmp(false, t_ca, t_cb));
            } else {
                put(a, e_cmp(sf, t_old, rs));
            }
            put(a, e_csel(sf, t_new, t_old, rs, cond[opc - 4]));
            break;
        }
        }
    }
    put(a, e_stxr(sz, rel, t_st, src, t_addr));
    put_cbnz_w(a, t_st, loop);
    if (rt != REG_ZR) {
        put(a, e_mov(sf, rt, t_old));
    }
    if (minmax) {
        put(a, E_MSR_NZCV(t_flags));
    }
    restore_scratch(a, r, count, frame);
    return put_b(a, ret);
}

/* The counter of a module's failed CAS tries (o2n/spinsleep.h). A stub calls
 * it after a try that failed, with its return address in x30 and, at the
 * stack pointer, the game's x30, the address and the value found. The
 * counter's state (O2nSpinState) lies below the stack pointer: nothing
 * there is the game's (AAPCS64 has no red zone), a call the game makes
 * between two tries overwrites it, and then the count starts again. */
static const uint32_t k_spin_count[] = {
    0xA9BE07E0u, /*     stp   x0, x1, [sp, #-32]! */
    0xA9010FE2u, /*     stp   x2, x3, [sp, #16] */
    0xA94287E0u, /*     ldp   x0, x1, [sp, #40]    the address, the value found */
    0xA97E0FE2u, /*     ldp   x2, x3, [sp, #-32]   the last failed try's */
    0xEB02001Fu, /*     cmp   x0, x2 */
    0xFA430020u, /*     ccmp  x1, x3, #0, eq */
    0xF85F03E2u, /*     ldur  x2, [sp, #-16]       the tries before it */
    0x9A8217E2u, /*     csinc x2, xzr, x2, ne      one more, or none */
    0xA93E07E0u, /*     stp   x0, x1, [sp, #-32] */
    0xF81F03E2u, /*     stur  x2, [sp, #-16] */
    0xB40000A2u, /*     cbz   x2, 1f */
    0xF2401C5Fu, /*     tst   x2, #O2N_SPIN_TRIES - 1 */
    0x54000061u, /*     b.ne  1f */
    0x58FFFE23u, /*     ldr   x3, the literal before the counter */
    0xD61F0060u, /*     br    x3                   o2n_spin_entry */
    0xA9410FE2u, /* 1:  ldp   x2, x3, [sp, #16] */
    0xA8C207E0u, /*     ldp   x0, x1, [sp], #32 */
    0xD65F03C0u, /*     ret */
};
#define SPIN_LIT_WORDS 2u
_Static_assert(O2N_SPIN_TRIES == 256, "the tst above");
_Static_assert(O2N_ARRAY_SIZE(k_spin_count) + SPIN_LIT_WORDS + 1 == O2N_REWRITE_SPIN_WORDS,
               "the counter, its literal and the literal's alignment");

/* A stub's call of it: the 32 bytes pushed, and from the stub's stack pointer
 * the place of O2nSpinState.tries. */
#define SPIN_CALL 32
#define SPIN_TRIES_AT (-SPIN_CALL - 32 - (int)sizeof(O2nSpinState) +                             \
                       (int)offsetof(O2nSpinState, tries))

uint64_t o2n_rewrite_spin_count(uint64_t addr, const O2nRewriteOptions *opt, uint32_t *out,
                                size_t cap, size_t *used)
{
    Asm a = {out, cap, 0, addr, false};
    if (pc(&a) & 7) {
        put(&a, A64_UDF);
    }
    put(&a, (uint32_t)opt->spin_entry);
    put(&a, (uint32_t)(opt->spin_entry >> 32));
    uint64_t at = pc(&a);
    for (size_t k = 0; k < O2N_ARRAY_SIZE(k_spin_count); k++) {
        put(&a, k_spin_count[k]);
    }
    *used = a.n;
    return a.overflow ? 0 : at;
}

/* spin: the module's counter of failed tries (0: none). A try that works
 * clears the count, so the tries counted are of one wait. */
static bool emit_cas(Asm *a, uint32_t i, uint64_t ret, uint64_t spin)
{
    unsigned sz = i >> 30, acq = (i >> 22) & 1, rel = (i >> 15) & 1;
    unsigned rs = (i >> 16) & 31, rn = (i >> 5) & 31, rt = i & 31;
    bool sf = sz == 3;
    bool narrow = sz < 2;

    unsigned r[8];
    int count = 3 + (rn == REG_SP) + (narrow ? 1 : 0);
    if (pick_scratch(r, count, rs, rt, rn) != 0) {
        return false;
    }
    unsigned t_old = r[0], t_st = r[1], t_flags = r[2];
    int k = 3;
    unsigned t_addr = rn == REG_SP ? r[k++] : rn;
    unsigned t_cmp = narrow ? r[k++] : rs;

    int frame = save_scratch(a, r, count);
    if (rn == REG_SP) {
        put(a, e_add_imm(t_addr, REG_SP, (unsigned)frame));
    }
    put(a, E_MRS_NZCV(t_flags));
    if (narrow) {
        put(a, e_ext(false, sz, t_cmp, rs));
    }
    uint64_t loop = pc(a);
    put(a, e_ldxr(sz, acq, t_old, t_addr));
    put(a, e_cmp(sf, t_old, t_cmp));
    uint64_t bne_at = pc(a);
    put(a, 0); /* b.ne fail, patched below */
    put(a, e_stxr(sz, rel, t_st, rt, t_addr));
    put_cbnz_w(a, t_st, loop);
    if (spin) {
        put(a, e_stur(REG_ZR, SPIN_TRIES_AT));
    }
    uint64_t b_done_at = pc(a);
    put(a, 0); /* b done */
    uint64_t fail = pc(a);
    put(a, A64_CLREX);
    if (spin) {
        put(a, e_stp_pre(30, t_addr, -SPIN_CALL));
        put(a, e_str_off(t_old, 16));
        if (!put_bl(a, spin)) {
            return false;
        }
        put(a, e_ldr_post(30, SPIN_CALL));
    }
    uint64_t done = pc(a);
    if (rs != REG_ZR) {
        put(a, e_mov(sf, rs, t_old));
    }
    put(a, E_MSR_NZCV(t_flags));
    restore_scratch(a, r, count, frame);
    bool ok = put_b(a, ret);

    /* Back-patch the forward branches. */
    size_t bne_idx = (size_t)((bne_at - a->base) / 4);
    size_t bd_idx = (size_t)((b_done_at - a->base) / 4);
    if (bne_idx < a->cap) {
        a->out[bne_idx] = 0x54000000u | ((((uint32_t)((fail - bne_at) >> 2)) & 0x7FFFFu) << 5) |
                          COND_NE;
    }
    if (bd_idx < a->cap) {
        a->out[bd_idx] = 0x14000000u | ((uint32_t)((done - b_done_at) >> 2) & 0x3FFFFFFu);
    }
    (void)put_bcond;
    return ok;
}

/* CASP{,A,L,AL} Rs, Rs+1, Rt, Rt+1, [Rn]: compares the pair in memory with
 * Rs:Rs+1 and stores Rt:Rt+1 when they are equal; Rs:Rs+1 always gets the old
 * pair. An LDXP is single-copy atomic only together with a successful STXP,
 * so a failed compare stores the pair it read back (what libatomic does for
 * 128-bit loads on ARMv8.0). CASP needs write access either way. Register 31
 * in a pair (Rs or Rt = 30) is XZR. */
static bool emit_casp(Asm *a, uint32_t i, uint64_t ret)
{
    bool x = (i >> 30) & 1;
    unsigned acq = (i >> 22) & 1, rel = (i >> 15) & 1;
    unsigned rs = (i >> 16) & 31, rn = (i >> 5) & 31, rt = i & 31;
    unsigned rs2 = rs + 1, rt2 = rt + 1;
    if ((rs | rt) & 1) {
        return false;
    }

    unsigned r[8];
    int count = 4 + (rn == REG_SP);
    uint32_t avoid = (1u << rs) | (1u << rs2) | (1u << rt) | (1u << rt2) | (1u << rn);
    if (pick_scratch_mask(r, count, avoid) != 0) {
        return false;
    }
    unsigned t_lo = r[0], t_hi = r[1], t_st = r[2], t_flags = r[3];
    unsigned t_addr = rn == REG_SP ? r[4] : rn;

    int frame = save_scratch(a, r, count);
    if (rn == REG_SP) {
        put(a, e_add_imm(t_addr, REG_SP, (unsigned)frame));
    }
    put(a, E_MRS_NZCV(t_flags));
    uint64_t loop = pc(a);
    put(a, e_ldxp(x, acq, t_lo, t_hi, t_addr));
    put(a, e_cmp(x, t_lo, rs));
    put(a, e_ccmp(x, t_hi, rs2, 0, COND_EQ));
    uint64_t bne_at = pc(a);
    put(a, 0); /* b.ne fail, patched below */
    put(a, e_stxp(x, rel, t_st, rt, rt2, t_addr));
    put_cbnz_w(a, t_st, loop);
    uint64_t b_done_at = pc(a);
    put(a, 0); /* b done */
    uint64_t fail = pc(a);
    put(a, e_stxp(x, rel, t_st, t_lo, t_hi, t_addr));
    put_cbnz_w(a, t_st, loop);
    uint64_t done = pc(a);
    put(a, e_mov(x, rs, t_lo));
    put(a, e_mov(x, rs2, t_hi));
    put(a, E_MSR_NZCV(t_flags));
    restore_scratch(a, r, count, frame);
    bool ok = put_b(a, ret);

    size_t bne_idx = (size_t)((bne_at - a->base) / 4);
    size_t bd_idx = (size_t)((b_done_at - a->base) / 4);
    if (bne_idx < a->cap) {
        a->out[bne_idx] = 0x54000000u | ((((uint32_t)((fail - bne_at) >> 2)) & 0x7FFFFu) << 5) |
                          COND_NE;
    }
    if (bd_idx < a->cap) {
        a->out[bd_idx] = 0x14000000u | ((uint32_t)((done - b_done_at) >> 2) & 0x3FFFFFFu);
    }
    return ok;
}

static bool emit_tick(Asm *a, uint32_t i, uint64_t ret)
{
    unsigned rd = i & 31;
    unsigned r[2];
    if (pick_scratch(r, 2, rd, rd, rd) != 0) {
        return false;
    }
    put(a, i); /* the original counter read */
    put(a, e_stp_pre(r[0], r[1], -16));
    put(a, e_movz(true, r[0], 625));
    put(a, e_mul(rd, rd, r[0]));
    put(a, e_movz(true, r[0], 384));
    put(a, e_udiv(rd, rd, r[0]));
    put(a, e_ldp_post(r[0], r[1], 16));
    return put_b(a, ret);
}

static bool emit_svc(Asm *a, uint32_t i, uint64_t ret, uint64_t gate)
{
    unsigned imm = (i >> 5) & 0xFFFF;
    /* Literal first (8-byte aligned by the caller), code after it. */
    put(a, (uint32_t)gate);
    put(a, (uint32_t)(gate >> 32));
    put(a, e_stp_pre(29, 30, -16));
    put(a, e_movz(false, 16, imm));
    put(a, 0x58000000u | ((((uint32_t)-4) & 0x7FFFFu) << 5) | 17); /* ldr x17, lit */
    put(a, 0xD63F0000u | (17u << 5));                            /* blr x17 */
    put(a, e_ldp_post(29, 30, 16));
    return put_b(a, ret);
}

/* Sum products in 32-bit lanes before accumulating. Keep both operands
   live through UMULL2, including when either aliases the accumulator. */
static bool emit_udot(Asm *a, uint32_t i, uint64_t ret)
{
    unsigned d = i & 31, n = (i >> 5) & 31, m = (i >> 16) & 31;
    unsigned x = 0;
    while (x == d || x == n || x == m) {
        x++;
    }
    unsigned y = x + 1;
    while (y == d || y == n || y == m) {
        y++;
    }
    put(a, 0xadbf03e0u | (y << 10) | x); /* stp qx,qy,[sp,#-32]! */
    put(a, 0x2e20c000u | (m << 16) | (n << 5) | x); /* umull */
    put(a, 0x6e20c000u | (m << 16) | (n << 5) | y); /* umull2 */
    put(a, 0x6e602800u | (x << 5) | x); /* uaddlp */
    put(a, 0x6e602800u | (y << 5) | y);
    put(a, 0x4ea0bc00u | (y << 16) | (x << 5) | x); /* addp */
    put(a, 0x4ea08400u | (x << 16) | (d << 5) | d); /* add */
    put(a, 0xacc103e0u | (y << 10) | x); /* ldp qx,qy,[sp],#32 */
    return put_b(a, ret);
}

size_t o2n_rewrite_stub_words(uint32_t insn, const O2nRewriteOptions *opt)
{
    switch (o2n_rewrite_classify(insn, opt)) {
    case O2N_SITE_UDOT:
        return 9;
    case O2N_SITE_LSE:
        return 24;
    case O2N_SITE_SVC:
        return 9 + 1; /* + alignment pad */
    case O2N_SITE_TICK:
        return 8;
    default:
        return 0;
    }
}

long o2n_rewrite_emit(uint32_t insn, uint64_t site_addr, uint64_t stub_addr,
                      const O2nRewriteOptions *opt, uint32_t *out, size_t cap, size_t *used)
{
    Asm a = {out, cap, 0, stub_addr, false};
    uint64_t ret = site_addr + 4;
    long entry = 0;
    bool ok;
    switch (o2n_rewrite_classify(insn, opt)) {
    case O2N_SITE_UDOT:
        ok = emit_udot(&a, insn, ret);
        break;
    case O2N_SITE_LSE:
        ok = is_casp(insn)  ? emit_casp(&a, insn, ret)
             : is_cas(insn) ? emit_cas(&a, insn, ret, opt ? opt->spin_count : 0)
                            : emit_lse_amo(&a, insn, ret);
        break;
    case O2N_SITE_TICK:
        ok = emit_tick(&a, insn, ret);
        break;
    case O2N_SITE_SVC:
        if (pc(&a) & 7) {
            put(&a, A64_UDF);
        }
        entry = (long)a.n + 2;
        ok = emit_svc(&a, insn, ret, opt ? opt->gate_entry : 0);
        break;
    default:
        ok = false;
        break;
    }
    *used = a.n;
    if (!ok || a.overflow) {
        return -1;
    }
    return entry;
}

void o2n_rewrite_scan(const uint32_t *text, size_t words, const O2nRewriteOptions *opt,
                      O2nRewriteStats *st)
{
    o2n_memset(st, 0, sizeof(*st));
    for (size_t k = 0; k < words; k++) {
        uint32_t i = text[k];
        int kind = o2n_rewrite_classify(i, opt);
        if (kind == O2N_SITE_NONE) {
            continue;
        }
        if (kind == O2N_SITE_UNSUPPORTED) {
            if (!st->unsupported) {
                st->first_unsupported_off = (uint32_t)(k * 4);
                st->first_unsupported_insn = i;
            }
            st->unsupported++;
            continue;
        }
        st->sites[kind]++;
        st->cas += is_cas(i);
        st->patch_words += o2n_rewrite_stub_words(i, opt);
        if (kind == O2N_SITE_SVC) {
            unsigned imm = (i >> 5) & 0xFF;
            st->svc_seen[imm / 8] |= (uint8_t)(1u << (imm % 8));
        }
    }
    if (st->cas && opt && opt->spin_entry) {
        st->patch_words += O2N_REWRITE_SPIN_WORDS;
    }
}

int o2n_rewrite_apply(O2nRewriteTarget *t, const O2nRewriteOptions *opt, O2nRewriteStats *st,
                      char *err, size_t errsz)
{
    o2n_rewrite_scan(t->text, t->text_words, opt, st);
    if (st->unsupported) {
        o2n_snprintf(err, errsz,
                     "%u unsupported instruction(s); first %08x at text+0x%x",
                     st->unsupported, st->first_unsupported_insn, st->first_unsupported_off);
        return -1;
    }
    size_t start_used = t->patch_used;
    O2nRewriteOptions with;
    if (opt) {
        with = *opt;
        with.spin_count = 0;
        if (st->cas && opt->spin_entry) {
            size_t used = 0;
            with.spin_count = o2n_rewrite_spin_count(t->patch_addr + t->patch_used * 4, opt,
                                                     t->patch + t->patch_used,
                                                     t->patch_cap - t->patch_used, &used);
            if (!with.spin_count) {
                o2n_snprintf(err, errsz, "patch area full at the counter of failed tries");
                return -1;
            }
            t->patch_used += used;
        }
        opt = &with;
    }
    for (size_t k = 0; k < t->text_words; k++) {
        uint32_t i = t->text[k];
        int kind = o2n_rewrite_classify(i, opt);
        if (kind < 0) {
            continue;
        }
        if (kind == O2N_SITE_RET_PAC || kind == O2N_SITE_NOP || kind == O2N_SITE_RCPC) {
            t->text[k] = o2n_rewrite_inplace(i);
            continue;
        }
        uint64_t site = t->text_addr + k * 4;
        uint64_t stub = t->patch_addr + t->patch_used * 4;
        size_t used = 0;
        long entry = o2n_rewrite_emit(i, site, stub, opt, t->patch + t->patch_used,
                                      t->patch_cap - t->patch_used, &used);
        if (entry < 0) {
            o2n_snprintf(err, errsz, "cannot emit stub for %08x at text+0x%zx (%s)", i, k * 4,
                         t->patch_used + used > t->patch_cap ? "patch area full"
                                                             : "out of branch range");
            return -1;
        }
        int64_t d = (int64_t)(stub + (uint64_t)entry * 4 - site);
        if (!branch_ok(d, 25)) {
            o2n_snprintf(err, errsz, "stub for text+0x%zx is out of branch range", k * 4);
            return -1;
        }
        t->text[k] = 0x14000000u | ((uint32_t)(d >> 2) & 0x3FFFFFFu);
        t->patch_used += used;
    }
    st->patch_words = t->patch_used - start_used;
    return 0;
}

const char *o2n_site_kind_name(int kind)
{
    static const char *const names[O2N_SITE_KINDS] = {"ret_pac", "nop", "rcpc",
                                                      "lse",     "svc", "tick", "udot"};
    if (kind >= 0 && kind < O2N_SITE_KINDS) {
        return names[kind];
    }
    return kind == O2N_SITE_UNSUPPORTED ? "unsupported" : "none";
}
