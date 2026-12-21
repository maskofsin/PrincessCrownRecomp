/* sh2_aot_emit.c — Ahead-of-Time (AOT) SH-2 -> C11 static recompiler.
 *
 * Completely game-agnostic: reads declared SH-2 modules from any game.toml's
 * disc image, discovers reachable code via recursive-descent CFG analysis
 * seeded from entry points, BSR/branch targets, aligned intra-module pointer
 * tables, and standard SH-2 function prologues, and emits sharded C11 files
 * targeting runner/include/sh2_aot.h.
 *
 * Each 256-byte aligned chunk becomes one small self-contained C function with
 * an O(1) entry switch for every discovered instruction inside that chunk,
 * direct C `goto` for intra-chunk branches, exact delay-slot evaluation, and
 * compile-time FNV-1a code-word hashes for airtight SMC/overlay safety.
 */
#include "sh2_aot_emit.h"
#include "../../external/sh2-recomp-core/common/sh2_isa.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MKDIR(p) mkdir((p), 0755)
#endif

#define AOT_MAX_SHARDS 16u

static uint16_t rd16_be(const uint8_t *buf, uint32_t off)
{
    return (uint16_t)(((uint16_t)buf[off] << 8) | buf[off + 1u]);
}

static uint32_t rd32_be(const uint8_t *buf, uint32_t off)
{
    return ((uint32_t)buf[off] << 24) | ((uint32_t)buf[off + 1u] << 16) |
           ((uint32_t)buf[off + 2u] << 8) | buf[off + 3u];
}

static void sanitize_ident(const char *src, char *dst, size_t cap)
{
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < cap; i++) {
        unsigned char ch = (unsigned char)src[i];
        dst[j++] = (isalnum(ch) || ch == '_') ? (char)ch : '_';
    }
    if (j == 0 && cap > 1) dst[j++] = 'm';
    dst[j] = '\0';
}

/* Can this non-branch SH-2 instruction be emitted inline safely in AOT C?
 * Instructions that change SR.I, enter exceptions, or sleep return 0 so they
 * execute on the canonical sh2_step() path with immediate IRQ re-evaluation. */
static int is_inline_safe_nonbranch(const sh2_insn *in)
{
    if (in->op == SH2_OP_INVALID) return 0;
    if (in->flags & SH2F_BRANCH) return 0;
    switch (in->op) {
    case SH2_OP_LDC_SR:
    case SH2_OP_LDCL_SR:
    case SH2_OP_SLEEP:
    case SH2_OP_TRAPA:
    case SH2_OP_RTE:
        return 0;
    default:
        return 1;
    }
}

static int is_valid_delay_slot(const sh2_insn *slot)
{
    if (!is_inline_safe_nonbranch(slot)) return 0;
    if ((slot->flags & SH2F_NOSLOT) &&
        slot->op != SH2_OP_MOVA &&
        slot->op != SH2_OP_MOVW_PC &&
        slot->op != SH2_OP_MOVL_PC) {
        return 0;
    }
    return 1;
}

/* Validate a speculative candidate entry point before adding it to CFG worklist.
 * Walks up to 24 linear instructions (stopping cleanly at valid control-flow
 * end) and rejects sequences that hit invalid opcodes, illegal delay slots, or
 * runs of 0x0000/0xFFFF filler words. */
static int looks_like_code(const uint8_t *img, uint32_t base, uint32_t size, uint32_t addr)
{
    if (addr < base || addr + 2u > base + size || (addr & 1u)) return 0;
    uint32_t cur = addr;
    int zeros = 0, insns = 0;
    while (insns < 24 && cur + 2u <= base + size) {
        uint16_t raw = rd16_be(img, cur - base);
        if (raw == 0x0000u || raw == 0xFFFFu) {
            if (++zeros >= 2) return 0;
            return 0; /* 0x0000 and 0xFFFF are invalid SH-2 opcodes anyway */
        }
        sh2_insn in;
        if (!sh2_decode(raw, cur, &in)) return 0;
        /* Reject privileged/rare nonsense as first opcode of a speculative seed */
        if (insns == 0 && (in.op == SH2_OP_TRAPA || in.op == SH2_OP_SLEEP ||
                           in.op == SH2_OP_RTE || in.op == SH2_OP_LDC_VBR ||
                           in.op == SH2_OP_LDCL_VBR)) {
            return 0;
        }
        insns++;
        if (in.flags & SH2F_BRANCH) {
            if (in.flags & SH2F_DELAY) {
                if (cur + 4u > base + size) return 0;
                uint16_t sraw = rd16_be(img, cur + 2u - base);
                sh2_insn slot;
                if (!sh2_decode(sraw, cur + 2u, &slot)) return 0;
                if ((slot.flags & SH2F_NOSLOT) &&
                    slot.op != SH2_OP_MOVA &&
                    slot.op != SH2_OP_MOVW_PC &&
                    slot.op != SH2_OP_MOVL_PC) {
                    return 0;
                }
                if (in.flags & SH2F_ENDBLOCK) return 1;
                cur += 4u;
                continue;
            }
            if (in.flags & SH2F_ENDBLOCK) return 1;
            cur += 2u;
            continue;
        }
        cur += 2u;
    }
    return insns >= 2;
}

typedef struct {
    uint32_t *items;
    uint32_t  head, tail, cap;
} addr_queue;

static void q_push(addr_queue *q, uint32_t a)
{
    if (q->tail >= q->cap) {
        uint32_t ncap = q->cap ? q->cap * 2u : 65536u;
        uint32_t *ni = (uint32_t *)realloc(q->items, ncap * sizeof(uint32_t));
        if (!ni) return;
        q->items = ni;
        q->cap = ncap;
    }
    q->items[q->tail++] = a;
}

/* Mark code words reachable via recursive-descent CFG analysis.
 * `code_flags[i]` bit 0 = executable instruction start at `base + i*2`,
 *                 bit 1 = branch/entry target,
 *                 bit 2 = delay-slot instruction (still code for hashing!). */
static void discover_code(const uint8_t *img, uint32_t base, uint32_t size,
                          const gc_module *mod, uint8_t *code_flags)
{
    uint32_t nwords = size >> 1;
    addr_queue q = {0};

    /* 1. Seed declared entry point & explicit entries[] */
    if (mod->entry >= base && mod->entry < base + size && !(mod->entry & 1u)) {
        uint32_t idx = (mod->entry - base) >> 1;
        code_flags[idx] |= 2u;
        q_push(&q, mod->entry);
    }
    for (int e = 0; e < mod->nentries; e++) {
        uint32_t a = mod->entries[e];
        if (a >= base && a < base + size && !(a & 1u)) {
            uint32_t idx = (a - base) >> 1;
            if (!(code_flags[idx] & 2u)) {
                code_flags[idx] |= 2u;
                q_push(&q, a);
            }
        }
    }

    /* 2. Seed aligned 32-bit intra-module pointers (jump tables, vtables,
     *    callbacks, state handlers, Slave SH-2 entry points). */
    for (uint32_t off = 0; off + 4u <= size; off += 4u) {
        uint32_t ptr = rd32_be(img, off);
        uint32_t can = ptr & 0x07FFFFFFu;
        if ((ptr >> 29) <= 1u && can >= base && can < base + size && !(can & 1u)) {
            uint32_t idx = (can - base) >> 1;
            if (!(code_flags[idx] & 2u) && looks_like_code(img, base, size, can)) {
                code_flags[idx] |= 2u;
                q_push(&q, can);
            }
        }
    }

    /* 3. Seed standard GCC-SH / Hitachi SHC function prologues:
     *    - sts.l pr,@-r15 (0x4F22)
     *    - mov.l r8..r14,@-r15 (0x2F86..0x2FE6) immediately followed by another push/mov */
    for (uint32_t off = 0; off + 4u <= size; off += 2u) {
        uint16_t w0 = rd16_be(img, off);
        uint16_t w1 = rd16_be(img, off + 2u);
        int is_pro = 0;
        if (w0 == 0x4F22u) {
            is_pro = 1;
        } else if (w0 == 0x000Bu && w1 == 0x0009u) {
            /* Null-callback / leaf stub: rts; nop */
            is_pro = 1;
        } else if ((w0 & 0xFF00u) == 0xE000u && w1 == 0x400Eu) {
            /* Standard SH-2 IRQ-mask entry prologue: mov #imm,r0; ldc r0,sr */
            is_pro = 1;
        } else if ((w0 & 0xFF0Fu) == 0x2F06u && ((w0 >> 4) & 0xFu) >= 8u && ((w0 >> 4) & 0xFu) <= 14u) {
            if (w1 == 0x4F22u || ((w1 & 0xFF0Fu) == 0x2F06u) || (w1 & 0xFF00u) == 0x7F00u ||
                (w1 & 0xF00Fu) == 0x6003u) {
                is_pro = 1;
            }
        }
        if (is_pro) {
            uint32_t a = base + off;
            uint32_t idx = off >> 1;
            if (!(code_flags[idx] & 2u) &&
                ((w0 == 0x000Bu && w1 == 0x0009u) || looks_like_code(img, base, size, a))) {
                code_flags[idx] |= 2u;
                q_push(&q, a);
            }
        }
    }

    /* 4. Recursive-descent CFG walk + GCC-SH 8-bit & 16-bit relative switch tables */
    while (q.head < q.tail) {
        uint32_t pc = q.items[q.head++];
        uint32_t last_mova = 0;
        int      saw_movw_r0 = 0;
        int      saw_movb_r0 = 0;
        int      saw_extub   = 0;
        while (pc >= base && pc + 2u <= base + size) {
            uint32_t idx = (pc - base) >> 1;
            if (code_flags[idx] & 1u) break; /* already walked */
            uint16_t raw = rd16_be(img, pc - base);
            sh2_insn in;
            if (!sh2_decode(raw, pc, &in)) break;
            code_flags[idx] |= 1u;

            if (in.op == SH2_OP_MOVA) {
                last_mova = in.target & 0x07FFFFFFu;
                saw_movw_r0 = 0;
                saw_movb_r0 = 0;
                saw_extub   = 0;
            } else if (in.op == SH2_OP_MOVW_LD0) {
                saw_movw_r0 = 1;
            } else if (in.op == SH2_OP_MOVB_LD0) {
                saw_movb_r0 = 1;
                saw_extub   = 0;
            } else if (in.op == SH2_OP_EXTUB && saw_movb_r0) {
                saw_extub = 1;
            }

            if (in.flags & SH2F_BRANCH) {
                /* GCC-SH / Hitachi SHC 8-bit relative jump table (e.g. __ashlsi3,
                 * __lshrsi3, small switches): MOVA tab,R0; MOV.B @(R0,Rm),Rn; ADD Rn,R0; JMP @R0 */
                if (in.op == SH2_OP_JMP && in.n == 0u && saw_movb_r0 &&
                    last_mova >= pc + 2u && last_mova < pc + 32u && last_mova < base + size) {
                    uint32_t tab_base = last_mova;
                    uint32_t min_pos_tgt = base + size;
                    for (uint32_t k = 0; k < 256u; k++) {
                        uint32_t epc = tab_base + k;
                        if (epc >= min_pos_tgt || epc >= base + size) break;
                        int32_t rel = saw_extub ? (int32_t)(uint8_t)img[epc - base]
                                                : (int32_t)(int8_t)img[epc - base];
                        if (rel == 0 || (rel & 1)) break;
                        uint32_t tgt = tab_base + (uint32_t)rel;
                        if (tgt < base || tgt >= base + size || !looks_like_code(img, base, size, tgt)) break;
                        if (tgt > tab_base && tgt < min_pos_tgt) min_pos_tgt = tgt;
                        uint32_t tidx = (tgt - base) >> 1;
                        if (!(code_flags[tidx] & 2u)) {
                            code_flags[tidx] |= 2u;
                            q_push(&q, tgt);
                        }
                    }
                }
                /* GCC-SH 16-bit relative switch table: MOVA tab,R0; MOV.W @(R0,Rm),Rn; ADD Rn,R0; JMP @R0
                 * or BRAF Rn with 16-bit offset table immediately after pc+4 */
                uint32_t tab_base = 0;
                if (in.op == SH2_OP_JMP && in.n == 0u && saw_movw_r0 &&
                    last_mova >= pc + 2u && last_mova < pc + 32u && last_mova < base + size) {
                    tab_base = last_mova;
                } else if (in.op == SH2_OP_BRAF && pc + 4u < base + size) {
                    tab_base = pc + 4u;
                }
                if (tab_base) {
                    uint32_t min_pos_tgt = base + size;
                    for (uint32_t k = 0; k < 256u; k++) {
                        uint32_t epc = tab_base + k * 2u;
                        if (epc >= min_pos_tgt || epc + 2u > base + size) break;
                        int16_t rel = (int16_t)rd16_be(img, epc - base);
                        if (rel == 0 || (rel & 1) || rel < -0x4000 || rel > 0x4000) break;
                        uint32_t tgt = tab_base + (uint32_t)(int32_t)rel;
                        if (tgt < base || tgt >= base + size || !looks_like_code(img, base, size, tgt)) break;
                        if (tgt > tab_base && tgt < min_pos_tgt) min_pos_tgt = tgt;
                        uint32_t tidx = (tgt - base) >> 1;
                        if (!(code_flags[tidx] & 2u)) {
                            code_flags[tidx] |= 2u;
                            q_push(&q, tgt);
                        }
                    }
                }
                /* Direct static branch / call target */
                if ((in.op == SH2_OP_BRA || in.op == SH2_OP_BSR ||
                     in.op == SH2_OP_BT  || in.op == SH2_OP_BF  ||
                     in.op == SH2_OP_BTS || in.op == SH2_OP_BFS) &&
                    in.target >= base && in.target < base + size && !(in.target & 1u)) {
                    uint32_t tidx = (in.target - base) >> 1;
                    if (!(code_flags[tidx] & 2u)) {
                        code_flags[tidx] |= 2u;
                        q_push(&q, in.target);
                    }
                }
                if (in.flags & SH2F_DELAY) {
                    if (pc + 4u <= base + size) {
                        uint16_t sraw = rd16_be(img, pc + 2u - base);
                        sh2_insn slot;
                        if (sh2_decode(sraw, pc + 2u, &slot)) {
                            code_flags[idx + 1u] |= 4u; /* delay slot word */
                        }
                    }
                    if (in.flags & SH2F_ENDBLOCK) break;
                    /* BSR/JSR/BSRF return here, BT/S & BF/S fall through here */
                    pc += 4u;
                    if (pc < base + size) {
                        uint32_t nidx = (pc - base) >> 1;
                        code_flags[nidx] |= 2u;
                    }
                    continue;
                }
                if (in.flags & SH2F_ENDBLOCK) break;
                pc += 2u;
                continue;
            }
            pc += 2u;
        }
    }

    /* Ensure every reachable instruction in nwords is sane */
    (void)nwords;
    free(q.items);
}

typedef struct {
    int            fast_blocks;
    int            local_regs;
    uint16_t       promo_gpr;   /* bit k = promote R[k] to local scalar _rK */
    int            promo_t;
    int            promo_pr;
    int            promo_gbr;
    int            promo_macl;
    int            promo_mach;
    const char    *exit_lbl;
    const uint8_t *img;
    uint32_t       base, size;
    uint32_t       c_lo, c_hi;
    uint8_t       *code_flags;
} emit_ctx;

static const char *const g_rn_loc[16] = {
    "_r0","_r1","_r2","_r3","_r4","_r5","_r6","_r7",
    "_r8","_r9","_r10","_r11","_r12","_r13","_r14","_r15"
};
static const char *const g_rn_c[16] = {
    "R[0]","R[1]","R[2]","R[3]","R[4]","R[5]","R[6]","R[7]",
    "R[8]","R[9]","R[10]","R[11]","R[12]","R[13]","R[14]","R[15]"
};
static inline const char *rn(const emit_ctx *ec, unsigned k)
{
    k &= 15u;
    return (ec->local_regs && (ec->promo_gpr & (1u << k))) ? g_rn_loc[k] : g_rn_c[k];
}
static inline const char *reg_gbr(const emit_ctx *ec)  { return (ec->local_regs && ec->promo_gbr)  ? "_gbr"  : "c->gbr"; }
static inline const char *reg_pr(const emit_ctx *ec)   { return (ec->local_regs && ec->promo_pr)   ? "_pr"   : "c->pr"; }
static inline const char *reg_macl(const emit_ctx *ec) { return (ec->local_regs && ec->promo_macl) ? "_macl" : "c->macl"; }
static inline const char *reg_mach(const emit_ctx *ec) { return (ec->local_regs && ec->promo_mach) ? "_mach" : "c->mach"; }

static void emit_pc_expr(FILE *f, uint32_t addr, uint32_t c_lo, int fast_blocks, int local_regs)
{
    addr &= 0x07FFFFFFu;
    if (fast_blocks && local_regs)
        fprintf(f, "((c->pc&0xF8000000u)|0x%08Xu)", addr);
    else if (fast_blocks && (addr & 0x07FFFF00u) == c_lo)
        fprintf(f, "(_cb|0x%02Xu)", addr & 0xFFu);
    else if (fast_blocks && addr == c_lo + 0x100u)
        fprintf(f, "(_cb+0x100u)");
    else
        fprintf(f, "(_ph|0x%08Xu)", addr);
}

typedef struct {
    uint16_t rmask, wmask, def_init;
    uint16_t gpr_uses[16];
    uint16_t t_uses, pr_uses, gbr_uses, macl_uses, mach_uses;
    int      use_t, wr_t, force_t;
    int      use_pr, wr_pr;
    int      use_gbr, wr_gbr;
    int      use_macl, wr_macl;
    int      use_mach, wr_mach;
    int      has_store;
    int      has_loop;
    int      cant_promote;
} comp_usage;

static void scan_op_regs(const sh2_insn *in, comp_usage *u, uint16_t weight)
{
    unsigned n = in->n & 15u, m = in->m & 15u;
    uint16_t rm = 0u, wm = 0u;
    int ut = 0, wt = 0, upr = 0, wpr = 0, ugb = 0, wgb = 0;
    int uml = 0, wml = 0, umh = 0, wmh = 0;
    #define RD(k_)  do { rm |= (uint16_t)(1u << (k_)); } while (0)
    #define WR(k_)  do { wm |= (uint16_t)(1u << (k_)); } while (0)
    #define UT()    do { ut = 1; } while (0)
    #define WT()    do { wt = 1; } while (0)
    #define UPR()   do { upr = 1; } while (0)
    #define WPR()   do { wpr = 1; } while (0)
    #define UGB()   do { ugb = 1; } while (0)
    #define WGB()   do { wgb = 1; } while (0)
    #define UML()   do { uml = 1; } while (0)
    #define WML()   do { wml = 1; } while (0)
    #define UMH()   do { umh = 1; } while (0)
    #define WMH()   do { wmh = 1; } while (0)
    switch (in->op) {
    case SH2_OP_MOV_RR:  RD(m); WR(n); break;
    case SH2_OP_MOV_I:
    case SH2_OP_MOVW_PC:
    case SH2_OP_MOVL_PC: WR(n); break;
    case SH2_OP_MOVA:    WR(0); break;

    case SH2_OP_MOVB_LD: case SH2_OP_MOVW_LD: case SH2_OP_MOVL_LD: RD(m); WR(n); break;
    case SH2_OP_MOVB_ST: case SH2_OP_MOVW_ST: case SH2_OP_MOVL_ST: RD(n); RD(m); u->has_store = 1; break;
    case SH2_OP_MOVB_LDP: case SH2_OP_MOVW_LDP: case SH2_OP_MOVL_LDP: RD(m); WR(m); WR(n); break;
    case SH2_OP_MOVB_STP: case SH2_OP_MOVW_STP: case SH2_OP_MOVL_STP: RD(n); WR(n); RD(m); u->has_store = 1; break;
    case SH2_OP_MOVB_LD0: case SH2_OP_MOVW_LD0: case SH2_OP_MOVL_LD0: RD(0); RD(m); WR(n); break;
    case SH2_OP_MOVB_ST0: case SH2_OP_MOVW_ST0: case SH2_OP_MOVL_ST0: RD(0); RD(n); RD(m); u->has_store = 1; break;
    case SH2_OP_MOVB_LDD: case SH2_OP_MOVW_LDD: RD(m); WR(0); break;
    case SH2_OP_MOVL_LDD: RD(m); WR(n); break;
    case SH2_OP_MOVB_STD: case SH2_OP_MOVW_STD: RD(m); RD(0); u->has_store = 1; break;
    case SH2_OP_MOVL_STD: RD(n); RD(m); u->has_store = 1; break;
    case SH2_OP_MOVB_LDG: case SH2_OP_MOVW_LDG: case SH2_OP_MOVL_LDG: UGB(); WR(0); break;
    case SH2_OP_MOVB_STG: case SH2_OP_MOVW_STG: case SH2_OP_MOVL_STG: UGB(); RD(0); u->has_store = 1; break;

    case SH2_OP_MOVT:  UT(); WR(n); break;
    case SH2_OP_SWAPB: case SH2_OP_SWAPW: case SH2_OP_NOT: case SH2_OP_NEG:
    case SH2_OP_EXTSB: case SH2_OP_EXTSW: case SH2_OP_EXTUB: case SH2_OP_EXTUW: RD(m); WR(n); break;
    case SH2_OP_XTRCT: RD(n); RD(m); WR(n); break;

    case SH2_OP_ADD: case SH2_OP_SUB: case SH2_OP_AND: case SH2_OP_OR: case SH2_OP_XOR: RD(n); RD(m); WR(n); break;
    case SH2_OP_ADD_I: RD(n); WR(n); break;
    case SH2_OP_AND_I: case SH2_OP_OR_I: case SH2_OP_XOR_I: RD(0); WR(0); break;
    case SH2_OP_ADDC: case SH2_OP_SUBC: RD(n); RD(m); WR(n); UT(); WT(); u->force_t = 1; break;
    case SH2_OP_ADDV: case SH2_OP_SUBV: RD(n); RD(m); WR(n); WT(); u->force_t = 1; break;
    case SH2_OP_NEGC: RD(m); WR(n); UT(); WT(); u->force_t = 1; break;

    case SH2_OP_CMPEQ_I: case SH2_OP_TST_I: RD(0); WT(); break;
    case SH2_OP_CMPEQ: case SH2_OP_CMPHS: case SH2_OP_CMPGE:
    case SH2_OP_CMPHI: case SH2_OP_CMPGT: case SH2_OP_CMPSTR:
    case SH2_OP_TST:   RD(n); RD(m); WT(); break;
    case SH2_OP_CMPPZ: case SH2_OP_CMPPL: RD(n); WT(); break;
    case SH2_OP_DT:    RD(n); WR(n); WT(); break;

    case SH2_OP_DIV0U: case SH2_OP_DIV0S: case SH2_OP_DIV1:
    case SH2_OP_MACL:  case SH2_OP_MACW:
    case SH2_OP_STC_SR: case SH2_OP_STCL_SR:
        u->cant_promote = 1;
        break;

    case SH2_OP_DMULS: case SH2_OP_DMULU: RD(n); RD(m); WMH(); WML(); break;
    case SH2_OP_MULL:  case SH2_OP_MULSW: case SH2_OP_MULUW: RD(n); RD(m); WML(); break;

    case SH2_OP_ANDB_G: case SH2_OP_ORB_G: case SH2_OP_XORB_G: UGB(); RD(0); u->has_store = 1; break;
    case SH2_OP_TSTB_G: UGB(); RD(0); WT(); break;
    case SH2_OP_TAS:    RD(n); WT(); u->force_t = 1; u->has_store = 1; break;

    case SH2_OP_SHLL: case SH2_OP_SHLR: case SH2_OP_SHAL: case SH2_OP_SHAR:
    case SH2_OP_ROTL: case SH2_OP_ROTR: RD(n); WR(n); WT(); break;
    case SH2_OP_ROTCL: case SH2_OP_ROTCR: RD(n); WR(n); UT(); WT(); break;
    case SH2_OP_SHLL2: case SH2_OP_SHLR2: case SH2_OP_SHLL8: case SH2_OP_SHLR8:
    case SH2_OP_SHLL16: case SH2_OP_SHLR16: RD(n); WR(n); break;

    case SH2_OP_NOP:    break;
    case SH2_OP_CLRT: case SH2_OP_SETT: WT(); break;
    case SH2_OP_CLRMAC: WMH(); WML(); break;

    case SH2_OP_STC_GBR:  UGB(); WR(n); break;
    case SH2_OP_STC_VBR:  WR(n); break;
    case SH2_OP_STS_MACH: UMH(); WR(n); break;
    case SH2_OP_STS_MACL: UML(); WR(n); break;
    case SH2_OP_STS_PR:   UPR(); WR(n); break;

    case SH2_OP_LDC_GBR:  RD(n); WGB(); break;
    case SH2_OP_LDC_VBR:  RD(n); break;
    case SH2_OP_LDS_MACH: RD(n); WMH(); break;
    case SH2_OP_LDS_MACL: RD(n); WML(); break;
    case SH2_OP_LDS_PR:   RD(n); WPR(); break;

    case SH2_OP_STCL_GBR:  RD(n); WR(n); UGB(); u->has_store = 1; break;
    case SH2_OP_STCL_VBR:  RD(n); WR(n); u->has_store = 1; break;
    case SH2_OP_STSL_MACH: RD(n); WR(n); UMH(); u->has_store = 1; break;
    case SH2_OP_STSL_MACL: RD(n); WR(n); UML(); u->has_store = 1; break;
    case SH2_OP_STSL_PR:   RD(n); WR(n); UPR(); u->has_store = 1; break;

    case SH2_OP_LDCL_GBR:  RD(n); WR(n); WGB(); break;
    case SH2_OP_LDCL_VBR:  RD(n); WR(n); break;
    case SH2_OP_LDSL_MACH: RD(n); WR(n); WMH(); break;
    case SH2_OP_LDSL_MACL: RD(n); WR(n); WML(); break;
    case SH2_OP_LDSL_PR:   RD(n); WR(n); WPR(); break;

    /* Branches */
    case SH2_OP_BT: case SH2_OP_BF: case SH2_OP_BTS: case SH2_OP_BFS:
        UT(); break;
    case SH2_OP_BSR:
        WPR(); break;
    case SH2_OP_RTS:
        UPR(); break;
    case SH2_OP_JMP: case SH2_OP_BRAF:
        RD(n); break;
    case SH2_OP_JSR: case SH2_OP_BSRF:
        RD(n); WPR(); break;
    default:
        break;
    }
    #undef RD
    #undef WR
    #undef UT
    #undef WT
    #undef UPR
    #undef WPR
    #undef UGB
    #undef WGB
    #undef UML
    #undef WML
    #undef UMH
    #undef WMH
    {
        uint16_t touched = (uint16_t)(rm | wm);
        u->rmask |= rm;
        u->wmask |= wm;
        for (unsigned k = 0; k < 16u; k++)
            if (touched & (1u << k)) u->gpr_uses[k] += weight;
        if (ut || wt)   { u->use_t    |= ut;  u->wr_t    |= wt;  u->t_uses    += weight; }
        if (upr || wpr) { u->use_pr   |= upr; u->wr_pr   |= wpr; u->pr_uses   += weight; }
        if (ugb || wgb) { u->use_gbr  |= ugb; u->wr_gbr  |= wgb; u->gbr_uses  += weight; }
        if (uml || wml) { u->use_macl |= uml; u->wr_macl |= wml; u->macl_uses += weight; }
        if (umh || wmh) { u->use_mach |= umh; u->wr_mach |= wmh; u->mach_uses += weight; }
    }
}

/* Emit a single non-branch SH-2 instruction's exact C body (does NOT touch pc/cycles).
 * Returns 1 if the op performed a memory store (can hit MMIO and clear target/_rem). */
static int emit_nonbranch_op(FILE *f, const sh2_insn *in, const char *ind, const emit_ctx *ec)
{
    int fast_blocks = ec->fast_blocks;
    int loc = ec->local_regs;
    int loc_t = loc && ec->promo_t;
    unsigned n = in->n, m = in->m;
    const char *Rn = rn(ec, n), *Rm = rn(ec, m), *R0 = rn(ec, 0);
    const char *GBR = reg_gbr(ec), *PR = reg_pr(ec), *MACL = reg_macl(ec), *MACH = reg_mach(ec);
    const char *r8  = fast_blocks ? "aot_r8_wh(s,_wh,"  : "aot_r8(c,s,";
    const char *r16 = fast_blocks ? "aot_r16_wh(s,_wh," : "aot_r16(c,s,";
    const char *r32 = fast_blocks ? "aot_r32_wh(s,_wh," : "aot_r32(c,s,";
    const char *w8  = fast_blocks ? "_mm=aot_w8_wh_rem(s,_wh,_st,"  : "aot_w8(c,s,";
    const char *w16 = fast_blocks ? "_mm=aot_w16_wh_rem(s,_wh,_st," : "aot_w16(c,s,";
    const char *w32 = fast_blocks ? "_mm=aot_w32_wh_rem(s,_wh,_st," : "aot_w32(c,s,";
    const char *tas = fast_blocks ? "_mm=aot_tas_rem" : "aot_tas";
    const char *tg  = fast_blocks ? ""                : ",&target";
    const char *phx = (fast_blocks && loc) ? "(c->pc&0xF8000000u)" : "_ph";
    int is_store = 0;
    switch (in->op) {
    case SH2_OP_MOV_RR:  fprintf(f, "%s%s=%s;\n", ind, Rn, Rm); break;
    case SH2_OP_MOV_I:   fprintf(f, "%s%s=0x%08Xu;\n", ind, Rn, (uint32_t)in->imm); break;
    case SH2_OP_MOVW_PC: {
        uint32_t t = in->target & 0x07FFFFFFu;
        if (fast_blocks && t >= ec->c_lo && t + 2u <= ec->c_hi && t >= ec->base && t + 2u <= ec->base + ec->size) {
            ec->code_flags[(t - ec->base) >> 1] |= 8u;
            uint32_t val = (uint32_t)(int32_t)(int16_t)rd16_be(ec->img, t - ec->base);
            fprintf(f, "%s%s=0x%08Xu;\n", ind, Rn, val);
        } else if (fast_blocks && t >= 0x06000000u && t < 0x06100000u) {
            fprintf(f, "%s%s=(uint32_t)(int16_t)aot_r16_wh_const(_wh,0x%Xu);\n", ind, Rn, t & 0xFFFFEu);
        } else if (fast_blocks && t >= 0x00200000u && t < 0x00300000u) {
            fprintf(f, "%s%s=(uint32_t)(int16_t)aot_r16_wh_const(s->wram_l,0x%Xu);\n", ind, Rn, t & 0xFFFFEu);
        } else {
            fprintf(f, "%s%s=(uint32_t)(int16_t)%s%s|0x%08Xu);\n", ind, Rn, r16, phx, t);
        }
        break;
    }
    case SH2_OP_MOVL_PC: {
        uint32_t t = in->target & 0x07FFFFFFu;
        if (fast_blocks && t >= ec->c_lo && t + 4u <= ec->c_hi && t >= ec->base && t + 4u <= ec->base + ec->size) {
            ec->code_flags[(t - ec->base) >> 1] |= 8u;
            ec->code_flags[((t - ec->base) >> 1) + 1u] |= 8u;
            uint32_t val = ((uint32_t)rd16_be(ec->img, t - ec->base) << 16) |
                           (uint32_t)rd16_be(ec->img, t + 2u - ec->base);
            fprintf(f, "%s%s=0x%08Xu;\n", ind, Rn, val);
        } else if (fast_blocks && t >= 0x06000000u && t < 0x06100000u) {
            fprintf(f, "%s%s=aot_r32_wh_const(_wh,0x%Xu);\n", ind, Rn, t & 0xFFFFCu);
        } else if (fast_blocks && t >= 0x00200000u && t < 0x00300000u) {
            fprintf(f, "%s%s=aot_r32_wh_const(s->wram_l,0x%Xu);\n", ind, Rn, t & 0xFFFFCu);
        } else {
            fprintf(f, "%s%s=%s%s|0x%08Xu);\n", ind, Rn, r32, phx, t);
        }
        break;
    }
    case SH2_OP_MOVA:
        fprintf(f, "%s%s=", ind, R0);
        emit_pc_expr(f, in->target, ec->c_lo, fast_blocks, loc);
        fprintf(f, ";\n");
        break;

    case SH2_OP_MOVB_LD: fprintf(f, "%s%s=(uint32_t)(int8_t)%s%s);\n", ind, Rn, r8, Rm); break;
    case SH2_OP_MOVW_LD: fprintf(f, "%s%s=(uint32_t)(int16_t)%s%s);\n", ind, Rn, r16, Rm); break;
    case SH2_OP_MOVL_LD: fprintf(f, "%s%s=%s%s);\n", ind, Rn, r32, Rm); break;

    case SH2_OP_MOVB_ST: fprintf(f, "%s%s%s,(uint8_t)%s%s);\n", ind, w8, Rn, Rm, tg); is_store = 1; break;
    case SH2_OP_MOVW_ST: fprintf(f, "%s%s%s,(uint16_t)%s%s);\n", ind, w16, Rn, Rm, tg); is_store = 1; break;
    case SH2_OP_MOVL_ST: fprintf(f, "%s%s%s,%s%s);\n", ind, w32, Rn, Rm, tg); is_store = 1; break;

    case SH2_OP_MOVB_LDP:
        if (n != m) fprintf(f, "%s{uint32_t _v=(uint32_t)(int8_t)%s%s);%s+=1u;%s=_v;}\n", ind, r8, Rm, Rm, Rn);
        else        fprintf(f, "%s%s=(uint32_t)(int8_t)%s%s);\n", ind, Rn, r8, Rm);
        break;
    case SH2_OP_MOVW_LDP:
        if (n != m) fprintf(f, "%s{uint32_t _v=(uint32_t)(int16_t)%s%s);%s+=2u;%s=_v;}\n", ind, r16, Rm, Rm, Rn);
        else        fprintf(f, "%s%s=(uint32_t)(int16_t)%s%s);\n", ind, Rn, r16, Rm);
        break;
    case SH2_OP_MOVL_LDP:
        if (n != m) fprintf(f, "%s{uint32_t _v=%s%s);%s+=4u;%s=_v;}\n", ind, r32, Rm, Rm, Rn);
        else        fprintf(f, "%s%s=%s%s);\n", ind, Rn, r32, Rm);
        break;

    case SH2_OP_MOVB_STP: fprintf(f, "%s{uint32_t _a=%s-1u;%s_a,(uint8_t)%s%s);%s=_a;}\n", ind, Rn, w8, Rm, tg, Rn); is_store = 1; break;
    case SH2_OP_MOVW_STP: fprintf(f, "%s{uint32_t _a=%s-2u;%s_a,(uint16_t)%s%s);%s=_a;}\n", ind, Rn, w16, Rm, tg, Rn); is_store = 1; break;
    case SH2_OP_MOVL_STP: fprintf(f, "%s{uint32_t _a=%s-4u;%s_a,%s%s);%s=_a;}\n", ind, Rn, w32, Rm, tg, Rn); is_store = 1; break;

    case SH2_OP_MOVB_LD0: fprintf(f, "%s%s=(uint32_t)(int8_t)%s%s+%s);\n", ind, Rn, r8, R0, Rm); break;
    case SH2_OP_MOVW_LD0: fprintf(f, "%s%s=(uint32_t)(int16_t)%s%s+%s);\n", ind, Rn, r16, R0, Rm); break;
    case SH2_OP_MOVL_LD0: fprintf(f, "%s%s=%s%s+%s);\n", ind, Rn, r32, R0, Rm); break;

    case SH2_OP_MOVB_ST0: fprintf(f, "%s%s%s+%s,(uint8_t)%s%s);\n", ind, w8, R0, Rn, Rm, tg); is_store = 1; break;
    case SH2_OP_MOVW_ST0: fprintf(f, "%s%s%s+%s,(uint16_t)%s%s);\n", ind, w16, R0, Rn, Rm, tg); is_store = 1; break;
    case SH2_OP_MOVL_ST0: fprintf(f, "%s%s%s+%s,%s%s);\n", ind, w32, R0, Rn, Rm, tg); is_store = 1; break;

    case SH2_OP_MOVB_LDD: fprintf(f, "%s%s=(uint32_t)(int8_t)%s%s+0x%Xu);\n", ind, R0, r8, Rm, (uint32_t)in->disp); break;
    case SH2_OP_MOVW_LDD: fprintf(f, "%s%s=(uint32_t)(int16_t)%s%s+0x%Xu);\n", ind, R0, r16, Rm, (uint32_t)in->disp); break;
    case SH2_OP_MOVL_LDD: fprintf(f, "%s%s=%s%s+0x%Xu);\n", ind, Rn, r32, Rm, (uint32_t)in->disp); break;

    case SH2_OP_MOVB_STD: fprintf(f, "%s%s%s+0x%Xu,(uint8_t)%s%s);\n", ind, w8, Rm, (uint32_t)in->disp, R0, tg); is_store = 1; break;
    case SH2_OP_MOVW_STD: fprintf(f, "%s%s%s+0x%Xu,(uint16_t)%s%s);\n", ind, w16, Rm, (uint32_t)in->disp, R0, tg); is_store = 1; break;
    case SH2_OP_MOVL_STD: fprintf(f, "%s%s%s+0x%Xu,%s%s);\n", ind, w32, Rn, (uint32_t)in->disp, Rm, tg); is_store = 1; break;

    case SH2_OP_MOVB_LDG: fprintf(f, "%s%s=(uint32_t)(int8_t)%s%s+0x%Xu);\n", ind, R0, r8, GBR, (uint32_t)in->disp); break;
    case SH2_OP_MOVW_LDG: fprintf(f, "%s%s=(uint32_t)(int16_t)%s%s+0x%Xu);\n", ind, R0, r16, GBR, (uint32_t)in->disp); break;
    case SH2_OP_MOVL_LDG: fprintf(f, "%s%s=%s%s+0x%Xu);\n", ind, R0, r32, GBR, (uint32_t)in->disp); break;

    case SH2_OP_MOVB_STG: fprintf(f, "%s%s%s+0x%Xu,(uint8_t)%s%s);\n", ind, w8, GBR, (uint32_t)in->disp, R0, tg); is_store = 1; break;
    case SH2_OP_MOVW_STG: fprintf(f, "%s%s%s+0x%Xu,(uint16_t)%s%s);\n", ind, w16, GBR, (uint32_t)in->disp, R0, tg); is_store = 1; break;
    case SH2_OP_MOVL_STG: fprintf(f, "%s%s%s+0x%Xu,%s%s);\n", ind, w32, GBR, (uint32_t)in->disp, R0, tg); is_store = 1; break;

    case SH2_OP_MOVT:  if (loc_t) fprintf(f, "%s%s=_srt;\n", ind, Rn); else fprintf(f, "%s%s=(c->sr&SR_T)?1u:0u;\n", ind, Rn); break;
    case SH2_OP_SWAPB: fprintf(f, "%s%s=(%s&0xFFFF0000u)|((%s&0xFFu)<<8)|((%s>>8)&0xFFu);\n", ind, Rn, Rm, Rm, Rm); break;
    case SH2_OP_SWAPW: fprintf(f, "%s%s=(%s>>16)|(%s<<16);\n", ind, Rn, Rm, Rm); break;
    case SH2_OP_XTRCT: fprintf(f, "%s%s=(%s<<16)|(%s>>16);\n", ind, Rn, Rm, Rn); break;

    case SH2_OP_ADD:   fprintf(f, "%s%s+=%s;\n", ind, Rn, Rm); break;
    case SH2_OP_ADD_I: fprintf(f, "%s%s+=0x%08Xu;\n", ind, Rn, (uint32_t)in->imm); break;
    case SH2_OP_ADDC:  if (loc_t) fprintf(f, "%saot_addc_loc(&%s,%s,&_srt);\n", ind, Rn, Rm); else fprintf(f, "%saot_addc(c,%u,%u);\n", ind, n, m); break;
    case SH2_OP_ADDV:  if (loc_t) fprintf(f, "%saot_addv_loc(&%s,%s,&_srt);\n", ind, Rn, Rm); else fprintf(f, "%saot_addv(c,%u,%u);\n", ind, n, m); break;
    case SH2_OP_SUB:   fprintf(f, "%s%s-=%s;\n", ind, Rn, Rm); break;
    case SH2_OP_SUBC:  if (loc_t) fprintf(f, "%saot_subc_loc(&%s,%s,&_srt);\n", ind, Rn, Rm); else fprintf(f, "%saot_subc(c,%u,%u);\n", ind, n, m); break;
    case SH2_OP_SUBV:  if (loc_t) fprintf(f, "%saot_subv_loc(&%s,%s,&_srt);\n", ind, Rn, Rm); else fprintf(f, "%saot_subv(c,%u,%u);\n", ind, n, m); break;
    case SH2_OP_NEG:   fprintf(f, "%s%s=0u-%s;\n", ind, Rn, Rm); break;
    case SH2_OP_NEGC:  if (loc_t) fprintf(f, "%saot_negc_loc(&%s,%s,&_srt);\n", ind, Rn, Rm); else fprintf(f, "%saot_negc(c,%u,%u);\n", ind, n, m); break;

    case SH2_OP_CMPEQ_I: if (loc_t) fprintf(f, "%s_srt=(uint32_t)((int32_t)%s==%d);\n", ind, R0, in->imm); else fprintf(f, "%saot_set_t(c,(int32_t)%s==%d);\n", ind, R0, in->imm); break;
    case SH2_OP_CMPEQ:   if (loc_t) fprintf(f, "%s_srt=(uint32_t)(%s==%s);\n", ind, Rn, Rm); else fprintf(f, "%saot_set_t(c,%s==%s);\n", ind, Rn, Rm); break;
    case SH2_OP_CMPHS:   if (loc_t) fprintf(f, "%s_srt=(uint32_t)(%s>=%s);\n", ind, Rn, Rm); else fprintf(f, "%saot_set_t(c,%s>=%s);\n", ind, Rn, Rm); break;
    case SH2_OP_CMPGE:   if (loc_t) fprintf(f, "%s_srt=(uint32_t)((int32_t)%s>=(int32_t)%s);\n", ind, Rn, Rm); else fprintf(f, "%saot_set_t(c,(int32_t)%s>=(int32_t)%s);\n", ind, Rn, Rm); break;
    case SH2_OP_CMPHI:   if (loc_t) fprintf(f, "%s_srt=(uint32_t)(%s>%s);\n", ind, Rn, Rm); else fprintf(f, "%saot_set_t(c,%s>%s);\n", ind, Rn, Rm); break;
    case SH2_OP_CMPGT:   if (loc_t) fprintf(f, "%s_srt=(uint32_t)((int32_t)%s>(int32_t)%s);\n", ind, Rn, Rm); else fprintf(f, "%saot_set_t(c,(int32_t)%s>(int32_t)%s);\n", ind, Rn, Rm); break;
    case SH2_OP_CMPPZ:   if (loc_t) fprintf(f, "%s_srt=(uint32_t)((int32_t)%s>=0);\n", ind, Rn); else fprintf(f, "%saot_set_t(c,(int32_t)%s>=0);\n", ind, Rn); break;
    case SH2_OP_CMPPL:   if (loc_t) fprintf(f, "%s_srt=(uint32_t)((int32_t)%s>0);\n", ind, Rn); else fprintf(f, "%saot_set_t(c,(int32_t)%s>0);\n", ind, Rn); break;
    case SH2_OP_CMPSTR:
        if (loc_t) fprintf(f, "%s{uint32_t _t=%s^%s;_srt=(uint32_t)(!(_t&0xFF000000u)||!(_t&0x00FF0000u)||!(_t&0x0000FF00u)||!(_t&0x000000FFu));}\n", ind, Rn, Rm);
        else       fprintf(f, "%s{uint32_t _t=%s^%s;aot_set_t(c,!(_t&0xFF000000u)||!(_t&0x00FF0000u)||!(_t&0x0000FF00u)||!(_t&0x000000FFu));}\n", ind, Rn, Rm);
        break;

    case SH2_OP_DIV0U: fprintf(f, "%sc->sr&=~(SR_M|SR_Q|SR_T);\n", ind); break;
    case SH2_OP_DIV0S: fprintf(f, "%saot_div0s(c,%u,%u);\n", ind, n, m); break;
    case SH2_OP_DIV1:  fprintf(f, "%saot_div1(c,%u,%u);\n", ind, n, m); break;

    case SH2_OP_DMULS: fprintf(f, "%s{int64_t _r=(int64_t)(int32_t)%s*(int64_t)(int32_t)%s;%s=(uint32_t)((uint64_t)_r>>32);%s=(uint32_t)_r;}\n", ind, Rn, Rm, MACH, MACL); break;
    case SH2_OP_DMULU: fprintf(f, "%s{uint64_t _r=(uint64_t)%s*(uint64_t)%s;%s=(uint32_t)(_r>>32);%s=(uint32_t)_r;}\n", ind, Rn, Rm, MACH, MACL); break;
    case SH2_OP_MULL:  fprintf(f, "%s%s=%s*%s;\n", ind, MACL, Rn, Rm); break;
    case SH2_OP_MULSW: fprintf(f, "%s%s=(uint32_t)((int32_t)(int16_t)%s*(int32_t)(int16_t)%s);\n", ind, MACL, Rn, Rm); break;
    case SH2_OP_MULUW: fprintf(f, "%s%s=(uint32_t)((uint32_t)(uint16_t)%s*(uint32_t)(uint16_t)%s);\n", ind, MACL, Rn, Rm); break;
    case SH2_OP_MACL:  fprintf(f, "%saot_macl(c,s,%u,%u);\n", ind, n, m); break;
    case SH2_OP_MACW:  fprintf(f, "%saot_macw(c,s,%u,%u);\n", ind, n, m); break;

    case SH2_OP_DT:
        if (loc_t) fprintf(f, "%s%s-=1u;_srt=(uint32_t)(%s==0u);\n", ind, Rn, Rn);
        else       fprintf(f, "%s%s-=1u;aot_set_t(c,%s==0u);\n", ind, Rn, Rn);
        break;

    case SH2_OP_EXTSB: fprintf(f, "%s%s=(uint32_t)(int8_t)%s;\n", ind, Rn, Rm); break;
    case SH2_OP_EXTSW: fprintf(f, "%s%s=(uint32_t)(int16_t)%s;\n", ind, Rn, Rm); break;
    case SH2_OP_EXTUB: fprintf(f, "%s%s=%s&0xFFu;\n", ind, Rn, Rm); break;
    case SH2_OP_EXTUW: fprintf(f, "%s%s=%s&0xFFFFu;\n", ind, Rn, Rm); break;

    case SH2_OP_AND:   fprintf(f, "%s%s&=%s;\n", ind, Rn, Rm); break;
    case SH2_OP_AND_I: fprintf(f, "%s%s&=0x%Xu;\n", ind, R0, (uint32_t)in->imm); break;
    case SH2_OP_OR:    fprintf(f, "%s%s|=%s;\n", ind, Rn, Rm); break;
    case SH2_OP_OR_I:  fprintf(f, "%s%s|=0x%Xu;\n", ind, R0, (uint32_t)in->imm); break;
    case SH2_OP_XOR:   fprintf(f, "%s%s^=%s;\n", ind, Rn, Rm); break;
    case SH2_OP_XOR_I: fprintf(f, "%s%s^=0x%Xu;\n", ind, R0, (uint32_t)in->imm); break;
    case SH2_OP_NOT:   fprintf(f, "%s%s=~%s;\n", ind, Rn, Rm); break;
    case SH2_OP_TST:
        if (loc_t) fprintf(f, "%s_srt=(uint32_t)((%s&%s)==0u);\n", ind, Rn, Rm);
        else       fprintf(f, "%saot_set_t(c,(%s&%s)==0u);\n", ind, Rn, Rm);
        break;
    case SH2_OP_TST_I:
        if (loc_t) fprintf(f, "%s_srt=(uint32_t)((%s&0x%Xu)==0u);\n", ind, R0, (uint32_t)in->imm);
        else       fprintf(f, "%saot_set_t(c,(%s&0x%Xu)==0u);\n", ind, R0, (uint32_t)in->imm);
        break;

    case SH2_OP_ANDB_G: fprintf(f, "%s{uint32_t _a=%s+%s;%s_a,(uint8_t)(%s_a)&0x%Xu)%s);}\n", ind, GBR, R0, w8, r8, (uint32_t)in->imm, tg); is_store = 1; break;
    case SH2_OP_ORB_G:  fprintf(f, "%s{uint32_t _a=%s+%s;%s_a,(uint8_t)(%s_a)|0x%Xu)%s);}\n", ind, GBR, R0, w8, r8, (uint32_t)in->imm, tg); is_store = 1; break;
    case SH2_OP_XORB_G: fprintf(f, "%s{uint32_t _a=%s+%s;%s_a,(uint8_t)(%s_a)^0x%Xu)%s);}\n", ind, GBR, R0, w8, r8, (uint32_t)in->imm, tg); is_store = 1; break;
    case SH2_OP_TSTB_G:
        if (loc_t) fprintf(f, "%s_srt=(uint32_t)((%s%s+%s)&0x%Xu)==0u);\n", ind, r8, GBR, R0, (uint32_t)in->imm);
        else       fprintf(f, "%saot_set_t(c,(%s%s+%s)&0x%Xu)==0u);\n", ind, r8, GBR, R0, (uint32_t)in->imm);
        break;
    case SH2_OP_TAS:
        if (loc_t) fprintf(f, "%s_mm=aot_tas_wh_rem(s,_wh,_st,%s,&_srt);\n", ind, Rn);
        else       fprintf(f, "%s%s(c,s,%u%s);\n", ind, tas, n, tg);
        is_store = 1;
        break;

    case SH2_OP_SHLL:
        if (loc_t) fprintf(f, "%s_srt=%s>>31;%s<<=1;\n", ind, Rn, Rn);
        else       fprintf(f, "%saot_set_t(c,(%s&0x80000000u)!=0u);%s<<=1;\n", ind, Rn, Rn);
        break;
    case SH2_OP_SHLR:
        if (loc_t) fprintf(f, "%s_srt=%s&1u;%s>>=1;\n", ind, Rn, Rn);
        else       fprintf(f, "%saot_set_t(c,(%s&1u)!=0u);%s>>=1;\n", ind, Rn, Rn);
        break;
    case SH2_OP_SHAL:
        if (loc_t) fprintf(f, "%s_srt=%s>>31;%s<<=1;\n", ind, Rn, Rn);
        else       fprintf(f, "%saot_set_t(c,(%s&0x80000000u)!=0u);%s<<=1;\n", ind, Rn, Rn);
        break;
    case SH2_OP_SHAR:
        if (loc_t) fprintf(f, "%s_srt=%s&1u;%s=(uint32_t)((int32_t)%s>>1);\n", ind, Rn, Rn, Rn);
        else       fprintf(f, "%saot_set_t(c,(%s&1u)!=0u);%s=(uint32_t)((int32_t)%s>>1);\n", ind, Rn, Rn, Rn);
        break;
    case SH2_OP_SHLL2:  fprintf(f, "%s%s<<=2;\n", ind, Rn); break;
    case SH2_OP_SHLR2:  fprintf(f, "%s%s>>=2;\n", ind, Rn); break;
    case SH2_OP_SHLL8:  fprintf(f, "%s%s<<=8;\n", ind, Rn); break;
    case SH2_OP_SHLR8:  fprintf(f, "%s%s>>=8;\n", ind, Rn); break;
    case SH2_OP_SHLL16: fprintf(f, "%s%s<<=16;\n", ind, Rn); break;
    case SH2_OP_SHLR16: fprintf(f, "%s%s>>=16;\n", ind, Rn); break;
    case SH2_OP_ROTL:
        if (loc_t) fprintf(f, "%s{_srt=%s>>31;%s=(%s<<1)|_srt;}\n", ind, Rn, Rn, Rn);
        else       fprintf(f, "%s{uint32_t _t=(%s>>31)&1u;aot_set_t(c,_t!=0u);%s=(%s<<1)|_t;}\n", ind, Rn, Rn, Rn);
        break;
    case SH2_OP_ROTR:
        if (loc_t) fprintf(f, "%s{_srt=%s&1u;%s=(%s>>1)|(_srt<<31);}\n", ind, Rn, Rn, Rn);
        else       fprintf(f, "%s{uint32_t _t=%s&1u;aot_set_t(c,_t!=0u);%s=(%s>>1)|(_t<<31);}\n", ind, Rn, Rn, Rn);
        break;
    case SH2_OP_ROTCL:
        if (loc_t) fprintf(f, "%s{uint32_t _ot=_srt;_srt=%s>>31;%s=(%s<<1)|_ot;}\n", ind, Rn, Rn, Rn);
        else       fprintf(f, "%s{uint32_t _ot=(c->sr&SR_T)?1u:0u;aot_set_t(c,(%s&0x80000000u)!=0u);%s=(%s<<1)|_ot;}\n", ind, Rn, Rn, Rn);
        break;
    case SH2_OP_ROTCR:
        if (loc_t) fprintf(f, "%s{uint32_t _ot=_srt;_srt=%s&1u;%s=(%s>>1)|(_ot<<31);}\n", ind, Rn, Rn, Rn);
        else       fprintf(f, "%s{uint32_t _ot=(c->sr&SR_T)?1u:0u;aot_set_t(c,(%s&1u)!=0u);%s=(%s>>1)|(_ot<<31);}\n", ind, Rn, Rn, Rn);
        break;

    case SH2_OP_NOP:    fprintf(f, "%s/* nop */\n", ind); break;
    case SH2_OP_CLRT:   if (loc_t) fprintf(f, "%s_srt=0u;\n", ind); else fprintf(f, "%sc->sr&=~SR_T;\n", ind); break;
    case SH2_OP_SETT:   if (loc_t) fprintf(f, "%s_srt=1u;\n", ind); else fprintf(f, "%sc->sr|=SR_T;\n", ind); break;
    case SH2_OP_CLRMAC: fprintf(f, "%s%s=%s=0u;\n", ind, MACH, MACL); break;

    case SH2_OP_STC_SR:   fprintf(f, "%s%s=c->sr&SR_MASK;\n", ind, Rn); break;
    case SH2_OP_STC_GBR:  fprintf(f, "%s%s=%s;\n", ind, Rn, GBR); break;
    case SH2_OP_STC_VBR:  fprintf(f, "%s%s=c->vbr;\n", ind, Rn); break;
    case SH2_OP_STS_MACH: fprintf(f, "%s%s=%s;\n", ind, Rn, MACH); break;
    case SH2_OP_STS_MACL: fprintf(f, "%s%s=%s;\n", ind, Rn, MACL); break;
    case SH2_OP_STS_PR:   fprintf(f, "%s%s=%s;\n", ind, Rn, PR); break;

    case SH2_OP_LDC_GBR:  fprintf(f, "%s%s=%s;\n", ind, GBR, Rn); break;
    case SH2_OP_LDC_VBR:  fprintf(f, "%sc->vbr=%s;\n", ind, Rn); break;
    case SH2_OP_LDS_MACH: fprintf(f, "%s%s=%s;\n", ind, MACH, Rn); break;
    case SH2_OP_LDS_MACL: fprintf(f, "%s%s=%s;\n", ind, MACL, Rn); break;
    case SH2_OP_LDS_PR:   fprintf(f, "%s%s=%s;\n", ind, PR, Rn); break;

    case SH2_OP_STCL_SR:   fprintf(f, "%s%s-=4u;%s%s,c->sr&SR_MASK%s);\n", ind, Rn, w32, Rn, tg); is_store = 1; break;
    case SH2_OP_STCL_GBR:  fprintf(f, "%s%s-=4u;%s%s,%s%s);\n", ind, Rn, w32, Rn, GBR, tg); is_store = 1; break;
    case SH2_OP_STCL_VBR:  fprintf(f, "%s%s-=4u;%s%s,c->vbr%s);\n", ind, Rn, w32, Rn, tg); is_store = 1; break;
    case SH2_OP_STSL_MACH: fprintf(f, "%s%s-=4u;%s%s,%s%s);\n", ind, Rn, w32, Rn, MACH, tg); is_store = 1; break;
    case SH2_OP_STSL_MACL: fprintf(f, "%s%s-=4u;%s%s,%s%s);\n", ind, Rn, w32, Rn, MACL, tg); is_store = 1; break;
    case SH2_OP_STSL_PR:   fprintf(f, "%s%s-=4u;%s%s,%s%s);\n", ind, Rn, w32, Rn, PR, tg); is_store = 1; break;

    case SH2_OP_LDCL_GBR:  fprintf(f, "%s%s=%s%s);%s+=4u;\n", ind, GBR, r32, Rn, Rn); break;
    case SH2_OP_LDCL_VBR:  fprintf(f, "%sc->vbr=%s%s);%s+=4u;\n", ind, r32, Rn, Rn); break;
    case SH2_OP_LDSL_MACH: fprintf(f, "%s%s=%s%s);%s+=4u;\n", ind, MACH, r32, Rn, Rn); break;
    case SH2_OP_LDSL_MACL: fprintf(f, "%s%s=%s%s);%s+=4u;\n", ind, MACL, r32, Rn, Rn); break;
    case SH2_OP_LDSL_PR:   fprintf(f, "%s%s=%s%s);%s+=4u;\n", ind, PR, r32, Rn, Rn); break;

    default:
        break;
    }
    return is_store;
}

/* ---- Pure spin-wait & counted delay-loop analyzer (fast_blocks mode) --- */
typedef struct {
    int      kind;          /* 0 = none, 1 = pure read-only spin, 2 = DT/BF counted */
    uint32_t loop_cyc;
    uint32_t loop_ins;
    int      has_null_jsr;
    uint32_t null_jsr_pc;
    unsigned dt_reg;
    int      npoll;
    char     poll_expr[3][40];
} spin_loop_info;

static void analyze_spin_loop(const uint8_t *img, uint32_t base, uint32_t size,
                              const uint8_t *code_flags, uint32_t tgt, uint32_t br_pc,
                              const sh2_insn *br_in, const sh2_insn *br_slot,
                              const emit_ctx *ec, spin_loop_info *out)
{
    const char *gv = ec ? reg_gbr(ec) : "c->gbr";
    #define SP_RN(k_) (ec ? rn(ec, (k_)) : g_rn_c[(k_) & 15u])
    memset(out, 0, sizeof(*out));
    if (tgt > br_pc || (br_pc - tgt) > 24u) return;

    /* Special case: 2-instruction counted delay loop `DT Rn; BF tgt` */
    if (br_in->op == SH2_OP_BF && br_pc == tgt + 2u) {
        sh2_insn prev;
        if (sh2_decode(rd16_be(img, tgt - base), tgt, &prev) && prev.op == SH2_OP_DT) {
            out->kind = 2;
            out->dt_reg = prev.n;
            out->loop_cyc = 4u;
            out->loop_ins = 2u;
            return;
        }
    }

    uint16_t reg_written = 0;
    uint16_t reg_addr_used = 0;
    uint32_t cyc = 0, ins = 0;
    int npoll = 0;
    int has_jsr = 0;
    int saw_mem_read = 0;

    uint32_t cur = tgt;
    while (cur < br_pc) {
        if (!(code_flags[(cur - base) >> 1] & 1u)) return;
        sh2_insn in;
        if (!sh2_decode(rd16_be(img, cur - base), cur, &in)) return;
        if (in.op == SH2_OP_JSR) {
            /* Allow at most one `JSR @Rn; NOP` (folded only when target is `rts; nop`). */
            if (has_jsr || cur + 4u > br_pc) return;
            sh2_insn sl;
            if (!sh2_decode(rd16_be(img, cur + 2u - base), cur + 2u, &sl) || sl.op != SH2_OP_NOP)
                return;
            has_jsr = 1;
            out->null_jsr_pc = cur;
            cyc += 4u;
            ins += 4u;
            cur += 4u;
            continue;
        }
        if (!is_inline_safe_nonbranch(&in)) return;
        switch (in.op) {
        case SH2_OP_MOVB_LD: case SH2_OP_MOVW_LD: case SH2_OP_MOVL_LD:
            reg_written |= (uint16_t)(1u << in.n);
            reg_addr_used |= (uint16_t)(1u << in.m);
            if (npoll >= 3) return;
            snprintf(out->poll_expr[npoll++], 40, "%s", SP_RN(in.m));
            saw_mem_read = 1;
            break;
        case SH2_OP_MOVB_LDD: case SH2_OP_MOVW_LDD:
            reg_written |= (uint16_t)(1u << 0);
            reg_addr_used |= (uint16_t)(1u << in.m);
            if (npoll >= 3) return;
            snprintf(out->poll_expr[npoll++], 40, "%s+0x%Xu", SP_RN(in.m), (uint32_t)in.disp);
            saw_mem_read = 1;
            break;
        case SH2_OP_MOVL_LDD:
            reg_written |= (uint16_t)(1u << in.n);
            reg_addr_used |= (uint16_t)(1u << in.m);
            if (npoll >= 3) return;
            snprintf(out->poll_expr[npoll++], 40, "%s+0x%Xu", SP_RN(in.m), (uint32_t)in.disp);
            saw_mem_read = 1;
            break;
        case SH2_OP_MOVB_LDG: case SH2_OP_MOVW_LDG: case SH2_OP_MOVL_LDG:
            reg_written |= (uint16_t)(1u << 0);
            if (npoll >= 3) return;
            snprintf(out->poll_expr[npoll++], 40, "%s+0x%Xu", gv, (uint32_t)in.disp);
            saw_mem_read = 1;
            break;
        case SH2_OP_TSTB_G:
            reg_addr_used |= (uint16_t)(1u << 0);
            if (npoll >= 3) return;
            snprintf(out->poll_expr[npoll++], 40, "%s+%s", gv, SP_RN(0));
            saw_mem_read = 1;
            break;
        case SH2_OP_MOVB_LD0: case SH2_OP_MOVW_LD0: case SH2_OP_MOVL_LD0:
            reg_written |= (uint16_t)(1u << in.n);
            reg_addr_used |= (uint16_t)((1u << 0) | (1u << in.m));
            if (npoll >= 3) return;
            snprintf(out->poll_expr[npoll++], 40, "%s+%s", SP_RN(0), SP_RN(in.m));
            saw_mem_read = 1;
            break;
        case SH2_OP_MOVW_PC: case SH2_OP_MOVL_PC:
            reg_written |= (uint16_t)(1u << in.n);
            break;
        case SH2_OP_MOV_I:
            reg_written |= (uint16_t)(1u << in.n);
            break;
        case SH2_OP_MOV_RR: case SH2_OP_EXTSB: case SH2_OP_EXTSW:
        case SH2_OP_EXTUB: case SH2_OP_EXTUW: case SH2_OP_NOT:
            if (in.m == in.n && in.op == SH2_OP_NOT) return; /* toggles every iter */
            reg_written |= (uint16_t)(1u << in.n);
            break;
        case SH2_OP_AND_I: case SH2_OP_OR_I:
            reg_written |= (uint16_t)(1u << 0);
            break;
        case SH2_OP_AND: case SH2_OP_OR:
            reg_written |= (uint16_t)(1u << in.n);
            break;
        case SH2_OP_TST: case SH2_OP_TST_I:
        case SH2_OP_CMPEQ: case SH2_OP_CMPEQ_I:
        case SH2_OP_CMPHS: case SH2_OP_CMPGE:
        case SH2_OP_CMPHI: case SH2_OP_CMPGT:
        case SH2_OP_CMPPZ: case SH2_OP_CMPPL:
        case SH2_OP_NOP: case SH2_OP_CLRT: case SH2_OP_SETT:
            break;
        default:
            return; /* store, accumulator, shift, etc. — do not fold */
        }
        cyc += 1u;
        ins += 1u;
        cur += 2u;
    }

    if (br_slot) {
        /* Delay slot of BT/S or BF/S: only allow NOP or idempotent constant load */
        if (br_slot->op == SH2_OP_NOP) {
            /* ok */
        } else if (br_slot->op == SH2_OP_MOV_I) {
            reg_written |= (uint16_t)(1u << br_slot->n);
        } else {
            return;
        }
        cyc += 2u;
        ins += 2u;
    } else {
        cyc += 3u;
        ins += 1u;
    }

    if (!saw_mem_read) return;
    if ((reg_written & reg_addr_used) != 0u) return;

    out->kind = 1;
    out->loop_cyc = cyc;
    out->loop_ins = ins;
    out->has_null_jsr = has_jsr;
    out->npoll = npoll;
    #undef SP_RN
}

static int emit_one_module(const char *prefix, const gc_module *mod,
                           const uint8_t *img, uint32_t size,
                           const char *out_dir, FILE *manifest)
{
    uint32_t base = mod->load_addr & 0x07FFFFFFu;
    uint32_t nwords = size >> 1;
    uint32_t chunk_first = base >> 8;
    uint32_t chunk_last  = (base + size - 1u) >> 8;
    uint32_t num_chunks  = chunk_last - chunk_first + 1u;

    uint8_t *code_flags = (uint8_t *)calloc(nwords, 1u);
    uint8_t *chunk_has_fn = (uint8_t *)calloc(num_chunks, 1u);
    if (!code_flags || !chunk_has_fn) {
        free(code_flags); free(chunk_has_fn);
        return 1;
    }

    discover_code(img, base, size, mod, code_flags);

    char pfx_id[64], mod_id[64];
    sanitize_ident(prefix, pfx_id, sizeof(pfx_id));
    sanitize_ident(mod->name, mod_id, sizeof(mod_id));

    uint32_t nshards = (num_chunks > 256u) ? 16u : (num_chunks > 64u) ? 4u : 1u;
    FILE *shards[AOT_MAX_SHARDS] = {0};
    char shard_paths[AOT_MAX_SHARDS][512];
    for (uint32_t sh = 0; sh < nshards; sh++) {
        snprintf(shard_paths[sh], sizeof(shard_paths[sh]),
                 "%s/%s_%s_%02u.c", out_dir, pfx_id, mod_id, (unsigned)sh);
        shards[sh] = fopen(shard_paths[sh], "wb");
        if (!shards[sh]) {
            fprintf(stderr, "error: cannot create %s\n", shard_paths[sh]);
            for (uint32_t k = 0; k < sh; k++) fclose(shards[k]);
            free(code_flags); free(chunk_has_fn);
            return 1;
        }
        fprintf(shards[sh],
                "/* Generated AOT SH-2 shard %02u for %s:%s — DO NOT COMMIT */\n"
                "#include \"sh2_aot.h\"\n"
                "#define R c->r\n\n",
                (unsigned)sh, pfx_id, mod_id);
        fprintf(manifest, "%s\n", shard_paths[sh]);
    }

    uint32_t total_chunks_emitted = 0;
    uint32_t total_insns_emitted = 0;
    int fast_blocks = getenv("SATURN_AOT_FAST_BLOCKS") != NULL;

    for (uint32_t ci = 0; ci < num_chunks; ci++) {
        uint32_t abs_chunk = chunk_first + ci;
        uint32_t c_lo = abs_chunk << 8;
        uint32_t c_hi = c_lo + 256u;
        uint32_t w_lo = (c_lo > base) ? c_lo : base;
        uint32_t w_hi = (c_hi < base + size) ? c_hi : (base + size);

        int any_entry = 0;
        for (uint32_t pc = w_lo; pc + 2u <= w_hi; pc += 2u) {
            if (code_flags[(pc - base) >> 1] & 1u) { any_entry = 1; break; }
        }
        if (!any_entry) continue;
        chunk_has_fn[ci] = 1;
        total_chunks_emitted++;

        FILE *f = shards[ci % nshards];
        /* Pre-scan chunk for spin-loop header PCs and spin-loop JSR sites
         * (fast_blocks mode) so we only emit `_spin` / `aot_is_rts_nop` where
         * a verified spin-wait loop actually needs them (saves ARM11 I-cache). */
        uint8_t spin_hdr[128];
        uint8_t spin_jsr[128];
        uint8_t bb_hdr[128];
        memset(spin_hdr, 0, sizeof(spin_hdr));
        memset(spin_jsr, 0, sizeof(spin_jsr));
        memset(bb_hdr, 0, sizeof(bb_hdr));
        if (fast_blocks) {
            int prev_was_code = 0;
            uint32_t k_val[16] = {0};
            uint16_t k_known = 0u;
            for (uint32_t pc = w_lo; pc + 2u <= w_hi; pc += 2u) {
                uint32_t wi = (pc - c_lo) >> 1;
                uint32_t idx = (pc - base) >> 1;
                if (!(code_flags[idx] & 1u)) { prev_was_code = 0; k_known = 0u; continue; }
                if (!prev_was_code || (code_flags[idx] & 2u)) { bb_hdr[wi] = 1; k_known = 0u; }
                prev_was_code = 1;
                sh2_insn bin;
                if (!sh2_decode(rd16_be(img, pc - base), pc, &bin)) {
                    bb_hdr[wi] = 1;
                    if (pc + 4u <= w_hi) bb_hdr[wi + 1u] = 1;
                    k_known = 0u;
                    continue;
                }
                if (!(bin.flags & SH2F_BRANCH)) {
                    if (!is_inline_safe_nonbranch(&bin)) {
                        if (pc + 4u <= w_hi) bb_hdr[wi + 1u] = 1;
                        k_known = 0u;
                    } else {
                        /* Track per-block constant addresses so MMIO stores
                         * (e.g. MINIT 0x21000000, FTCSR 0xFFFFFE11, SCU/VDP regs)
                         * expose their continuation PC in switch(_ent) after _erc=2! */
                        int st_base = -1;
                        switch (bin.op) {
                        case SH2_OP_MOV_I:
                            k_val[bin.n & 15u] = (uint32_t)bin.imm;
                            k_known |= (uint16_t)(1u << (bin.n & 15u));
                            break;
                        case SH2_OP_MOVW_PC: {
                            uint32_t t = bin.target & 0x07FFFFFFu;
                            if (t >= base && t + 2u <= base + size) {
                                k_val[bin.n & 15u] = (uint32_t)(int32_t)(int16_t)rd16_be(img, t - base);
                                k_known |= (uint16_t)(1u << (bin.n & 15u));
                            } else {
                                k_known &= (uint16_t)~(1u << (bin.n & 15u));
                            }
                            break;
                        }
                        case SH2_OP_MOVL_PC: {
                            uint32_t t = bin.target & 0x07FFFFFFu;
                            if (t >= base && t + 4u <= base + size) {
                                k_val[bin.n & 15u] = rd32_be(img, t - base);
                                k_known |= (uint16_t)(1u << (bin.n & 15u));
                            } else {
                                k_known &= (uint16_t)~(1u << (bin.n & 15u));
                            }
                            break;
                        }
                        case SH2_OP_MOV_RR:
                            if (k_known & (1u << (bin.m & 15u))) {
                                k_val[bin.n & 15u] = k_val[bin.m & 15u];
                                k_known |= (uint16_t)(1u << (bin.n & 15u));
                            } else {
                                k_known &= (uint16_t)~(1u << (bin.n & 15u));
                            }
                            break;
                        case SH2_OP_ADD_I:
                            if (k_known & (1u << (bin.n & 15u)))
                                k_val[bin.n & 15u] += (uint32_t)bin.imm;
                            break;
                        case SH2_OP_MOVB_ST: case SH2_OP_MOVW_ST: case SH2_OP_MOVL_ST:
                        case SH2_OP_MOVB_STP: case SH2_OP_MOVW_STP: case SH2_OP_MOVL_STP:
                        case SH2_OP_MOVL_STD: case SH2_OP_TAS:
                        case SH2_OP_STCL_GBR: case SH2_OP_STCL_VBR:
                        case SH2_OP_STSL_MACH: case SH2_OP_STSL_MACL: case SH2_OP_STSL_PR:
                            st_base = (int)(bin.n & 15u);
                            break;
                        case SH2_OP_MOVB_STD: case SH2_OP_MOVW_STD:
                            st_base = (int)(bin.m & 15u);
                            break;
                        default: {
                            comp_usage tmp_u;
                            memset(&tmp_u, 0, sizeof(tmp_u));
                            scan_op_regs(&bin, &tmp_u, 1u);
                            k_known &= (uint16_t)~tmp_u.wmask;
                            break;
                        }
                        }
                        if (st_base >= 0) {
                            if (k_known & (1u << (unsigned)st_base)) {
                                uint32_t a = k_val[st_base];
                                uint32_t top = a >> 29;
                                uint32_t b = a & 0x07FFFFFFu;
                                int is_plain_ram = (top < 2u) && (
                                    b >= 0x06000000u ||
                                    (b >= 0x00200000u && b < 0x00300000u) ||
                                    (b >= 0x05C00000u && b < 0x05C80000u) ||
                                    (b >= 0x05E00000u && b < 0x05F80000u));
                                if (!is_plain_ram && pc + 4u <= w_hi)
                                    bb_hdr[wi + 1u] = 1;
                            }
                            if (bin.op == SH2_OP_MOVB_STP || bin.op == SH2_OP_MOVW_STP ||
                                bin.op == SH2_OP_MOVL_STP || bin.op == SH2_OP_STCL_GBR ||
                                bin.op == SH2_OP_STCL_VBR || bin.op == SH2_OP_STSL_MACH ||
                                bin.op == SH2_OP_STSL_MACL || bin.op == SH2_OP_STSL_PR) {
                                k_known &= (uint16_t)~(1u << (bin.n & 15u));
                            }
                        }
                    }
                    continue;
                }
                k_known = 0u;
                /* Branch/call: mark target (if in chunk) and fallthrough/return PC. */
                if (bin.op == SH2_OP_BT || bin.op == SH2_OP_BF) {
                    uint32_t tgt = bin.target & 0x07FFFFFFu;
                    if (tgt >= w_lo && tgt + 2u <= w_hi && (code_flags[(tgt - base) >> 1] & 1u)) {
                        bb_hdr[(tgt - c_lo) >> 1] = 1;
                        if (tgt <= pc) {
                            spin_loop_info si;
                            analyze_spin_loop(img, base, size, code_flags, tgt, pc, &bin, NULL, NULL, &si);
                            if (si.kind == 1) {
                                spin_hdr[(tgt - c_lo) >> 1] = 1;
                                if (si.has_null_jsr && si.null_jsr_pc >= c_lo && si.null_jsr_pc < c_hi)
                                    spin_jsr[(si.null_jsr_pc - c_lo) >> 1] = 1;
                            }
                        }
                    }
                    if (pc + 4u <= w_hi) bb_hdr[wi + 1u] = 1;
                } else if (bin.flags & SH2F_DELAY) {
                    if (bin.op == SH2_OP_BTS || bin.op == SH2_OP_BFS || bin.op == SH2_OP_BRA) {
                        uint32_t tgt = bin.target & 0x07FFFFFFu;
                        if (tgt >= w_lo && tgt + 2u <= w_hi && (code_flags[(tgt - base) >> 1] & 1u)) {
                            bb_hdr[(tgt - c_lo) >> 1] = 1;
                            if ((bin.op == SH2_OP_BTS || bin.op == SH2_OP_BFS) && tgt <= pc &&
                                (pc & 0xFFu) != 0xFEu && pc + 4u <= w_hi) {
                                sh2_insn sl;
                                if (sh2_decode(rd16_be(img, pc + 2u - base), pc + 2u, &sl)) {
                                    spin_loop_info si;
                                    analyze_spin_loop(img, base, size, code_flags, tgt, pc, &bin, &sl, NULL, &si);
                                    if (si.kind == 1) {
                                        spin_hdr[(tgt - c_lo) >> 1] = 1;
                                        if (si.has_null_jsr && si.null_jsr_pc >= c_lo && si.null_jsr_pc < c_hi)
                                            spin_jsr[(si.null_jsr_pc - c_lo) >> 1] = 1;
                                    }
                                }
                            }
                        }
                    }
                    if (pc + 6u <= w_hi) bb_hdr[wi + 2u] = 1;
                    if (pc + 4u <= w_hi && (code_flags[idx + 1u] & 1u)) bb_hdr[wi + 1u] = 1;
                } else {
                    if (pc + 4u <= w_hi) bb_hdr[wi + 1u] = 1;
                }
            }
            for (uint32_t pc = w_lo; pc + 2u <= w_hi; pc += 2u) {
                uint32_t wi = (pc - c_lo) >> 1;
                if (bb_hdr[wi] && (code_flags[(pc - base) >> 1] & 1u))
                    code_flags[(pc - base) >> 1] |= 16u;
            }
        }

        if (fast_blocks) {
            /* Connected-component partitioning + selective per-component local
             * scalar register promotion (promotes loop regs and multi-insn regs,
             * leaving single-use cold regs in c->r[] to save ARM11 stack & I-cache). */
            uint8_t uf[128];
            uint8_t in_loop[128];
            memset(in_loop, 0, sizeof(in_loop));
            for (uint32_t i = 0; i < 128u; i++) uf[i] = (uint8_t)i;
            #define UF_FIND(x_, r_) do { uint8_t _x=(uint8_t)(x_); while(uf[_x]!=_x){ uf[_x]=uf[uf[_x]]; _x=uf[_x]; } (r_)=_x; } while(0)
            #define UF_UNION(a_, b_) do { uint8_t _ra,_rb; UF_FIND((a_),_ra); UF_FIND((b_),_rb); if(_ra!=_rb){ if(_ra<_rb) uf[_rb]=_ra; else uf[_ra]=_rb; } } while(0)
            for (uint32_t pc = w_lo; pc + 2u <= w_hi; pc += 2u) {
                uint32_t idx = (pc - base) >> 1;
                if (!(code_flags[idx] & 1u)) continue;
                uint32_t wi = (pc - c_lo) >> 1;
                sh2_insn bin;
                if (!sh2_decode(rd16_be(img, pc - base), pc, &bin)) continue;
                if (!(bin.flags & SH2F_BRANCH)) {
                    if (is_inline_safe_nonbranch(&bin) && pc + 4u <= w_hi && (code_flags[idx + 1u] & 1u))
                        UF_UNION(wi, wi + 1u);
                } else if (bin.op == SH2_OP_BT || bin.op == SH2_OP_BF) {
                    uint32_t tgt = bin.target & 0x07FFFFFFu;
                    if (tgt >= w_lo && tgt + 2u <= w_hi && (code_flags[(tgt - base) >> 1] & 1u)) {
                        uint32_t twi = (tgt - c_lo) >> 1;
                        UF_UNION(wi, twi);
                        if (tgt <= pc) {
                            for (uint32_t k = twi; k <= wi; k++) in_loop[k] = 1;
                        }
                    }
                    if (pc + 4u <= w_hi && (code_flags[idx + 1u] & 1u))
                        UF_UNION(wi, wi + 1u);
                } else if (bin.op == SH2_OP_BTS || bin.op == SH2_OP_BFS) {
                    if ((pc & 0xFFu) != 0xFEu && pc + 4u <= w_hi) {
                        sh2_insn sl;
                        if (sh2_decode(rd16_be(img, pc + 2u - base), pc + 2u, &sl) && is_valid_delay_slot(&sl)) {
                            uint32_t tgt = bin.target & 0x07FFFFFFu;
                            if (tgt >= w_lo && tgt + 2u <= w_hi && (code_flags[(tgt - base) >> 1] & 1u)) {
                                uint32_t twi = (tgt - c_lo) >> 1;
                                UF_UNION(wi, twi);
                                if (tgt <= pc) {
                                    uint32_t ek = (wi + 1u < 128u) ? (wi + 1u) : 127u;
                                    if (twi <= ek) for (uint32_t k = twi; k <= ek; k++) in_loop[k] = 1;
                                }
                            }
                            if (pc + 6u <= w_hi && (code_flags[idx + 2u] & 1u))
                                UF_UNION(wi, wi + 2u);
                        }
                    }
                } else if (bin.op == SH2_OP_BRA) {
                    if ((pc & 0xFFu) != 0xFEu && pc + 4u <= w_hi) {
                        sh2_insn sl;
                        if (sh2_decode(rd16_be(img, pc + 2u - base), pc + 2u, &sl) && is_valid_delay_slot(&sl)) {
                            uint32_t tgt = bin.target & 0x07FFFFFFu;
                            if (tgt >= w_lo && tgt + 2u <= w_hi && (code_flags[(tgt - base) >> 1] & 1u)) {
                                uint32_t twi = (tgt - c_lo) >> 1;
                                UF_UNION(wi, twi);
                                if (tgt <= pc) {
                                    uint32_t ek = (wi + 1u < 128u) ? (wi + 1u) : 127u;
                                    if (twi <= ek) for (uint32_t k = twi; k <= ek; k++) in_loop[k] = 1;
                                }
                            }
                        }
                    }
                } else if (bin.op == SH2_OP_JSR && spin_jsr[wi]) {
                    if ((pc & 0xFFu) != 0xFEu && pc + 6u <= w_hi && (code_flags[idx + 2u] & 1u))
                        UF_UNION(wi, wi + 2u);
                }
            }

            int8_t root_to_comp[128];
            int8_t comp_of[128];
            int comp_entries[128];
            uint8_t comp_first_wi[128];
            comp_usage cu[128];
            int ncomp = 0;
            memset(root_to_comp, -1, sizeof(root_to_comp));
            memset(comp_of, -1, sizeof(comp_of));
            memset(comp_entries, 0, sizeof(comp_entries));
            memset(cu, 0, sizeof(cu));

            for (uint32_t pc = w_lo; pc + 2u <= w_hi; pc += 2u) {
                uint32_t idx = (pc - base) >> 1;
                uint32_t wi  = (pc - c_lo) >> 1;
                if (!(code_flags[idx] & 1u) || !bb_hdr[wi]) continue;
                uint8_t r;
                UF_FIND(wi, r);
                if (root_to_comp[r] < 0) {
                    root_to_comp[r] = (int8_t)ncomp;
                    comp_first_wi[ncomp] = (uint8_t)wi;
                    ncomp++;
                }
                comp_entries[root_to_comp[r]]++;
            }
            for (uint32_t pc = w_lo; pc + 2u <= w_hi; pc += 2u) {
                uint32_t idx = (pc - base) >> 1;
                if (!(code_flags[idx] & 1u)) continue;
                uint32_t wi = (pc - c_lo) >> 1;
                uint8_t r;
                UF_FIND(wi, r);
                int cid = root_to_comp[r];
                comp_of[wi] = (int8_t)cid;
                if (cid < 0) continue;
                uint16_t w = in_loop[wi] ? 4u : 1u;
                if (in_loop[wi]) cu[cid].has_loop = 1;
                sh2_insn bin;
                if (!sh2_decode(rd16_be(img, pc - base), pc, &bin)) continue;
                if (!(bin.flags & SH2F_BRANCH)) {
                    if (is_inline_safe_nonbranch(&bin))
                        scan_op_regs(&bin, &cu[cid], w);
                } else if (bin.op == SH2_OP_BT || bin.op == SH2_OP_BF) {
                    scan_op_regs(&bin, &cu[cid], w);
                } else if (bin.op != SH2_OP_RTE && (pc & 0xFFu) != 0xFEu && pc + 4u <= w_hi) {
                    sh2_insn sl;
                    if (sh2_decode(rd16_be(img, pc + 2u - base), pc + 2u, &sl) && is_valid_delay_slot(&sl)) {
                        scan_op_regs(&bin, &cu[cid], w);
                        scan_op_regs(&sl, &cu[cid], w);
                    }
                }
            }
            #undef UF_FIND
            #undef UF_UNION

            /* For single-entry components, skip loading GPRs that are written
             * unconditionally before any read/store/branch on the entry path. */
            for (int cid = 0; cid < ncomp; cid++) {
                if (cu[cid].cant_promote || comp_entries[cid] != 1) continue;
                uint16_t rbw = 0u, defw = 0u;
                for (uint32_t wi = comp_first_wi[cid]; ; wi++) {
                    uint32_t pc = c_lo + wi * 2u;
                    if (pc + 2u > w_hi) break;
                    uint32_t idx = (pc - base) >> 1;
                    if (!(code_flags[idx] & 1u) || comp_of[wi] != cid) break;
                    sh2_insn bin;
                    if (!sh2_decode(rd16_be(img, pc - base), pc, &bin)) break;
                    if ((bin.flags & SH2F_BRANCH) || !is_inline_safe_nonbranch(&bin)) break;
                    comp_usage tmp;
                    memset(&tmp, 0, sizeof(tmp));
                    scan_op_regs(&bin, &tmp, 1u);
                    if (tmp.has_store) break;
                    rbw  |= (uint16_t)(tmp.rmask & ~defw);
                    defw |= (uint16_t)(tmp.wmask & ~rbw);
                }
                cu[cid].def_init = defw;
            }

            fprintf(f, "int aot_%s_%s_c%04X(sh2 * __restrict c, saturn * __restrict s, uint32_t _rem)\n{\n",
                    pfx_id, mod_id, (unsigned)ci);
            fprintf(f, "    uint8_t * __restrict _wh = s->wram_h;\n");
            fprintf(f, "    uint32_t _cyc = 0u, _ins = 0u, _spin = 0u, _epc = c->pc;\n");
            fprintf(f, "    uint32_t _ent = (c->pc & 0xFFu) >> 1;\n");
            fprintf(f, "    int _njsr = 0, _mm = 0, _erc = 0; (void)_rem; (void)_wh; (void)_spin; (void)_njsr; (void)_mm; (void)_ent;\n");
            if (ncomp > 1) {
                fprintf(f, "    switch (_ent) {\n");
                for (int cid = 0; cid < ncomp; cid++) {
                    int any = 0;
                    for (uint32_t pc = w_lo; pc + 2u <= w_hi; pc += 2u) {
                        uint32_t wi = (pc - c_lo) >> 1;
                        if ((code_flags[(pc - base) >> 1] & 1u) && bb_hdr[wi] && comp_of[wi] == cid) {
                            fprintf(f, "    case %uu:", (unsigned)wi);
                            any = 1;
                        }
                    }
                    if (any) fprintf(f, " goto C_%d;\n", cid);
                }
                fprintf(f, "    default: return 0;\n    }\n");
            }

            for (int cid = 0; cid < ncomp; cid++) {
                uint16_t promo_gpr = 0u;
                int promo_t = 0, promo_pr = 0, promo_gbr = 0, promo_macl = 0, promo_mach = 0;
                if (!cu[cid].cant_promote) {
                    uint16_t um = (uint16_t)(cu[cid].rmask | cu[cid].wmask);
                    for (unsigned k = 0; k < 16u; k++) {
                        if ((um & (1u << k)) && cu[cid].gpr_uses[k] >= 2u)
                            promo_gpr |= (uint16_t)(1u << k);
                    }
                    if ((cu[cid].use_t || cu[cid].wr_t) &&
                        (cu[cid].t_uses >= 2u || cu[cid].has_loop || (cu[cid].force_t && promo_gpr != 0u)))
                        promo_t = 1;
                    if ((cu[cid].use_pr || cu[cid].wr_pr) && cu[cid].pr_uses >= 2u)
                        promo_pr = 1;
                    if ((cu[cid].use_gbr || cu[cid].wr_gbr) && cu[cid].gbr_uses >= 2u)
                        promo_gbr = 1;
                    if ((cu[cid].use_macl || cu[cid].wr_macl) && cu[cid].macl_uses >= 2u)
                        promo_macl = 1;
                    if ((cu[cid].use_mach || cu[cid].wr_mach) && cu[cid].mach_uses >= 2u)
                        promo_mach = 1;
                }
                int loc = (promo_gpr != 0u || promo_t || promo_pr || promo_gbr || promo_macl || promo_mach);
                char ex_lbl[24];
                snprintf(ex_lbl, sizeof(ex_lbl), "L_ex_%d", cid);
                emit_ctx ec = { 1, loc, promo_gpr, promo_t, promo_pr, promo_gbr, promo_macl, promo_mach,
                                ex_lbl, img, base, size, c_lo, c_hi, code_flags };

                if (ncomp > 1) fprintf(f, "C_%d:\n", cid);
                fprintf(f, "    {\n");
                if (loc) {
                    if (cu[cid].has_store)
                        fprintf(f, "        uint8_t * __restrict _st = s->aot_wram_h_state;\n");
                    for (unsigned k = 0; k < 16u; k++) {
                        if (!(promo_gpr & (1u << k))) continue;
                        if (cu[cid].def_init & (1u << k))
                            fprintf(f, "        uint32_t _r%u;\n", k);
                        else
                            fprintf(f, "        uint32_t _r%u = c->r[%u];\n", k, k);
                    }
                    if (promo_t)    fprintf(f, "        uint32_t _srt = c->sr & 1u;\n");
                    if (promo_pr)   fprintf(f, "        uint32_t _pr = c->pr;\n");
                    if (promo_gbr)  fprintf(f, "        uint32_t _gbr = c->gbr;\n");
                    if (promo_macl) fprintf(f, "        uint32_t _macl = c->macl;\n");
                    if (promo_mach) fprintf(f, "        uint32_t _mach = c->mach;\n");
                } else {
                    fprintf(f, "        uint32_t _ph = c->pc & 0xF8000000u;\n");
                    fprintf(f, "        uint32_t _cb = _ph | 0x%08Xu; (void)_cb;\n", c_lo);
                    fprintf(f, "        uint8_t * __restrict _st = s->aot_wram_h_state; (void)_st;\n");
                }

                if (ncomp == 1 || comp_entries[cid] > 1) {
                    fprintf(f, "        switch (_ent) {\n");
                    for (uint32_t pc = w_lo; pc + 2u <= w_hi; pc += 2u) {
                        uint32_t wi = (pc - c_lo) >> 1;
                        if ((code_flags[(pc - base) >> 1] & 1u) && bb_hdr[wi] && comp_of[wi] == cid)
                            fprintf(f, "        case %uu: goto L_%08X;\n", (unsigned)wi, pc);
                    }
                    fprintf(f, "        default: return 0;\n        }\n");
                }

                uint32_t blk_cnt = 0u;
                for (uint32_t pc = w_lo; pc + 2u <= w_hi; pc += 2u) {
                    uint32_t idx = (pc - base) >> 1;
                    uint32_t wi  = (pc - c_lo) >> 1;
                    if (!(code_flags[idx] & 1u) || comp_of[wi] != cid) {
                        blk_cnt = 0u;
                        continue;
                    }
                    if (bb_hdr[wi]) {
                        if (blk_cnt > 0u) {
                            fprintf(f, "        _cyc+=%uu; _ins+=%uu;\n", blk_cnt, blk_cnt);
                            blk_cnt = 0u;
                        }
                        fprintf(f, "    L_%08X:\n", pc);
                    }
                    if (spin_hdr[wi])
                        fprintf(f, "        _spin=%uu; _njsr=0;\n", (unsigned)(wi + 1u));

                    uint16_t raw = rd16_be(img, pc - base);
                    sh2_insn in;
                    if (!sh2_decode(raw, pc, &in)) {
                        if (blk_cnt > 0u) {
                            fprintf(f, "        _cyc+=%uu; _ins+=%uu;\n", blk_cnt, blk_cnt);
                            blk_cnt = 0u;
                        }
                        fprintf(f, "        _epc="); emit_pc_expr(f, pc, c_lo, 1, loc); fprintf(f, "; _erc=0; goto %s;\n", ex_lbl);
                        continue;
                    }
                    total_insns_emitted++;

                    if (!(in.flags & SH2F_BRANCH)) {
                        if (!is_inline_safe_nonbranch(&in)) {
                            if (blk_cnt > 0u) {
                                fprintf(f, "        _cyc+=%uu; _ins+=%uu;\n", blk_cnt, blk_cnt);
                                blk_cnt = 0u;
                            }
                            fprintf(f, "        _epc="); emit_pc_expr(f, pc, c_lo, 1, loc); fprintf(f, "; _erc=0; goto %s;\n", ex_lbl);
                            continue;
                        }
                        int is_store = emit_nonbranch_op(f, &in, "        ", &ec);
                        uint32_t npc = pc + 2u;
                        int next_in_chunk = (npc + 2u <= w_hi) && ((code_flags[(npc - base) >> 1] & 1u) != 0);
                        blk_cnt++;
                        if (!next_in_chunk) {
                            fprintf(f, "        _cyc+=%uu; _ins+=%uu; _epc=", blk_cnt, blk_cnt);
                            blk_cnt = 0u;
                            emit_pc_expr(f, npc, c_lo, 1, loc);
                            fprintf(f, "; _erc=%s; goto %s;\n", is_store ? "(_mm?2:1)" : "1", ex_lbl);
                        } else if (is_store) {
                            fprintf(f, "        if (__builtin_expect(_mm,0)) { _cyc+=%uu; _ins+=%uu; _epc=", blk_cnt, blk_cnt);
                            emit_pc_expr(f, npc, c_lo, 1, loc);
                            fprintf(f, "; _erc=2; goto %s; }\n", ex_lbl);
                        }
                        continue;
                    }

                    if (in.op == SH2_OP_BT || in.op == SH2_OP_BF) {
                        uint32_t tgt = in.target & 0x07FFFFFFu;
                        uint32_t fall = pc + 2u;
                        const char *cond = (loc && promo_t)
                            ? ((in.op == SH2_OP_BT) ? "_srt" : "!_srt")
                            : ((in.op == SH2_OP_BT) ? "(c->sr&SR_T)" : "!(c->sr&SR_T)");
                        int tgt_in = (tgt >= w_lo && tgt + 2u <= w_hi && (code_flags[(tgt - base) >> 1] & 1u));
                        int fall_in = (fall + 2u <= w_hi && (code_flags[(fall - base) >> 1] & 1u));
                        uint32_t bc = blk_cnt;
                        blk_cnt = 0u;
                        fprintf(f, "        if (%s) {\n", cond);
                        spin_loop_info si;
                        memset(&si, 0, sizeof(si));
                        if (tgt_in && tgt <= pc)
                            analyze_spin_loop(img, base, size, code_flags, tgt, pc, &in, NULL, &ec, &si);
                        fprintf(f, "            _cyc+=%uu; _ins+=%uu;\n", bc + 3u, bc + 1u);
                        if (tgt_in) {
                            if (si.kind == 2) {
                                const char *dr = rn(&ec, si.dt_reg);
                                fprintf(f, "            if (%s>1u && _cyc<_rem) { uint32_t _r=(_rem-_cyc)>>2; if(_r>%s-1u)_r=%s-1u; %s-=_r; _cyc+=_r*4u; _ins+=_r*2u; }\n",
                                        dr, dr, dr, dr);
                            } else if (si.kind == 1) {
                                fprintf(f, "            if (_spin==%uu", (unsigned)(((tgt - c_lo) >> 1) + 1u));
                                if (si.has_null_jsr) fprintf(f, " && _njsr");
                                for (int p = 0; p < si.npoll; p++)
                                    fprintf(f, " && aot_is_pure_poll_addr(%s)", si.poll_expr[p]);
                                fprintf(f, ") { if (_cyc<_rem) { uint32_t _r=(_rem-_cyc+%uu)/%uu; _cyc+=_r*%uu; _ins+=_r*%uu; } c->idle_folded=1u; _epc=",
                                        si.loop_cyc - 1u, si.loop_cyc, si.loop_cyc, si.loop_ins);
                                emit_pc_expr(f, tgt, c_lo, 1, loc);
                                fprintf(f, "; _erc=2; goto %s; }\n", ex_lbl);
                            }
                            if (tgt <= pc) {
                                fprintf(f, "            if (__builtin_expect(_cyc>=_rem,0)) { _epc="); emit_pc_expr(f, tgt, c_lo, 1, loc); fprintf(f, "; _erc=1; goto %s; }\n", ex_lbl);
                            }
                            fprintf(f, "            goto L_%08X;\n", tgt);
                        } else {
                            fprintf(f, "            _epc="); emit_pc_expr(f, tgt, c_lo, 1, loc); fprintf(f, "; _erc=1; goto %s;\n", ex_lbl);
                        }
                        fprintf(f, "        } else {\n");
                        fprintf(f, "            _cyc+=%uu; _ins+=%uu;\n", bc + 1u, bc + 1u);
                        if (!fall_in) {
                            fprintf(f, "            _epc="); emit_pc_expr(f, fall, c_lo, 1, loc); fprintf(f, "; _erc=1; goto %s;\n", ex_lbl);
                        }
                        fprintf(f, "        }\n");
                        continue;
                    }

                    if (in.op == SH2_OP_RTE) {
                        if (blk_cnt > 0u) {
                            fprintf(f, "        _cyc+=%uu; _ins+=%uu;\n", blk_cnt, blk_cnt);
                            blk_cnt = 0u;
                        }
                        fprintf(f, "        _epc="); emit_pc_expr(f, pc, c_lo, 1, loc); fprintf(f, "; _erc=0; goto %s;\n", ex_lbl);
                        continue;
                    }

                    if ((pc & 0xFFu) == 0xFEu || pc + 4u > w_hi) {
                        if (blk_cnt > 0u) {
                            fprintf(f, "        _cyc+=%uu; _ins+=%uu;\n", blk_cnt, blk_cnt);
                            blk_cnt = 0u;
                        }
                        fprintf(f, "        _epc="); emit_pc_expr(f, pc, c_lo, 1, loc); fprintf(f, "; _erc=0; goto %s;\n", ex_lbl);
                        continue;
                    }
                    uint16_t sraw = rd16_be(img, pc + 2u - base);
                    sh2_insn slot;
                    if (!sh2_decode(sraw, pc + 2u, &slot) || !is_valid_delay_slot(&slot)) {
                        if (blk_cnt > 0u) {
                            fprintf(f, "        _cyc+=%uu; _ins+=%uu;\n", blk_cnt, blk_cnt);
                            blk_cnt = 0u;
                        }
                        fprintf(f, "        _epc="); emit_pc_expr(f, pc, c_lo, 1, loc); fprintf(f, "; _erc=0; goto %s;\n", ex_lbl);
                        continue;
                    }
                    uint32_t bc = blk_cnt;
                    blk_cnt = 0u;

                    if (in.op == SH2_OP_BTS || in.op == SH2_OP_BFS) {
                        uint32_t tgt = in.target & 0x07FFFFFFu;
                        uint32_t fall = pc + 4u;
                        const char *cond = (loc && promo_t)
                            ? ((in.op == SH2_OP_BTS) ? "(_srt!=0u)" : "(_srt==0u)")
                            : ((in.op == SH2_OP_BTS) ? "((c->sr&SR_T)!=0u)" : "((c->sr&SR_T)==0u)");
                        int tgt_in  = (tgt >= w_lo && tgt + 2u <= w_hi && (code_flags[(tgt - base) >> 1] & 1u));
                        int fall_in = (fall + 2u <= w_hi && (code_flags[(fall - base) >> 1] & 1u));
                        fprintf(f, "        {\n            int _tk=%s;\n", cond);
                        int slot_store = emit_nonbranch_op(f, &slot, "            ", &ec);
                        spin_loop_info si;
                        memset(&si, 0, sizeof(si));
                        if (tgt_in && tgt <= pc)
                            analyze_spin_loop(img, base, size, code_flags, tgt, pc, &in, &slot, &ec, &si);
                        fprintf(f, "            _cyc+=%uu; _ins+=%uu;\n", bc + 2u, bc + 2u);
                        fprintf(f, "            if (_tk) {\n");
                        if (tgt_in) {
                            if (si.kind == 1) {
                                fprintf(f, "                if (_spin==%uu", (unsigned)(((tgt - c_lo) >> 1) + 1u));
                                if (si.has_null_jsr) fprintf(f, " && _njsr");
                                for (int p = 0; p < si.npoll; p++)
                                    fprintf(f, " && aot_is_pure_poll_addr(%s)", si.poll_expr[p]);
                                fprintf(f, ") { if (_cyc<_rem) { uint32_t _r=(_rem-_cyc+%uu)/%uu; _cyc+=_r*%uu; _ins+=_r*%uu; } c->idle_folded=1u; _epc=",
                                        si.loop_cyc - 1u, si.loop_cyc, si.loop_cyc, si.loop_ins);
                                emit_pc_expr(f, tgt, c_lo, 1, loc);
                                fprintf(f, "; _erc=2; goto %s; }\n", ex_lbl);
                            }
                            if (tgt <= pc) {
                                if (slot_store) {
                                    fprintf(f, "                if (__builtin_expect(_mm || _cyc>=_rem,0)) { _epc="); emit_pc_expr(f, tgt, c_lo, 1, loc); fprintf(f, "; _erc=_mm?2:1; goto %s; }\n", ex_lbl);
                                } else {
                                    fprintf(f, "                if (__builtin_expect(_cyc>=_rem,0)) { _epc="); emit_pc_expr(f, tgt, c_lo, 1, loc); fprintf(f, "; _erc=1; goto %s; }\n", ex_lbl);
                                }
                            } else if (slot_store) {
                                fprintf(f, "                if (__builtin_expect(_mm,0)) { _epc="); emit_pc_expr(f, tgt, c_lo, 1, loc); fprintf(f, "; _erc=2; goto %s; }\n", ex_lbl);
                            }
                            fprintf(f, "                goto L_%08X;\n", tgt);
                        } else {
                            fprintf(f, "                _epc="); emit_pc_expr(f, tgt, c_lo, 1, loc);
                            fprintf(f, "; _erc=%s; goto %s;\n", slot_store ? "(_mm?2:1)" : "1", ex_lbl);
                        }
                        fprintf(f, "            }\n");
                        if (fall_in) {
                            if (slot_store) {
                                fprintf(f, "            if (__builtin_expect(_mm,0)) { _epc="); emit_pc_expr(f, fall, c_lo, 1, loc); fprintf(f, "; _erc=2; goto %s; }\n", ex_lbl);
                            }
                            fprintf(f, "            goto L_%08X;\n", fall);
                        } else {
                            fprintf(f, "            _epc="); emit_pc_expr(f, fall, c_lo, 1, loc);
                            fprintf(f, "; _erc=%s; goto %s;\n", slot_store ? "(_mm?2:1)" : "1", ex_lbl);
                        }
                        fprintf(f, "        }\n");
                    } else if (in.op == SH2_OP_BRA) {
                        uint32_t tgt = in.target & 0x07FFFFFFu;
                        int tgt_in = (tgt >= w_lo && tgt + 2u <= w_hi && (code_flags[(tgt - base) >> 1] & 1u));
                        int slot_store = emit_nonbranch_op(f, &slot, "        ", &ec);
                        fprintf(f, "        _cyc+=%uu; _ins+=%uu;\n", bc + 2u, bc + 2u);
                        if (tgt_in) {
                            if (tgt <= pc) {
                                if (slot_store) {
                                    fprintf(f, "        if (__builtin_expect(_mm || _cyc>=_rem,0)) { _epc="); emit_pc_expr(f, tgt, c_lo, 1, loc); fprintf(f, "; _erc=_mm?2:1; goto %s; }\n", ex_lbl);
                                } else {
                                    fprintf(f, "        if (__builtin_expect(_cyc>=_rem,0)) { _epc="); emit_pc_expr(f, tgt, c_lo, 1, loc); fprintf(f, "; _erc=1; goto %s; }\n", ex_lbl);
                                }
                            } else if (slot_store) {
                                fprintf(f, "        if (__builtin_expect(_mm,0)) { _epc="); emit_pc_expr(f, tgt, c_lo, 1, loc); fprintf(f, "; _erc=2; goto %s; }\n", ex_lbl);
                            }
                            fprintf(f, "        goto L_%08X;\n", tgt);
                        } else {
                            fprintf(f, "        _epc="); emit_pc_expr(f, tgt, c_lo, 1, loc);
                            fprintf(f, "; _erc=%s; goto %s;\n", slot_store ? "(_mm?2:1)" : "1", ex_lbl);
                        }
                    } else if (in.op == SH2_OP_BSR) {
                        uint32_t tgt = in.target & 0x07FFFFFFu;
                        fprintf(f, "        %s=", reg_pr(&ec)); emit_pc_expr(f, pc + 4u, c_lo, 1, loc); fprintf(f, ";\n");
                        int slot_store = emit_nonbranch_op(f, &slot, "        ", &ec);
                        fprintf(f, "        _cyc+=%uu; _ins+=%uu; _epc=", bc + 2u, bc + 2u);
                        emit_pc_expr(f, tgt, c_lo, 1, loc);
                        fprintf(f, "; _erc=%s; goto %s;\n", slot_store ? "(_mm?2:1)" : "1", ex_lbl);
                    } else if (in.op == SH2_OP_RTS) {
                        fprintf(f, "        { uint32_t _tg=%s;\n", reg_pr(&ec));
                        int slot_store = emit_nonbranch_op(f, &slot, "          ", &ec);
                        fprintf(f, "          _cyc+=%uu; _ins+=%uu; _epc=_tg; _erc=%s; goto %s; }\n",
                                bc + 2u, bc + 2u, slot_store ? "(_mm?2:1)" : "1", ex_lbl);
                    } else if (in.op == SH2_OP_JMP || in.op == SH2_OP_JSR) {
                        uint32_t ret_pc = (pc + 4u) & 0x07FFFFFFu;
                        int ret_in = (in.op == SH2_OP_JSR) && (ret_pc + 2u <= w_hi) &&
                                     ((code_flags[(ret_pc - base) >> 1] & 1u) != 0);
                        fprintf(f, "        { uint32_t _tg=%s;\n", rn(&ec, in.n));
                        if (in.op == SH2_OP_JSR) {
                            fprintf(f, "          %s=", reg_pr(&ec)); emit_pc_expr(f, ret_pc, c_lo, 1, loc); fprintf(f, ";\n");
                        }
                        int slot_store = emit_nonbranch_op(f, &slot, "          ", &ec);
                        if (ret_in && slot.op == SH2_OP_NOP && spin_jsr[wi]) {
                            fprintf(f, "          if (__builtin_expect(aot_is_rts_nop(s,_tg),1)) { _cyc+=%uu; _ins+=%uu; _njsr=1; goto L_%08X; }\n",
                                    bc + 4u, bc + 4u, ret_pc);
                        }
                        fprintf(f, "          _cyc+=%uu; _ins+=%uu; _epc=_tg; _erc=%s; goto %s; }\n",
                                bc + 2u, bc + 2u, slot_store ? "(_mm?2:1)" : "1", ex_lbl);
                    } else if (in.op == SH2_OP_BRAF || in.op == SH2_OP_BSRF) {
                        fprintf(f, "        { uint32_t _tg="); emit_pc_expr(f, pc + 4u, c_lo, 1, loc); fprintf(f, "+%s;\n", rn(&ec, in.n));
                        if (in.op == SH2_OP_BSRF) {
                            fprintf(f, "          %s=", reg_pr(&ec)); emit_pc_expr(f, pc + 4u, c_lo, 1, loc); fprintf(f, ";\n");
                        }
                        int slot_store = emit_nonbranch_op(f, &slot, "          ", &ec);
                        fprintf(f, "          _cyc+=%uu; _ins+=%uu; _epc=_tg; _erc=%s; goto %s; }\n",
                                bc + 2u, bc + 2u, slot_store ? "(_mm?2:1)" : "1", ex_lbl);
                    } else {
                        if (bc > 0u) fprintf(f, "        _cyc+=%uu; _ins+=%uu;\n", bc, bc);
                        fprintf(f, "        _epc="); emit_pc_expr(f, pc, c_lo, 1, loc); fprintf(f, "; _erc=0; goto %s;\n", ex_lbl);
                    }
                }

                fprintf(f, "    %s:\n", ex_lbl);
                if (loc) {
                    uint16_t wm_p = (uint16_t)(cu[cid].wmask & promo_gpr);
                    for (unsigned k = 0; k < 16u; k++) {
                        if (wm_p & (1u << k))
                            fprintf(f, "        c->r[%u] = _r%u;\n", k, k);
                    }
                    if (promo_t && cu[cid].wr_t)       fprintf(f, "        c->sr = (c->sr & ~1u) | _srt;\n");
                    if (promo_pr && cu[cid].wr_pr)     fprintf(f, "        c->pr = _pr;\n");
                    if (promo_gbr && cu[cid].wr_gbr)   fprintf(f, "        c->gbr = _gbr;\n");
                    if (promo_macl && cu[cid].wr_macl) fprintf(f, "        c->macl = _macl;\n");
                    if (promo_mach && cu[cid].wr_mach) fprintf(f, "        c->mach = _mach;\n");
                }
                if (ncomp == 1)
                    fprintf(f, "        c->cycles+=_cyc; c->pc=_epc; return (int)((_ins<<2)|_erc);\n    }\n}\n\n");
                else
                    fprintf(f, "        goto L_exit;\n    }\n");
            }
            if (ncomp > 1)
                fprintf(f, "L_exit:\n    c->cycles+=_cyc; c->pc=_epc; return (int)((_ins<<2)|_erc);\n}\n\n");
            continue;
        }

        emit_ctx ec = { 0, 0, 0, 0, 0, 0, 0, 0, "L_exit", img, base, size, c_lo, c_hi, code_flags };
        fprintf(f, "int aot_%s_%s_c%04X(sh2 *c, saturn *s, uint64_t target, uint64_t *done)\n{\n",
                pfx_id, mod_id, (unsigned)ci);
        fprintf(f, "    uint32_t _ph = c->pc & 0xF8000000u;\n");
        fprintf(f, "    switch (c->pc & 0x07FFFFFFu) {\n");
        for (uint32_t pc = w_lo; pc + 2u <= w_hi; pc += 2u) {
            if (code_flags[(pc - base) >> 1] & 1u)
                fprintf(f, "    case 0x%08Xu: goto L_%08X;\n", pc, pc);
        }
        fprintf(f, "    default: return 0;\n    }\n");

        const char *commit = "";
        const char *ret0   = "return 0;";
        const char *pc_lhs = "c->pc=";

        for (uint32_t pc = w_lo; pc + 2u <= w_hi; pc += 2u) {
            uint32_t idx = (pc - base) >> 1;
            if (!(code_flags[idx] & 1u)) continue;
            fprintf(f, "L_%08X:\n", pc);

            uint16_t raw = rd16_be(img, pc - base);
            sh2_insn in;
            if (!sh2_decode(raw, pc, &in)) {
                fprintf(f, "    %s%s", commit, pc_lhs); emit_pc_expr(f, pc, c_lo, 0, 0); fprintf(f, "; %s\n", ret0);
                continue;
            }
            total_insns_emitted++;

            /* Non-branch instruction */
            if (!(in.flags & SH2F_BRANCH)) {
                if (!is_inline_safe_nonbranch(&in)) {
                    fprintf(f, "    %s%s", commit, pc_lhs); emit_pc_expr(f, pc, c_lo, 0, 0); fprintf(f, "; %s\n", ret0);
                    continue;
                }
                emit_nonbranch_op(f, &in, "    ", &ec);
                uint32_t npc = pc + 2u;
                int next_in_chunk = (npc + 2u <= w_hi) && ((code_flags[(npc - base) >> 1] & 1u) != 0);
                fprintf(f, "    c->cycles+=1u; (*done)+=1u;\n");
                if (!next_in_chunk) {
                    fprintf(f, "    c->pc=_ph|0x%08Xu; return 1;\n", npc);
                } else {
                    fprintf(f, "    if (c->cycles>=target) { c->pc=_ph|0x%08Xu; return 1; }\n", npc);
                }
                continue;
            }

            /* Non-delayed conditional branches: BT, BF */
            if (in.op == SH2_OP_BT || in.op == SH2_OP_BF) {
                uint32_t tgt = in.target & 0x07FFFFFFu;
                uint32_t fall = pc + 2u;
                const char *cond = (in.op == SH2_OP_BT) ? "(c->sr&SR_T)" : "!(c->sr&SR_T)";
                int tgt_in = (tgt >= w_lo && tgt + 2u <= w_hi && (code_flags[(tgt - base) >> 1] & 1u));
                int fall_in = (fall + 2u <= w_hi && (code_flags[(fall - base) >> 1] & 1u));
                fprintf(f, "    if (%s) {\n", cond);
                fprintf(f, "        c->cycles+=3u; (*done)+=1u;\n");
                if (tgt_in) {
                    fprintf(f, "        if (c->cycles>=target) { c->pc=_ph|0x%08Xu; return 1; }\n", tgt);
                    fprintf(f, "        goto L_%08X;\n", tgt);
                } else {
                    fprintf(f, "        c->pc=_ph|0x%08Xu; return 1;\n", tgt);
                }
                fprintf(f, "    } else {\n");
                fprintf(f, "        c->cycles+=1u; (*done)+=1u;\n");
                if (fall_in) {
                    fprintf(f, "        if (c->cycles>=target) { c->pc=_ph|0x%08Xu; return 1; }\n", fall);
                } else {
                    fprintf(f, "        c->pc=_ph|0x%08Xu; return 1;\n", fall);
                }
                fprintf(f, "    }\n");
                continue;
            }

            /* RTE -> canonical interpreter path */
            if (in.op == SH2_OP_RTE) {
                fprintf(f, "    %s%s", commit, pc_lhs); emit_pc_expr(f, pc, c_lo, 0, 0); fprintf(f, "; %s\n", ret0);
                continue;
            }

            /* Delayed branches: must keep delay slot inside SAME verified chunk! */
            if ((pc & 0xFFu) == 0xFEu || pc + 4u > w_hi) {
                fprintf(f, "    %s%s", commit, pc_lhs); emit_pc_expr(f, pc, c_lo, 0, 0); fprintf(f, "; %s\n", ret0);
                continue;
            }
            uint16_t sraw = rd16_be(img, pc + 2u - base);
            sh2_insn slot;
            if (!sh2_decode(sraw, pc + 2u, &slot) || !is_valid_delay_slot(&slot)) {
                fprintf(f, "    %s%s", commit, pc_lhs); emit_pc_expr(f, pc, c_lo, 0, 0); fprintf(f, "; %s\n", ret0);
                continue;
            }

            if (in.op == SH2_OP_BTS || in.op == SH2_OP_BFS) {
                uint32_t tgt = in.target & 0x07FFFFFFu;
                uint32_t fall = pc + 4u;
                const char *cond = (in.op == SH2_OP_BTS) ? "((c->sr&SR_T)!=0u)" : "((c->sr&SR_T)==0u)";
                int tgt_in  = (tgt >= w_lo && tgt + 2u <= w_hi && (code_flags[(tgt - base) >> 1] & 1u));
                int fall_in = (fall + 2u <= w_hi && (code_flags[(fall - base) >> 1] & 1u));
                fprintf(f, "    {\n        int _tk=%s;\n", cond);
                emit_nonbranch_op(f, &slot, "        ", &ec);
                fprintf(f, "        c->cycles+=2u; (*done)+=2u;\n");
                fprintf(f, "        if (_tk) {\n");
                if (tgt_in) {
                    fprintf(f, "            if (c->cycles>=target) { c->pc=_ph|0x%08Xu; return 1; }\n", tgt);
                    fprintf(f, "            goto L_%08X;\n", tgt);
                } else {
                    fprintf(f, "            c->pc=_ph|0x%08Xu; return 1;\n", tgt);
                }
                fprintf(f, "        }\n");
                if (fall_in) {
                    fprintf(f, "        if (c->cycles>=target) { c->pc=_ph|0x%08Xu; return 1; }\n", fall);
                    fprintf(f, "        goto L_%08X;\n", fall);
                } else {
                    fprintf(f, "        c->pc=_ph|0x%08Xu; return 1;\n", fall);
                }
                fprintf(f, "    }\n");
            } else if (in.op == SH2_OP_BRA) {
                uint32_t tgt = in.target & 0x07FFFFFFu;
                int tgt_in = (tgt >= w_lo && tgt + 2u <= w_hi && (code_flags[(tgt - base) >> 1] & 1u));
                emit_nonbranch_op(f, &slot, "    ", &ec);
                fprintf(f, "    c->cycles+=2u; (*done)+=2u;\n");
                if (tgt_in) {
                    fprintf(f, "    if (c->cycles>=target) { c->pc=_ph|0x%08Xu; return 1; }\n", tgt);
                    fprintf(f, "    goto L_%08X;\n", tgt);
                } else {
                    fprintf(f, "    c->pc=_ph|0x%08Xu; return 1;\n", tgt);
                }
            } else if (in.op == SH2_OP_BSR) {
                uint32_t tgt = in.target & 0x07FFFFFFu;
                fprintf(f, "    c->pr="); emit_pc_expr(f, pc + 4u, c_lo, 0, 0); fprintf(f, ";\n");
                emit_nonbranch_op(f, &slot, "    ", &ec);
                fprintf(f, "    c->cycles+=2u; (*done)+=2u;\n");
                fprintf(f, "    c->pc=_ph|0x%08Xu; return 1;\n", tgt);
            } else if (in.op == SH2_OP_RTS) {
                fprintf(f, "    { uint32_t _tg=c->pr;\n");
                emit_nonbranch_op(f, &slot, "      ", &ec);
                fprintf(f, "      c->cycles+=2u; (*done)+=2u; c->pc=_tg; return 1; }\n");
            } else if (in.op == SH2_OP_JMP || in.op == SH2_OP_JSR) {
                uint32_t ret_pc = (pc + 4u) & 0x07FFFFFFu;
                fprintf(f, "    { uint32_t _tg=R[%u];\n", in.n);
                if (in.op == SH2_OP_JSR) {
                    fprintf(f, "      c->pr="); emit_pc_expr(f, ret_pc, c_lo, 0, 0); fprintf(f, ";\n");
                }
                emit_nonbranch_op(f, &slot, "      ", &ec);
                fprintf(f, "      c->cycles+=2u; (*done)+=2u; c->pc=_tg; return 1; }\n");
            } else if (in.op == SH2_OP_BRAF || in.op == SH2_OP_BSRF) {
                fprintf(f, "    { uint32_t _tg="); emit_pc_expr(f, pc + 4u, c_lo, 0, 0); fprintf(f, "+R[%u];\n", in.n);
                if (in.op == SH2_OP_BSRF) {
                    fprintf(f, "      c->pr="); emit_pc_expr(f, pc + 4u, c_lo, 0, 0); fprintf(f, ";\n");
                }
                emit_nonbranch_op(f, &slot, "      ", &ec);
                fprintf(f, "      c->cycles+=2u; (*done)+=2u; c->pc=_tg; return 1; }\n");
            } else {
                fprintf(f, "    %s%s", commit, pc_lhs); emit_pc_expr(f, pc, c_lo, 0, 0); fprintf(f, "; %s\n", ret0);
            }
        }
        fprintf(f, "    %s%s\n}\n\n", commit, ret0);
    }

    for (uint32_t sh = 0; sh < nshards; sh++) fclose(shards[sh]);

    /* Emit dispatch table + 256-byte code-word masks/hashes + auto-registration */
    char tbl_path[512];
    snprintf(tbl_path, sizeof(tbl_path), "%s/%s_%s_table.c", out_dir, pfx_id, mod_id);
    FILE *tf = fopen(tbl_path, "wb");
    if (!tf) {
        fprintf(stderr, "error: cannot create %s\n", tbl_path);
        free(code_flags); free(chunk_has_fn);
        return 1;
    }
    fprintf(manifest, "%s\n", tbl_path);
    fprintf(tf,
            "/* Generated AOT SH-2 dispatch & integrity table for %s:%s — DO NOT COMMIT */\n"
            "#include \"sh2_aot.h\"\n\n",
            pfx_id, mod_id);

    for (uint32_t ci = 0; ci < num_chunks; ci++) {
        if (chunk_has_fn[ci]) {
            if (fast_blocks)
                fprintf(tf, "extern int aot_%s_%s_c%04X(sh2 *, saturn *, uint32_t);\n",
                        pfx_id, mod_id, (unsigned)ci);
            else
                fprintf(tf, "extern int aot_%s_%s_c%04X(sh2 *, saturn *, uint64_t, uint64_t *);\n",
                        pfx_id, mod_id, (unsigned)ci);
        }
    }

    /* 256-byte code-word integrity hashes (hash ONLY emitted code + delay-slot words!) */
    fprintf(tf, "\nstatic const sh2_aot_block_check g_checks_%s_%s[%u] = {\n",
            pfx_id, mod_id, (unsigned)num_chunks);
    for (uint32_t ci = 0; ci < num_chunks; ci++) {
        uint32_t abs_chunk = chunk_first + ci;
        uint32_t c_lo = abs_chunk << 8;
        uint32_t mask[4] = {0, 0, 0, 0};
        uint64_t h = 14695981039346656037ULL;
        for (uint32_t wi = 0; wi < 128u; wi++) {
            uint32_t pc = c_lo + wi * 2u;
            if (pc < base || pc + 2u > base + size) continue;
            if (code_flags[(pc - base) >> 1] & (1u | 4u | 8u)) {
                mask[wi >> 5] |= (1u << (wi & 31u));
                h ^= (uint64_t)img[pc - base];
                h *= 1099511628211ULL;
                h ^= (uint64_t)img[pc - base + 1u];
                h *= 1099511628211ULL;
            }
        }
        fprintf(tf, "    {{0x%08Xu,0x%08Xu,0x%08Xu,0x%08Xu},0x%016llXULL},\n",
                mask[0], mask[1], mask[2], mask[3], (unsigned long long)h);
    }
    fprintf(tf, "};\n\n");

    if (fast_blocks) {
        /* Compact O(1) per-256B-chunk dispatch table: ~125x smaller than a
         * per-word pointer table (11 KB vs 1.2 MB), fitting in ARM11 L1/L2! */
        fprintf(tf, "static const sh2_aot_chunk_fn g_chunks_%s_%s[%u] = {\n",
                pfx_id, mod_id, (unsigned)num_chunks);
        for (uint32_t ci = 0; ci < num_chunks; ci++) {
            if ((ci & 7u) == 0) fprintf(tf, "    ");
            if (chunk_has_fn[ci])
                fprintf(tf, "aot_%s_%s_c%04X,", pfx_id, mod_id, (unsigned)ci);
            else
                fprintf(tf, "NULL,");
            if ((ci & 7u) == 7u || ci + 1u == num_chunks) fprintf(tf, "\n");
        }
        fprintf(tf, "};\n\n");

        fprintf(tf,
                "static const sh2_aot_module g_mod_%s_%s = {\n"
                "    \"%s:%s\", 0x%08Xu, 0x%08Xu,\n"
                "    NULL, g_checks_%s_%s, 0x%08Xu, %u, g_chunks_%s_%s\n"
                "};\n\n"
                "__attribute__((constructor))\n"
                "static void aot_reg_%s_%s(void) { sh2_aot_register(&g_mod_%s_%s); }\n",
                pfx_id, mod_id, pfx_id, mod_id, base, size,
                pfx_id, mod_id, chunk_first, (unsigned)num_chunks, pfx_id, mod_id,
                pfx_id, mod_id, pfx_id, mod_id);
    } else {
        /* Flat O(1) dispatch table: dispatch[(pc - base) >> 1] */
        fprintf(tf, "static const sh2_aot_fn g_disp_%s_%s[%u] = {\n",
                pfx_id, mod_id, (unsigned)nwords);
        for (uint32_t i = 0; i < nwords; i++) {
            if ((i & 7u) == 0) fprintf(tf, "    ");
            if (code_flags[i] & 1u) {
                uint32_t pc = base + i * 2u;
                uint32_t ci = (pc >> 8) - chunk_first;
                fprintf(tf, "aot_%s_%s_c%04X,", pfx_id, mod_id, (unsigned)ci);
            } else {
                fprintf(tf, "NULL,");
            }
            if ((i & 7u) == 7u || i + 1u == nwords) fprintf(tf, "\n");
        }
        fprintf(tf, "};\n\n");

        fprintf(tf,
                "static const sh2_aot_module g_mod_%s_%s = {\n"
                "    \"%s:%s\", 0x%08Xu, 0x%08Xu,\n"
                "    g_disp_%s_%s, g_checks_%s_%s, 0x%08Xu, %u, NULL\n"
                "};\n\n"
                "__attribute__((constructor))\n"
                "static void aot_reg_%s_%s(void) { sh2_aot_register(&g_mod_%s_%s); }\n",
                pfx_id, mod_id, pfx_id, mod_id, base, size,
                pfx_id, mod_id, pfx_id, mod_id, chunk_first, (unsigned)num_chunks,
                pfx_id, mod_id, pfx_id, mod_id);
    }
    fclose(tf);

    printf("AOT emitted  %s:%s  0x%08X..0x%08X  (%u chunks, %u SH-2 insns -> %u shard(s))\n",
           pfx_id, mod_id, base, base + size,
           (unsigned)total_chunks_emitted, (unsigned)total_insns_emitted,
           (unsigned)nshards);

    free(code_flags);
    free(chunk_has_fn);
    return 0;
}

int sh2_aot_emit_game(const game_config *cfg, disc *d, const iso_fs *fs,
                      const char *out_dir)
{
    MKDIR(out_dir);
    char pfx_id[64], man_path[512];
    sanitize_ident(cfg->prefix[0] ? cfg->prefix : "game", pfx_id, sizeof(pfx_id));
    snprintf(man_path, sizeof(man_path), "%s/%s_aot_manifest.txt", out_dir, pfx_id);
    FILE *manifest = fopen(man_path, "wb");
    if (!manifest) {
        fprintf(stderr, "error: cannot create manifest %s\n", man_path);
        return 1;
    }

    int emitted = 0;
    for (int i = 0; i < cfg->nmodules; i++) {
        const gc_module *m = &cfg->modules[i];
        if (m->cpu != GC_CPU_SH2) continue;
        if (m->compression != GC_COMP_NONE) {
            fprintf(stderr, "warning: skipping compressed module %s (%s)\n",
                    m->name, gc_compression_name(m->compression));
            continue;
        }
        const iso_entry *ent = NULL;
        for (int j = 0; j < fs->nentries; j++) {
            if (!fs->entries[j].is_dir && strcmp(fs->entries[j].path, m->file) == 0) {
                ent = &fs->entries[j];
                break;
            }
        }
        if (!ent) {
            fprintf(stderr, "error: module %s file %s not found on disc\n", m->name, m->file);
            fclose(manifest);
            return 1;
        }
        size_t n = 0;
        uint8_t *img = (uint8_t *)iso_extract(d, ent, &n);
        if (!img || n < 4u) {
            fprintf(stderr, "error: failed to extract %s\n", m->file);
            free(img);
            fclose(manifest);
            return 1;
        }
        int rc = emit_one_module(pfx_id, m, img, (uint32_t)n, out_dir, manifest);
        free(img);
        if (rc != 0) {
            fclose(manifest);
            return rc;
        }
        emitted++;
    }
    fclose(manifest);
    if (emitted == 0) {
        fprintf(stderr, "error: no uncompressed SH-2 modules found in config\n");
        return 1;
    }
    printf("AOT manifest %s (%d module(s))\n", man_path, emitted);
    return 0;
}
