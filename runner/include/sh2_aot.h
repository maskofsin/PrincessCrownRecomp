/* sh2_aot.h — Ahead-of-Time (AOT) SH-2 static recompilation runtime ABI.
 *
 * Generated module C files live outside version control (under games/<name>/gen/)
 * and register their dispatch tables and 256-byte code-word integrity hashes
 * with this clean-room runtime.
 *
 * Safety invariants:
 *   1. Every WRAM-H / WRAM-L store (CPU, DMA, or AOT) clears that 256-byte
 *      chunk's verified state (`aot_wram_h_state` / `aot_wram_l_state`).
 *   2. Before entering an AOT block in a chunk whose state is 0 (unverified),
 *      the runtime hashes ONLY the emitted code words (code_words_mask[4]) in
 *      live guest WRAM and compares against the compile-time FNV-1a hash.
 *      - Match    -> state = (mod_idx + 1), execute native compiled C function.
 *      - Mismatch -> state = 0xFF (dirty/unloaded), fall through to interpreter.
 *   3. Generated code preserves exact sh2_interp.c register, SR, delay-slot,
 *      alignment, cache-write, and cycle-budget semantics, yielding cleanly at
 *      the scheduler's `target` cycle boundary or on SR/exception opcodes.
 */
#ifndef SH2_AOT_H
#define SH2_AOT_H

#include "saturn.h"
#include "sh2_cache.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define SH2_AOT_CHUNK_SHIFT 8u
#define SH2_AOT_CHUNK_SIZE  (1u << SH2_AOT_CHUNK_SHIFT) /* 256 bytes = 128 SH-2 words */
#define SH2_AOT_MAX_MODULES 64u

/* Returns 1 if at least one instruction was retired natively, 0 to fall back
 * immediately to the interpreter at c->pc (e.g. SR-modifying or system op),
 * or 2 to yield immediately after an MMIO store or idle-loop fold. */
typedef int (*sh2_aot_fn)(sh2 *c, saturn *s, uint64_t target, uint64_t *done);
/* Compact register-only ABI for fast_blocks chunk functions (3 args in r0..r2
 * on ARM32; returns `(retired_insns << 2) | rc` where rc is 0/1/2). */
typedef int (*sh2_aot_chunk_fn)(sh2 *c, saturn *s, uint32_t rem);

typedef struct {
    uint32_t code_words_mask[4]; /* bit k (0..127) = word k in this 256B chunk is code */
    uint64_t hash;               /* FNV-1a 64-bit hash over only masked code words */
} sh2_aot_block_check;

typedef struct {
    const char                *name;
    uint32_t                   base;       /* canonical 27-bit address (0x06xxxxxx or 0x002xxxxx) */
    uint32_t                   size;       /* byte size of module */
    const sh2_aot_fn          *dispatch;   /* length = size / 2; NULL when chunk_fns is used */
    const sh2_aot_block_check *checks;     /* length = num_checks (covers aligned 256B chunks) */
    uint32_t                   chunk_base; /* base >> 8 */
    uint32_t                   num_checks;
    const sh2_aot_chunk_fn    *chunk_fns;  /* optional compact per-256B-chunk table (length = num_checks) */
} sh2_aot_module;

void sh2_aot_register(const sh2_aot_module *mod);
int  sh2_aot_enabled(void);
int  sh2_aot_num_modules(void);
int  sh2_aot_pc_in_module(uint32_t pc);
int  sh2_aot_try_run(sh2 *c, uint64_t target, uint64_t *done);
void sh2_aot_report(const saturn *s, FILE *out);

/* Out-of-line slow paths (no `sh2 *c` parameter so GCC proves `sh2 * __restrict c`
 * never escapes in fast_blocks chunks and keeps SH-2 registers in ARM11 regs!). */
uint8_t  aot_r8_slow(saturn *s, uint32_t a);
uint16_t aot_r16_slow(saturn *s, uint32_t a);
uint32_t aot_r32_slow(saturn *s, uint32_t a);
void     aot_w8_slow(sh2 *c, saturn *s, uint32_t a, uint8_t v, uint64_t *tgt);
void     aot_w16_slow(sh2 *c, saturn *s, uint32_t a, uint16_t v, uint64_t *tgt);
void     aot_w32_slow(sh2 *c, saturn *s, uint32_t a, uint32_t v, uint64_t *tgt);
/* Returns 1 if store hit MMIO (must yield), 0 if ordinary RAM store. */
int      aot_w8_rem_slow(saturn *s, uint32_t a, uint8_t v);
int      aot_w16_rem_slow(saturn *s, uint32_t a, uint16_t v);
int      aot_w32_rem_slow(saturn *s, uint32_t a, uint32_t v);
void     aot_cache_write_slow(sh2 *c, uint32_t a, uint32_t v, unsigned size);

static inline void sh2_aot_invalidate_wram_h(saturn *s, uint32_t off, uint32_t size)
{
    uint32_t c0 = off >> SH2_AOT_CHUNK_SHIFT;
    uint32_t c1 = (off + size - 1u) >> SH2_AOT_CHUNK_SHIFT;
    s->aot_wram_h_state[c0] = 0;
    if (c1 != c0 && c1 < (WRAM_H_SIZE >> SH2_AOT_CHUNK_SHIFT))
        s->aot_wram_h_state[c1] = 0;
}

static inline void sh2_aot_invalidate_wram_l(saturn *s, uint32_t off, uint32_t size)
{
    uint32_t c0 = off >> SH2_AOT_CHUNK_SHIFT;
    uint32_t c1 = (off + size - 1u) >> SH2_AOT_CHUNK_SHIFT;
    s->aot_wram_l_state[c0] = 0;
    if (c1 != c0 && c1 < (WRAM_L_SIZE >> SH2_AOT_CHUNK_SHIFT))
        s->aot_wram_l_state[c1] = 0;
}

/* ---- Fast inline memory helpers matching sh2_interp.c bit-for-bit ------- */

static inline const uint8_t *aot_read_ptr(sh2 * __restrict c, saturn * __restrict s, uint32_t a, uint32_t size)
{
    uint32_t top = a >> 29;
    uint32_t b, o;
    if (top >= 2u) return NULL; /* P2/P3/cache-purge/cache-array/P4 on-chip */
    b = a & 0x07FFFFFFu;
#ifndef SATURN_3DS_FAST
    if (s->rrange_hi && b <= s->rrange_hi && b + size - 1u >= s->rrange_lo) return NULL;
#endif
    if (b >= 0x06000000u) {
        o = (b - 0x06000000u) & (WRAM_H_SIZE - 1u);
        return (o + size <= WRAM_H_SIZE) ? &s->wram_h[o] : NULL;
    }
    if (b >= 0x00200000u && b < 0x00300000u) {
        o = (b - 0x00200000u) & (WRAM_L_SIZE - 1u);
        return (o + size <= WRAM_L_SIZE) ? &s->wram_l[o] : NULL;
    }
    if (b < 0x00100000u) {
        o = b & (BIOS_SIZE - 1u);
        return (o + size <= BIOS_SIZE) ? &s->bios[o] : NULL;
    }
    (void)c;
    return NULL;
}

static inline uint8_t *aot_write_ptr(sh2 * __restrict c, saturn * __restrict s, uint32_t a, uint32_t size)
{
    uint32_t top = a >> 29;
    uint32_t b, o;
    if (top >= 2u) return NULL;
#ifndef SATURN_3DS_FAST
    if (s->wrange_hi || s->wwatch_addr || s->prot_hi) return NULL;
#endif
    b = a & 0x07FFFFFFu;
    if (b >= 0x06000000u) {
        o = (b - 0x06000000u) & (WRAM_H_SIZE - 1u);
        if (o + size <= WRAM_H_SIZE) {
            sh2_aot_invalidate_wram_h(s, o, size);
            return &s->wram_h[o];
        }
        return NULL;
    }
    if (b >= 0x00200000u && b < 0x00300000u) {
        o = (b - 0x00200000u) & (WRAM_L_SIZE - 1u);
        if (o + size <= WRAM_L_SIZE) {
            sh2_aot_invalidate_wram_l(s, o, size);
            return &s->wram_l[o];
        }
        return NULL;
    }
    (void)c;
    return NULL;
}

#ifdef SATURN_3DS_FAST
#define AOT_ALWAYS_INLINE static inline __attribute__((always_inline))

AOT_ALWAYS_INLINE uint8_t aot_r8(sh2 * __restrict c, saturn * __restrict s, uint32_t a)
{
    (void)c;
    uint32_t o = (a & ~0x20000000u) - 0x06000000u;
    if (__builtin_expect(o < WRAM_H_SIZE, 1))
        return s->wram_h[o];
    return aot_r8_slow(s, a);
}
AOT_ALWAYS_INLINE uint16_t aot_r16(sh2 * __restrict c, saturn * __restrict s, uint32_t a)
{
    (void)c;
    uint32_t o = (a & ~0x20000001u) - 0x06000000u;
    if (__builtin_expect(o < WRAM_H_SIZE, 1)) {
        uint16_t v;
        memcpy(&v, &s->wram_h[o], 2u);
        return __builtin_bswap16(v);
    }
    return aot_r16_slow(s, a);
}
AOT_ALWAYS_INLINE uint32_t aot_r32(sh2 * __restrict c, saturn * __restrict s, uint32_t a)
{
    (void)c;
    uint32_t o = (a & ~0x20000003u) - 0x06000000u;
    if (__builtin_expect(o < WRAM_H_SIZE, 1)) {
        uint32_t v;
        memcpy(&v, &s->wram_h[o], 4u);
        return __builtin_bswap32(v);
    }
    return aot_r32_slow(s, a);
}
AOT_ALWAYS_INLINE void aot_w8(sh2 * __restrict c, saturn * __restrict s, uint32_t a, uint8_t v, uint64_t *tgt)
{
    uint32_t o = (a & ~0x20000000u) - 0x06000000u;
    if (__builtin_expect(o < WRAM_H_SIZE, 1)) {
        s->aot_wram_h_state[o >> SH2_AOT_CHUNK_SHIFT] = 0;
        s->wram_h[o] = v;
        return;
    }
    aot_w8_slow(c, s, a, v, tgt);
}
AOT_ALWAYS_INLINE void aot_w16(sh2 * __restrict c, saturn * __restrict s, uint32_t a, uint16_t v, uint64_t *tgt)
{
    uint32_t o = (a & ~0x20000001u) - 0x06000000u;
    if (__builtin_expect(o < WRAM_H_SIZE, 1)) {
        s->aot_wram_h_state[o >> SH2_AOT_CHUNK_SHIFT] = 0;
        uint16_t be = __builtin_bswap16(v);
        memcpy(&s->wram_h[o], &be, 2u);
        return;
    }
    aot_w16_slow(c, s, a, v, tgt);
}
AOT_ALWAYS_INLINE void aot_w32(sh2 * __restrict c, saturn * __restrict s, uint32_t a, uint32_t v, uint64_t *tgt)
{
    uint32_t o = (a & ~0x20000003u) - 0x06000000u;
    if (__builtin_expect(o < WRAM_H_SIZE, 1)) {
        s->aot_wram_h_state[o >> SH2_AOT_CHUNK_SHIFT] = 0;
        uint32_t be = __builtin_bswap32(v);
        memcpy(&s->wram_h[o], &be, 4u);
        return;
    }
    aot_w32_slow(c, s, a, v, tgt);
}
AOT_ALWAYS_INLINE int aot_w8_rem(sh2 * __restrict c, saturn * __restrict s, uint32_t a, uint8_t v)
{
    (void)c;
    uint32_t o = (a & ~0x20000000u) - 0x06000000u;
    if (__builtin_expect(o < WRAM_H_SIZE, 1)) {
        s->aot_wram_h_state[o >> SH2_AOT_CHUNK_SHIFT] = 0;
        s->wram_h[o] = v;
        return 0;
    }
    return aot_w8_rem_slow(s, a, v);
}
AOT_ALWAYS_INLINE int aot_w16_rem(sh2 * __restrict c, saturn * __restrict s, uint32_t a, uint16_t v)
{
    (void)c;
    uint32_t o = (a & ~0x20000001u) - 0x06000000u;
    if (__builtin_expect(o < WRAM_H_SIZE, 1)) {
        s->aot_wram_h_state[o >> SH2_AOT_CHUNK_SHIFT] = 0;
        uint16_t be = __builtin_bswap16(v);
        memcpy(&s->wram_h[o], &be, 2u);
        return 0;
    }
    return aot_w16_rem_slow(s, a, v);
}
AOT_ALWAYS_INLINE int aot_w32_rem(sh2 * __restrict c, saturn * __restrict s, uint32_t a, uint32_t v)
{
    (void)c;
    uint32_t o = (a & ~0x20000003u) - 0x06000000u;
    if (__builtin_expect(o < WRAM_H_SIZE, 1)) {
        s->aot_wram_h_state[o >> SH2_AOT_CHUNK_SHIFT] = 0;
        uint32_t be = __builtin_bswap32(v);
        memcpy(&s->wram_h[o], &be, 4u);
        return 0;
    }
    return aot_w32_rem_slow(s, a, v);
}

/* Hoisted WRAM-H / state pointer helpers for ARM11 fast_blocks shards:
 * avoids reloading 32-bit offsetof(saturn, wram_h/aot_wram_h_state) per access,
 * uses 3-insn ARM11 immediate address decode (bic+sub+cmp+bhs),
 * AND never passes `sh2 *c` to slow paths so GCC keeps SH-2 regs in ARM11 regs! */
AOT_ALWAYS_INLINE uint16_t aot_r16_wh_const(const uint8_t * __restrict wh, uint32_t off)
{
    uint16_t v;
    memcpy(&v, &wh[off], 2u);
    return __builtin_bswap16(v);
}
AOT_ALWAYS_INLINE uint32_t aot_r32_wh_const(const uint8_t * __restrict wh, uint32_t off)
{
    uint32_t v;
    memcpy(&v, &wh[off], 4u);
    return __builtin_bswap32(v);
}
AOT_ALWAYS_INLINE uint8_t aot_r8_wh(saturn * __restrict s, const uint8_t * __restrict wh, uint32_t a)
{
    uint32_t o = (a & ~0x20000000u) - 0x06000000u;
    if (__builtin_expect(o < WRAM_H_SIZE, 1))
        return wh[o];
    return aot_r8_slow(s, a);
}
AOT_ALWAYS_INLINE uint16_t aot_r16_wh(saturn * __restrict s, const uint8_t * __restrict wh, uint32_t a)
{
    uint32_t o = (a & ~0x20000001u) - 0x06000000u;
    if (__builtin_expect(o < WRAM_H_SIZE, 1)) {
        uint16_t v;
        memcpy(&v, &wh[o], 2u);
        return __builtin_bswap16(v);
    }
    return aot_r16_slow(s, a);
}
AOT_ALWAYS_INLINE uint32_t aot_r32_wh(saturn * __restrict s, const uint8_t * __restrict wh, uint32_t a)
{
    uint32_t o = (a & ~0x20000003u) - 0x06000000u;
    if (__builtin_expect(o < WRAM_H_SIZE, 1)) {
        uint32_t v;
        memcpy(&v, &wh[o], 4u);
        return __builtin_bswap32(v);
    }
    return aot_r32_slow(s, a);
}
AOT_ALWAYS_INLINE int aot_w8_wh_rem(saturn * __restrict s, uint8_t * __restrict wh, uint8_t * __restrict st, uint32_t a, uint8_t v)
{
    uint32_t o = (a & ~0x20000000u) - 0x06000000u;
    if (__builtin_expect(o < WRAM_H_SIZE, 1)) {
        st[o >> SH2_AOT_CHUNK_SHIFT] = 0;
        wh[o] = v;
        return 0;
    }
    return aot_w8_rem_slow(s, a, v);
}
AOT_ALWAYS_INLINE int aot_w16_wh_rem(saturn * __restrict s, uint8_t * __restrict wh, uint8_t * __restrict st, uint32_t a, uint16_t v)
{
    uint32_t o = (a & ~0x20000001u) - 0x06000000u;
    if (__builtin_expect(o < WRAM_H_SIZE, 1)) {
        st[o >> SH2_AOT_CHUNK_SHIFT] = 0;
        uint16_t be = __builtin_bswap16(v);
        memcpy(&wh[o], &be, 2u);
        return 0;
    }
    return aot_w16_rem_slow(s, a, v);
}
AOT_ALWAYS_INLINE int aot_w32_wh_rem(saturn * __restrict s, uint8_t * __restrict wh, uint8_t * __restrict st, uint32_t a, uint32_t v)
{
    uint32_t o = (a & ~0x20000003u) - 0x06000000u;
    if (__builtin_expect(o < WRAM_H_SIZE, 1)) {
        st[o >> SH2_AOT_CHUNK_SHIFT] = 0;
        uint32_t be = __builtin_bswap32(v);
        memcpy(&wh[o], &be, 4u);
        return 0;
    }
    return aot_w32_rem_slow(s, a, v);
}
#else
#define aot_r16_wh_const(wh, off)             ((uint16_t)(((uint16_t)(wh)[(off)] << 8) | (wh)[(off) + 1u]))
#define aot_r32_wh_const(wh, off)             (((uint32_t)(wh)[(off)] << 24) | ((uint32_t)(wh)[(off) + 1u] << 16) | ((uint32_t)(wh)[(off) + 2u] << 8) | (wh)[(off) + 3u])
#define aot_r8_wh(s, wh, a)                   aot_r8((s)->cur, (s), (a))
#define aot_r16_wh(s, wh, a)                  aot_r16((s)->cur, (s), (a))
#define aot_r32_wh(s, wh, a)                  aot_r32((s)->cur, (s), (a))
#define aot_w8_wh_rem(s, wh, st, a, v)        aot_w8_rem((s)->cur, (s), (a), (v))
#define aot_w16_wh_rem(s, wh, st, a, v)       aot_w16_rem((s)->cur, (s), (a), (v))
#define aot_w32_wh_rem(s, wh, st, a, v)       aot_w32_rem((s)->cur, (s), (a), (v))
#define AOT_ALWAYS_INLINE static inline

static inline uint8_t aot_r8(sh2 * __restrict c, saturn * __restrict s, uint32_t a)
{
    const uint8_t *p = aot_read_ptr(c, s, a, 1u);
    return p ? p[0] : bus_r8(s, a);
}
static inline uint16_t aot_r16(sh2 * __restrict c, saturn * __restrict s, uint32_t a)
{
    const uint8_t *p = aot_read_ptr(c, s, a & ~1u, 2u);
    if (!p) return bus_r16(s, a);
#if defined(__GNUC__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint16_t v;
    memcpy(&v, p, 2u);
    return __builtin_bswap16(v);
#else
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
#endif
}
static inline uint32_t aot_r32(sh2 * __restrict c, saturn * __restrict s, uint32_t a)
{
    const uint8_t *p = aot_read_ptr(c, s, a & ~3u, 4u);
    if (!p) return bus_r32(s, a);
#if defined(__GNUC__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint32_t v;
    memcpy(&v, p, 4u);
    return __builtin_bswap32(v);
#else
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
#endif
}
static inline void aot_w8(sh2 * __restrict c, saturn * __restrict s, uint32_t a, uint8_t v, uint64_t *tgt)
{
    uint8_t *p = aot_write_ptr(c, s, a, 1u);
    if (p) { sh2_cache_write(c, a, v, 1u); p[0] = v; }
    else { bus_w8(s, a, v); *tgt = 0u; }
}
static inline void aot_w16(sh2 * __restrict c, saturn * __restrict s, uint32_t a, uint16_t v, uint64_t *tgt)
{
    uint8_t *p = aot_write_ptr(c, s, a & ~1u, 2u);
    if (p) {
        sh2_cache_write(c, a & ~1u, v, 2u);
#if defined(__GNUC__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        uint16_t be = __builtin_bswap16(v);
        memcpy(p, &be, 2u);
#else
        p[0] = (uint8_t)(v >> 8);
        p[1] = (uint8_t)v;
#endif
    } else { bus_w16(s, a, v); *tgt = 0u; }
}
static inline void aot_w32(sh2 * __restrict c, saturn * __restrict s, uint32_t a, uint32_t v, uint64_t *tgt)
{
    uint8_t *p = aot_write_ptr(c, s, a & ~3u, 4u);
    if (p) {
        sh2_cache_write(c, a & ~3u, v, 4u);
#if defined(__GNUC__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        uint32_t be = __builtin_bswap32(v);
        memcpy(p, &be, 4u);
#else
        p[0] = (uint8_t)(v >> 24);
        p[1] = (uint8_t)(v >> 16);
        p[2] = (uint8_t)(v >> 8);
        p[3] = (uint8_t)v;
#endif
    } else { bus_w32(s, a, v); *tgt = 0u; }
}
static inline int aot_w8_rem(sh2 * __restrict c, saturn * __restrict s, uint32_t a, uint8_t v)
{
    uint64_t dummy = 1u; aot_w8(c, s, a, v, &dummy); return dummy == 0u;
}
static inline int aot_w16_rem(sh2 * __restrict c, saturn * __restrict s, uint32_t a, uint16_t v)
{
    uint64_t dummy = 1u; aot_w16(c, s, a, v, &dummy); return dummy == 0u;
}
static inline int aot_w32_rem(sh2 * __restrict c, saturn * __restrict s, uint32_t a, uint32_t v)
{
    uint64_t dummy = 1u; aot_w32(c, s, a, v, &dummy); return dummy == 0u;
}
#endif

/* ---- Exact SH-2 complex arithmetic helpers matching sh2_interp.c -------- */

AOT_ALWAYS_INLINE void aot_set_t(sh2 *c, int cond)
{
    if (cond) c->sr |= SR_T; else c->sr &= ~SR_T;
}

static inline void aot_addc(sh2 *c, unsigned n, unsigned m)
{
    uint32_t t0 = c->r[n], t1 = t0 + c->r[m];
    uint32_t res = t1 + ((c->sr & SR_T) ? 1u : 0u);
    aot_set_t(c, t1 < t0 || res < t1);
    c->r[n] = res;
}

static inline void aot_addv(sh2 *c, unsigned n, unsigned m)
{
    int64_t r = (int64_t)(int32_t)c->r[n] + (int64_t)(int32_t)c->r[m];
    c->r[n] = (uint32_t)r;
    aot_set_t(c, r > 2147483647LL || r < -2147483648LL);
}

static inline void aot_subc(sh2 *c, unsigned n, unsigned m)
{
    uint32_t t0 = c->r[n], t1 = t0 - c->r[m];
    uint32_t res = t1 - ((c->sr & SR_T) ? 1u : 0u);
    aot_set_t(c, t0 < t1 || t1 < res);
    c->r[n] = res;
}

static inline void aot_subv(sh2 *c, unsigned n, unsigned m)
{
    int64_t r = (int64_t)(int32_t)c->r[n] - (int64_t)(int32_t)c->r[m];
    c->r[n] = (uint32_t)r;
    aot_set_t(c, r > 2147483647LL || r < -2147483648LL);
}

static inline void aot_negc(sh2 *c, unsigned n, unsigned m)
{
    uint32_t t = 0u - c->r[m];
    uint32_t res = t - ((c->sr & SR_T) ? 1u : 0u);
    aot_set_t(c, 0u < t || t < res);
    c->r[n] = res;
}

/* Local-scalar arithmetic helpers (no `sh2 *c` pointer -> zero alias barrier
 * with slow memory helpers so GCC keeps SH-2 registers in ARM11 registers!). */
AOT_ALWAYS_INLINE void aot_addc_loc(uint32_t *rn, uint32_t rm, uint32_t *srt)
{
    uint32_t t0 = *rn, t1 = t0 + rm;
    uint32_t res = t1 + *srt;
    *srt = (t1 < t0 || res < t1) ? 1u : 0u;
    *rn = res;
}
AOT_ALWAYS_INLINE void aot_addv_loc(uint32_t *rn, uint32_t rm, uint32_t *srt)
{
    int64_t r = (int64_t)(int32_t)(*rn) + (int64_t)(int32_t)rm;
    *rn = (uint32_t)r;
    *srt = (r > 2147483647LL || r < -2147483648LL) ? 1u : 0u;
}
AOT_ALWAYS_INLINE void aot_subc_loc(uint32_t *rn, uint32_t rm, uint32_t *srt)
{
    uint32_t t0 = *rn, t1 = t0 - rm;
    uint32_t res = t1 - *srt;
    *srt = (t0 < t1 || t1 < res) ? 1u : 0u;
    *rn = res;
}
AOT_ALWAYS_INLINE void aot_subv_loc(uint32_t *rn, uint32_t rm, uint32_t *srt)
{
    int64_t r = (int64_t)(int32_t)(*rn) - (int64_t)(int32_t)rm;
    *rn = (uint32_t)r;
    *srt = (r > 2147483647LL || r < -2147483648LL) ? 1u : 0u;
}
AOT_ALWAYS_INLINE void aot_negc_loc(uint32_t *rn, uint32_t rm, uint32_t *srt)
{
    uint32_t t = 0u - rm;
    uint32_t res = t - *srt;
    *srt = (0u < t || t < res) ? 1u : 0u;
    *rn = res;
}
AOT_ALWAYS_INLINE int aot_tas_wh_rem(saturn * __restrict s, uint8_t * __restrict wh,
                                     uint8_t * __restrict st, uint32_t a, uint32_t *srt)
{
    (void)wh; (void)st;
    uint8_t v = aot_r8_wh(s, wh, a);
    *srt = (v == 0u) ? 1u : 0u;
    return aot_w8_wh_rem(s, wh, st, a, (uint8_t)(v | 0x80u));
}

static inline void aot_div0s(sh2 *c, unsigned n, unsigned m)
{
    if (c->r[n] & 0x80000000u) c->sr |= SR_Q; else c->sr &= ~SR_Q;
    if (c->r[m] & 0x80000000u) c->sr |= SR_M; else c->sr &= ~SR_M;
    aot_set_t(c, ((c->r[n] ^ c->r[m]) & 0x80000000u) != 0u);
}

static inline void aot_div1(sh2 *c, unsigned n, unsigned m)
{
    uint32_t tmp0, tmp2 = c->r[m];
    uint8_t old_q = (c->sr & SR_Q) ? 1u : 0u;
    uint8_t M     = (c->sr & SR_M) ? 1u : 0u;
    uint8_t Q     = (c->r[n] & 0x80000000u) ? 1u : 0u;
    uint8_t tmp1;
    c->r[n] = (c->r[n] << 1) | ((c->sr & SR_T) ? 1u : 0u);
    if (!old_q) {
        if (!M) { tmp0 = c->r[n]; c->r[n] -= tmp2; tmp1 = (c->r[n] > tmp0); Q = Q ? (uint8_t)!tmp1 : tmp1; }
        else    { tmp0 = c->r[n]; c->r[n] += tmp2; tmp1 = (c->r[n] < tmp0); Q = Q ? tmp1 : (uint8_t)!tmp1; }
    } else {
        if (!M) { tmp0 = c->r[n]; c->r[n] += tmp2; tmp1 = (c->r[n] < tmp0); Q = Q ? (uint8_t)!tmp1 : tmp1; }
        else    { tmp0 = c->r[n]; c->r[n] -= tmp2; tmp1 = (c->r[n] > tmp0); Q = Q ? tmp1 : (uint8_t)!tmp1; }
    }
    if (Q) c->sr |= SR_Q; else c->sr &= ~SR_Q;
    aot_set_t(c, Q == M);
}

static inline void aot_macl(sh2 *c, saturn *s, unsigned n, unsigned m)
{
    int64_t tn = (int32_t)aot_r32(c, s, c->r[n]); c->r[n] += 4u;
    int64_t tm = (int32_t)aot_r32(c, s, c->r[m]); c->r[m] += 4u;
    int64_t acc = (int64_t)(((uint64_t)c->mach << 32) | c->macl);
    int64_t r = acc + tn * tm;
    if (c->sr & SR_S) {
        if (r >  0x00007FFFFFFFFFFFLL) r =  0x00007FFFFFFFFFFFLL;
        if (r < -0x0000800000000000LL) r = -0x0000800000000000LL;
    }
    c->mach = (uint32_t)((uint64_t)r >> 32);
    c->macl = (uint32_t)r;
}

static inline void aot_macw(sh2 *c, saturn *s, unsigned n, unsigned m)
{
    int32_t tn = (int16_t)aot_r16(c, s, c->r[n]); c->r[n] += 2u;
    int32_t tm = (int16_t)aot_r16(c, s, c->r[m]); c->r[m] += 2u;
    int32_t prod = tn * tm;
    if (c->sr & SR_S) {
        int64_t r = (int64_t)(int32_t)c->macl + prod;
        if (r > 2147483647LL)  { r = 2147483647LL;  c->mach |= 1u; }
        if (r < -2147483648LL) { r = -2147483648LL; c->mach |= 1u; }
        c->macl = (uint32_t)r;
    } else {
        int64_t acc = (int64_t)(((uint64_t)c->mach << 32) | c->macl);
        acc += prod;
        c->mach = (uint32_t)((uint64_t)acc >> 32);
        c->macl = (uint32_t)acc;
    }
}

static inline void aot_tas(sh2 *c, saturn *s, unsigned n, uint64_t *tgt)
{
    uint8_t v = aot_r8(c, s, c->r[n]);
    aot_set_t(c, v == 0u);
    aot_w8(c, s, c->r[n], (uint8_t)(v | 0x80u), tgt);
}

static inline int aot_tas_rem(sh2 *c, saturn *s, unsigned n)
{
    uint8_t v = aot_r8(c, s, c->r[n]);
    aot_set_t(c, v == 0u);
    return aot_w8_rem(c, s, c->r[n], (uint8_t)(v | 0x80u));
}

/* Fast inline check: does WRAM-H address `a` contain `rts; nop` (0x000B 0x0009)?
 * Used by fast-blocks AOT to eliminate cross-chunk dispatch on empty callbacks. */
static inline int aot_is_rts_nop(const saturn *s, uint32_t a)
{
    if ((a & 0xC6000001u) != 0x06000000u) return 0;
    uint32_t o = a & (WRAM_H_SIZE - 1u);
    if (o > WRAM_H_SIZE - 4u) return 0;
    return s->wram_h[o] == 0x00u && s->wram_h[o + 1u] == 0x0Bu &&
           s->wram_h[o + 2u] == 0x00u && s->wram_h[o + 3u] == 0x09u;
}

/* Side-effect-free polling addresses whose observed value cannot change within
 * a single SH-2 scheduler slice (no other CPU or device advances mid-slice):
 *   - WRAM-H / WRAM-L (cached or uncached)
 *   - SH-2 FTCSR (0xFFFFFE11, write-to-clear input-capture flag)
 *   - VDP2 TVSTAT (0x05F80004, changes only on H-Blank/V-Blank edges)
 *   - VDP1 EDSR (0x05D00010, changes only in vdp1_tick between slices)
 *   - SMPC SF (0x00100063, changes only in smpc_tick between slices)
 *   - SCU DMA status (0x05FE007C) */
static inline int aot_is_pure_poll_addr(uint32_t a)
{
    if ((a & 0xC6000000u) == 0x06000000u) return 1; /* WRAM-H */
    if ((a & 0xC7F00000u) == 0x00200000u) return 1; /* WRAM-L */
    if (a == 0xFFFFFE11u) return 1;                 /* SH-2 FTCSR */
    uint32_t top = a >> 29;
    if (top <= 1u) {
        uint32_t b = a & 0x07FFFFFFu;
        if (b == 0x05F80004u || b == 0x05D00010u ||
            b == 0x00100063u || b == 0x05FE007Cu)
            return 1;
    }
    return 0;
}

#endif /* SH2_AOT_H */
