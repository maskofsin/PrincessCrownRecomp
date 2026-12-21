/* sh2_aot.c — Clean-room AOT module registry, SMC chunk verifier, and dispatcher. */
#include "sh2_aot.h"
#include <stdlib.h>

static const sh2_aot_module *g_mods[SH2_AOT_MAX_MODULES];
static uint32_t              g_nmods = 0;
static int                   g_aot_on = -1;
static int                   g_aot_diag = -1;
static int                   g_aot_range_init = 0;
static uint32_t              g_aot_lo = 0, g_aot_hi = 0xFFFFFFFFu;

typedef struct { uint32_t key; uint64_t count; } aot_diag_slot;
static aot_diag_slot g_diag_uncomp[64];
static aot_diag_slot g_diag_dirty[64];
static aot_diag_slot g_diag_ret0[64];

static inline int module_lookup(const sh2_aot_module *m, uint32_t b,
                                sh2_aot_chunk_fn *out_cfn, sh2_aot_fn *out_fn)
{
    if (m->chunk_fns) {
        uint32_t ci = (b >> SH2_AOT_CHUNK_SHIFT) - m->chunk_base;
        sh2_aot_chunk_fn cfn = (ci < m->num_checks) ? m->chunk_fns[ci] : NULL;
        *out_cfn = cfn;
        *out_fn  = NULL;
        return cfn != NULL;
    }
    sh2_aot_fn fn = m->dispatch[(b - m->base) >> 1];
    *out_cfn = NULL;
    *out_fn  = fn;
    return fn != NULL;
}

static inline int module_has_entry(const sh2_aot_module *m, uint32_t b, uint32_t ci,
                                   const sh2_aot_block_check *chk)
{
    if (m->chunk_fns) {
        if (!m->chunk_fns[ci]) return 0;
        uint32_t wi = (b & 0xFFu) >> 1;
        return (chk->code_words_mask[wi >> 5] & (1u << (wi & 31u))) != 0u;
    }
    return m->dispatch[(b - m->base) >> 1] != NULL;
}

static void diag_bump(aot_diag_slot *tbl, uint32_t key)
{
#ifdef SATURN_3DS_FAST
    (void)tbl; (void)key;
    return;
#else
    if (g_aot_diag < 0) g_aot_diag = getenv("SATURN_AOT_DIAG") != NULL;
    if (!g_aot_diag) return;
    for (int i = 0; i < 64; i++) {
        if (tbl[i].key == key && tbl[i].count) { tbl[i].count++; return; }
        if (tbl[i].count == 0) { tbl[i].key = key; tbl[i].count = 1; return; }
    }
#endif
}

void sh2_aot_register(const sh2_aot_module *mod)
{
    if (!mod || g_nmods >= SH2_AOT_MAX_MODULES) return;
    g_mods[g_nmods++] = mod;
}

int sh2_aot_enabled(void)
{
    if (g_aot_on < 0) {
        const char *e = getenv("SATURN_AOT");
        if (e && e[0] == '0' && e[1] == '\0') g_aot_on = 0;
        else g_aot_on = (g_nmods > 0) ? 1 : 0;
    }
    return g_aot_on;
}

int sh2_aot_num_modules(void)
{
    return (int)g_nmods;
}

static uint64_t hash_live_code_words(const uint8_t *chunk_ptr, const uint32_t mask[4])
{
    uint64_t h = 14695981039346656037ULL;
    for (unsigned g = 0; g < 4u; g++) {
        uint32_t m = mask[g];
        while (m) {
            unsigned bit = (unsigned)__builtin_ctz(m);
            unsigned wi = g * 32u + bit;
            uint32_t off = wi * 2u;
            h ^= (uint64_t)chunk_ptr[off];
            h *= 1099511628211ULL;
            h ^= (uint64_t)chunk_ptr[off + 1u];
            h *= 1099511628211ULL;
            m &= m - 1u;
        }
    }
    return h;
}

int sh2_aot_pc_in_module(uint32_t pc)
{
    uint32_t top = pc >> 29;
    uint32_t b;
    if (top > 1u) return 0;
    b = pc & 0x07FFFFFFu;
    if (b >= 0x06000000u)
        b = 0x06000000u | ((b - 0x06000000u) & (WRAM_H_SIZE - 1u));
    else if (b >= 0x00200000u && b < 0x00300000u)
        b = 0x00200000u | ((b - 0x00200000u) & (WRAM_L_SIZE - 1u));
    else
        return 0;
    for (uint32_t i = 0; i < g_nmods; i++) {
        const sh2_aot_module *m = g_mods[i];
        if (b >= m->base && b < m->base + m->size) return 1;
    }
    return 0;
}

/* Verify or lookup the registered AOT module matching live WRAM at canonical
 * address `b`. Returns module index (0..g_nmods-1), or -1 if no module matches. */
static int verify_chunk(saturn *s, uint32_t b, int is_high)
{
    uint32_t off = is_high ? ((b - 0x06000000u) & (WRAM_H_SIZE - 1u))
                           : ((b - 0x00200000u) & (WRAM_L_SIZE - 1u));
    uint32_t chunk = off >> SH2_AOT_CHUNK_SHIFT;
    uint8_t *state_arr = is_high ? s->aot_wram_h_state : s->aot_wram_l_state;
    uint8_t st = state_arr[chunk];
    if (st != 0) {
        if (st == 0xFFu) return -1;
        return (int)(st - 1u);
    }

    const uint8_t *base_mem = is_high ? s->wram_h : s->wram_l;
    const uint8_t *chunk_ptr = base_mem + (chunk << SH2_AOT_CHUNK_SHIFT);
    uint32_t abs_chunk = (is_high ? 0x06000000u : 0x00200000u) >> SH2_AOT_CHUNK_SHIFT;
    abs_chunk += chunk;

    int fallback_match = -1;
    for (uint32_t i = 0; i < g_nmods; i++) {
        const sh2_aot_module *m = g_mods[i];
        if (b < m->base || b >= m->base + m->size) continue;
        if (abs_chunk < m->chunk_base) continue;
        uint32_t ci = abs_chunk - m->chunk_base;
        if (ci >= m->num_checks) continue;
        const sh2_aot_block_check *chk = &m->checks[ci];
        if ((chk->code_words_mask[0] | chk->code_words_mask[1] |
             chk->code_words_mask[2] | chk->code_words_mask[3]) == 0u) {
            continue;
        }
        uint64_t live_h = hash_live_code_words(chunk_ptr, chk->code_words_mask);
        if (live_h == chk->hash) {
            if (module_has_entry(m, b, ci, chk)) {
                state_arr[chunk] = (uint8_t)(i + 1u);
                return (int)i;
            }
            if (fallback_match < 0) fallback_match = (int)i;
        }
    }
    if (fallback_match >= 0) {
        state_arr[chunk] = (uint8_t)(fallback_match + 1);
        return fallback_match;
    }
    state_arr[chunk] = 0xFFu;
    return -1;
}

int sh2_aot_try_run(sh2 *c, uint64_t target, uint64_t *done)
{
#ifdef SATURN_3DS_FAST
    if (!g_nmods) return 0;
#else
    if (!sh2_aot_enabled()) return 0;
    if (!g_aot_range_init) {
        const char *elo = getenv("SATURN_AOT_LO");
        const char *ehi = getenv("SATURN_AOT_HI");
        if (elo) g_aot_lo = (uint32_t)strtoul(elo, NULL, 0);
        if (ehi) g_aot_hi = (uint32_t)strtoul(ehi, NULL, 0);
        g_aot_range_init = 1;
    }
#endif

    saturn *s = c->sys;
    s->cur = c;
    uint32_t pc = c->pc;
    uint32_t top = pc >> 29;
    uint32_t b;
    int is_high;

    if (top > 1u || (pc & 1u)) return 0;
    b = pc & 0x07FFFFFFu;
#ifndef SATURN_3DS_FAST
    if (b < g_aot_lo || b >= g_aot_hi) return 0;
#endif
    if (b >= 0x06000000u) {
        b = 0x06000000u | ((b - 0x06000000u) & (WRAM_H_SIZE - 1u));
        is_high = 1;
    } else if (b >= 0x00200000u && b < 0x00300000u) {
        b = 0x00200000u | ((b - 0x00200000u) & (WRAM_L_SIZE - 1u));
        is_high = 0;
    } else {
        return 0;
    }

    int mi = verify_chunk(s, b, is_high);
    if (mi < 0) {
        if (sh2_aot_pc_in_module(pc)) {
            s->aot_miss_dirty++;
            diag_bump(g_diag_dirty, b & ~0xFFu);
        }
        return 0;
    }

    const sh2_aot_module *m = g_mods[mi];
    if (b < m->base || b >= m->base + m->size) return 0;

    sh2_aot_chunk_fn cfn = NULL;
    sh2_aot_fn       fn  = NULL;
    if (!module_lookup(m, b, &cfn, &fn) && g_nmods > 1u) {
        /* Another overlay at the same base may also match this chunk and cover b. */
        uint32_t off = is_high ? ((b - 0x06000000u) & (WRAM_H_SIZE - 1u))
                               : ((b - 0x00200000u) & (WRAM_L_SIZE - 1u));
        uint8_t *state_arr = is_high ? s->aot_wram_h_state : s->aot_wram_l_state;
        state_arr[off >> SH2_AOT_CHUNK_SHIFT] = 0;
        mi = verify_chunk(s, b, is_high);
        if (mi >= 0) {
            m = g_mods[mi];
            if (b >= m->base && b < m->base + m->size)
                module_lookup(m, b, &cfn, &fn);
        }
    }
    if (!cfn && !fn) {
        s->aot_miss_uncompiled++;
        s->aot_game_interp++;
        diag_bump(g_diag_uncomp, b);
        return 0;
    }

    uint64_t initial_done = *done;
    uint32_t chunk_done = 0u;
    int cur_mi = mi;
    uint32_t m_base  = m->base;
    uint32_t m_end   = m->base + m->size;
    uint32_t m_cbase = m->chunk_base;
    uint32_t m_nchk  = m->num_checks;
    const sh2_aot_chunk_fn *m_cfns = m->chunk_fns;
    const uint8_t *wram_h_st = s->aot_wram_h_state;
    for (;;) {
        int ok;
        if (__builtin_expect(cfn != NULL, 1)) {
            uint32_t rem = (target > c->cycles) ? (uint32_t)(target - c->cycles) : 1u;
            int ret = cfn(c, s, rem);
            chunk_done += (uint32_t)ret >> 2;
            ok = ret & 3;
        } else {
            ok = fn(c, s, target, done);
        }
        /* ok == 0: needs interpreter (SR/system op); ok == 2: MMIO store or
         * idle-fold yield (return immediately to scheduler / IRQ check). */
        if (ok != 1 || c->cycles >= target) {
            *done += chunk_done;
            uint64_t total_ran = *done - initial_done;
            if (total_ran > 0) {
                s->aot_retired += total_ran;
                return 1;
            }
            if (!ok) {
                s->aot_game_interp++;
                diag_bump(g_diag_ret0, b);
            }
            return ok != 0;
        }

        /* Direct AOT-to-AOT chunk chaining while within the current slice and
         * no MMIO store or SR change occurred (IRQ state is invariant). */
        pc = c->pc;
        if (__builtin_expect((pc & 0xC6000001u) == 0x06000000u, 1)) {
            uint32_t off = pc & (WRAM_H_SIZE - 1u);
            b = 0x06000000u | off;
#ifndef SATURN_3DS_FAST
            if (__builtin_expect(b < g_aot_lo || b >= g_aot_hi, 0)) break;
#endif
            uint8_t st = wram_h_st[off >> SH2_AOT_CHUNK_SHIFT];
            if (__builtin_expect(st != 0u && st != 0xFFu, 1)) {
                mi = (int)(st - 1u);
            } else {
                mi = verify_chunk(s, b, 1);
                if (mi < 0) break;
            }
        } else {
            top = pc >> 29;
            if (top > 1u || (pc & 1u)) break;
            b = pc & 0x07FFFFFFu;
#ifndef SATURN_3DS_FAST
            if (b < g_aot_lo || b >= g_aot_hi) break;
#endif
            if (b >= 0x00200000u && b < 0x00300000u) {
                uint32_t off = (b - 0x00200000u) & (WRAM_L_SIZE - 1u);
                b = 0x00200000u | off;
                uint8_t st = s->aot_wram_l_state[off >> SH2_AOT_CHUNK_SHIFT];
                if (st != 0u && st != 0xFFu) mi = (int)(st - 1u);
                else { mi = verify_chunk(s, b, 0); if (mi < 0) break; }
            } else {
                break;
            }
        }
        if (__builtin_expect(mi != cur_mi, 0)) {
            cur_mi  = mi;
            m       = g_mods[mi];
            m_base  = m->base;
            m_end   = m->base + m->size;
            m_cbase = m->chunk_base;
            m_nchk  = m->num_checks;
            m_cfns  = m->chunk_fns;
        }
        if (__builtin_expect(b < m_base || b >= m_end, 0)) break;
        if (__builtin_expect(m_cfns != NULL, 1)) {
            uint32_t ci = (b >> SH2_AOT_CHUNK_SHIFT) - m_cbase;
            cfn = (ci < m_nchk) ? m_cfns[ci] : NULL;
            fn  = NULL;
            if (!cfn) break;
        } else {
            cfn = NULL;
            fn  = m->dispatch[(b - m_base) >> 1];
            if (!fn) break;
        }
    }

    {
        *done += chunk_done;
        uint64_t total_ran = *done - initial_done;
        if (total_ran > 0) {
            s->aot_retired += total_ran;
            return 1;
        }
    }
    return 0;
}

void sh2_aot_report(const saturn *s, FILE *out)
{
    if (!out) out = stdout;
    uint64_t total_game = s->aot_retired + s->aot_game_interp;
    uint64_t total_all  = s->aot_retired + s->fastpath_hits + s->slowpath_hits;
    fprintf(out, "AOT recomp:  %u module(s) registered, enabled=%d\n",
            (unsigned)g_nmods, sh2_aot_enabled());
    fprintf(out, "AOT retired: %llu native insns (%.2f%% of total, %.2f%% of verified-module insns; mod-fallback=%llu, uncompiled-pc=%llu, non-module-wram=%llu)\n",
            (unsigned long long)s->aot_retired,
            total_all  ? (100.0 * (double)s->aot_retired / (double)total_all)  : 0.0,
            total_game ? (100.0 * (double)s->aot_retired / (double)total_game) : 0.0,
            (unsigned long long)s->aot_game_interp,
            (unsigned long long)s->aot_miss_uncompiled,
            (unsigned long long)s->aot_miss_dirty);
    if (g_aot_diag > 0) {
        const char *names[3] = { "uncompiled-pc", "dirty-chunk", "ret0-pc" };
        aot_diag_slot *tbls[3] = { g_diag_uncomp, g_diag_dirty, g_diag_ret0 };
        for (int t = 0; t < 3; t++) {
            fprintf(out, "AOT diag [%s]:", names[t]);
            int shown = 0;
            for (int r = 0; r < 12; r++) {
                int best = -1;
                for (int i = 0; i < 64; i++) {
                    if (tbls[t][i].count && (best < 0 || tbls[t][i].count > tbls[t][best].count))
                        best = i;
                }
                if (best < 0) break;
                fprintf(out, " %08X=%llu", tbls[t][best].key, (unsigned long long)tbls[t][best].count);
                tbls[t][best].count = 0;
                shown++;
            }
            if (!shown) fprintf(out, " (none)");
            fputc('\n', out);
        }
    }
}

/* ---- Out-of-line slow paths for compact ARM11 AOT codegen -------------- */

void aot_cache_write_slow(sh2 *c, uint32_t a, uint32_t v, unsigned size)
{
    sh2_cache_write(c, a, v, size);
}

uint8_t aot_r8_slow(saturn *s, uint32_t a)
{
    if (a == 0xFFFFFE11u) {
        sh2 *c = s->cur ? s->cur : &s->master;
        return c->onchip[0x11u];
    }
#ifndef SATURN_3DS_FAST
    if (s->rrange_hi) return bus_r8(s, a);
#endif
    if (__builtin_expect((a >> 29) < 2u, 1)) {
        uint32_t b = a & 0x07FFFFFFu;
        if (b >= 0x00200000u && b < 0x00300000u)
            return s->wram_l[(b - 0x00200000u) & (WRAM_L_SIZE - 1u)];
        if (b >= 0x05E00000u && b < 0x05F00000u)
            return s->vdp2_vram[(b - 0x05E00000u) & (VDP2_VRAM_SZ - 1u)];
        if (b >= 0x05C00000u && b < 0x05C80000u)
            return s->vdp1_vram[b - 0x05C00000u];
        if (b < 0x00100000u)
            return s->bios[b & (BIOS_SIZE - 1u)];
    }
    return bus_r8(s, a);
}

uint16_t aot_r16_slow(saturn *s, uint32_t a)
{
#ifndef SATURN_3DS_FAST
    if (s->rrange_hi) return bus_r16(s, a);
#endif
    if (__builtin_expect((a >> 29) < 2u, 1)) {
        uint32_t b = a & 0x07FFFFFEu;
        const uint8_t *p = NULL;
        if (b >= 0x00200000u && b < 0x00300000u)
            p = &s->wram_l[(b - 0x00200000u) & (WRAM_L_SIZE - 2u)];
        else if (b >= 0x05E00000u && b < 0x05F00000u)
            p = &s->vdp2_vram[(b - 0x05E00000u) & (VDP2_VRAM_SZ - 2u)];
        else if (b >= 0x05C00000u && b < 0x05C80000u)
            p = &s->vdp1_vram[b - 0x05C00000u];
        else if (b < 0x00100000u)
            p = &s->bios[b & (BIOS_SIZE - 2u)];
        if (p) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            uint16_t v; memcpy(&v, p, 2u); return __builtin_bswap16(v);
#else
            return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
#endif
        }
    }
    return bus_r16(s, a);
}

uint32_t aot_r32_slow(saturn *s, uint32_t a)
{
#ifndef SATURN_3DS_FAST
    if (s->rrange_hi) return bus_r32(s, a);
#endif
    if (__builtin_expect((a >> 29) < 2u, 1)) {
        uint32_t b = a & 0x07FFFFFCu;
        const uint8_t *p = NULL;
        if (b >= 0x00200000u && b < 0x00300000u)
            p = &s->wram_l[(b - 0x00200000u) & (WRAM_L_SIZE - 4u)];
        else if (b >= 0x05E00000u && b < 0x05F00000u)
            p = &s->vdp2_vram[(b - 0x05E00000u) & (VDP2_VRAM_SZ - 4u)];
        else if (b >= 0x05C00000u && b < 0x05C80000u)
            p = &s->vdp1_vram[b - 0x05C00000u];
        else if (b < 0x00100000u)
            p = &s->bios[b & (BIOS_SIZE - 4u)];
        if (p) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            uint32_t v; memcpy(&v, p, 4u); return __builtin_bswap32(v);
#else
            return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                   ((uint32_t)p[2] << 8) | p[3];
#endif
        }
    }
    return bus_r32(s, a);
}

void aot_w8_slow(sh2 *c, saturn *s, uint32_t a, uint8_t v, uint64_t *tgt)
{
    uint8_t *p = aot_write_ptr(c, s, a, 1u);
    if (p) { sh2_cache_write(c, a, v, 1u); p[0] = v; }
    else   { bus_w8(s, a, v); *tgt = 0u; }
}

void aot_w16_slow(sh2 *c, saturn *s, uint32_t a, uint16_t v, uint64_t *tgt)
{
    uint8_t *p = aot_write_ptr(c, s, a & ~1u, 2u);
    if (p) {
        sh2_cache_write(c, a & ~1u, v, 2u);
        p[0] = (uint8_t)(v >> 8);
        p[1] = (uint8_t)v;
    } else { bus_w16(s, a, v); *tgt = 0u; }
}

void aot_w32_slow(sh2 *c, saturn *s, uint32_t a, uint32_t v, uint64_t *tgt)
{
    uint8_t *p = aot_write_ptr(c, s, a & ~3u, 4u);
    if (p) {
        sh2_cache_write(c, a & ~3u, v, 4u);
        p[0] = (uint8_t)(v >> 24);
        p[1] = (uint8_t)(v >> 16);
        p[2] = (uint8_t)(v >> 8);
        p[3] = (uint8_t)v;
    } else { bus_w32(s, a, v); *tgt = 0u; }
}

int aot_w8_rem_slow(saturn *s, uint32_t a, uint8_t v)
{
    sh2 *c = s->cur ? s->cur : &s->master;
#ifndef SATURN_3DS_FAST
    if (s->wrange_hi || s->wwatch_addr || s->prot_hi) { bus_w8(s, a, v); return 1; }
#endif
    uint32_t top = a >> 29;
    if (__builtin_expect(top < 2u, 1)) {
        uint32_t b = a & 0x07FFFFFFu;
        if (b >= 0x05E00000u && b < 0x05F00000u) {
            uint32_t o = (b - 0x05E00000u) & (VDP2_VRAM_SZ - 1u);
            if (top == 0u) sh2_cache_write(c, a, v, 1u);
            s->vdp2_vram[o] = v;
            s->vdp2_vram_epoch++;
            vdp2_mark_dirty_4k(o);
            return 0;
        }
        if (b >= 0x05C00000u && b < 0x05C80000u) {
            uint32_t o = b - 0x05C00000u;
            if (top == 0u) sh2_cache_write(c, a, v, 1u);
            s->vdp1_vram[o] = v;
            vdp1_mark_vram_dirty_4k(o);
            return 0;
        }
        if (b >= 0x00200000u && b < 0x00300000u) {
            uint32_t o = (b - 0x00200000u) & (WRAM_L_SIZE - 1u);
            if (top == 0u) sh2_cache_write(c, a, v, 1u);
            sh2_aot_invalidate_wram_l(s, o, 1u);
            s->wram_l[o] = v;
            return 0;
        }
        if (b >= 0x05F00000u && b < 0x05F80000u) {
            if (top == 0u) sh2_cache_write(c, a, v, 1u);
            s->cram[(b - 0x05F00000u) & (CRAM_SIZE - 1u)] = v;
            s->cram_epoch++;
            return 0;
        }
        if (b >= 0x06000000u) {
            uint32_t o = (b - 0x06000000u) & (WRAM_H_SIZE - 1u);
            if (top == 0u) sh2_cache_write(c, a, v, 1u);
            sh2_aot_invalidate_wram_h(s, o, 1u);
            s->wram_h[o] = v;
            return 0;
        }
    }
    bus_w8(s, a, v);
    return 1;
}

int aot_w16_rem_slow(saturn *s, uint32_t a, uint16_t v)
{
    sh2 *c = s->cur ? s->cur : &s->master;
#ifndef SATURN_3DS_FAST
    if (s->wrange_hi || s->wwatch_addr || s->prot_hi) { bus_w16(s, a, v); return 1; }
#endif
    uint32_t top = a >> 29;
    if (__builtin_expect(top < 2u, 1)) {
        uint32_t b = a & 0x07FFFFFEu;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        uint16_t be = __builtin_bswap16(v);
        #define AOT_ST16(ptr_) memcpy((ptr_), &be, 2u)
#else
        #define AOT_ST16(ptr_) do { (ptr_)[0] = (uint8_t)(v >> 8); (ptr_)[1] = (uint8_t)v; } while (0)
#endif
        if (b >= 0x05E00000u && b < 0x05F00000u) {
            uint32_t o = (b - 0x05E00000u) & (VDP2_VRAM_SZ - 2u);
            if (top == 0u) sh2_cache_write(c, a & ~1u, v, 2u);
            AOT_ST16(&s->vdp2_vram[o]);
            s->vdp2_vram_epoch++;
            vdp2_mark_dirty_4k(o);
            return 0;
        }
        if (b >= 0x05C00000u && b < 0x05C80000u) {
            uint32_t o = b - 0x05C00000u;
            if (top == 0u) sh2_cache_write(c, a & ~1u, v, 2u);
            AOT_ST16(&s->vdp1_vram[o]);
            vdp1_mark_vram_dirty_4k(o);
            return 0;
        }
        if (b >= 0x00200000u && b < 0x00300000u) {
            uint32_t o = (b - 0x00200000u) & (WRAM_L_SIZE - 2u);
            if (top == 0u) sh2_cache_write(c, a & ~1u, v, 2u);
            sh2_aot_invalidate_wram_l(s, o, 2u);
            AOT_ST16(&s->wram_l[o]);
            return 0;
        }
        if (b >= 0x05F00000u && b < 0x05F80000u) {
            if (top == 0u) sh2_cache_write(c, a & ~1u, v, 2u);
            AOT_ST16(&s->cram[(b - 0x05F00000u) & (CRAM_SIZE - 2u)]);
            s->cram_epoch++;
            return 0;
        }
        if (b >= 0x06000000u) {
            uint32_t o = (b - 0x06000000u) & (WRAM_H_SIZE - 2u);
            if (top == 0u) sh2_cache_write(c, a & ~1u, v, 2u);
            sh2_aot_invalidate_wram_h(s, o, 2u);
            AOT_ST16(&s->wram_h[o]);
            return 0;
        }
        #undef AOT_ST16
    }
    bus_w16(s, a, v);
    return 1;
}

int aot_w32_rem_slow(saturn *s, uint32_t a, uint32_t v)
{
    sh2 *c = s->cur ? s->cur : &s->master;
#ifndef SATURN_3DS_FAST
    if (s->wrange_hi || s->wwatch_addr || s->prot_hi) { bus_w32(s, a, v); return 1; }
#endif
    uint32_t top = a >> 29;
    if (__builtin_expect(top < 2u, 1)) {
        uint32_t b = a & 0x07FFFFFCu;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        uint32_t be = __builtin_bswap32(v);
        #define AOT_ST32(ptr_) memcpy((ptr_), &be, 4u)
#else
        #define AOT_ST32(ptr_) do { (ptr_)[0] = (uint8_t)(v >> 24); (ptr_)[1] = (uint8_t)(v >> 16); (ptr_)[2] = (uint8_t)(v >> 8); (ptr_)[3] = (uint8_t)v; } while (0)
#endif
        if (b >= 0x05E00000u && b < 0x05F00000u) {
            uint32_t o = (b - 0x05E00000u) & (VDP2_VRAM_SZ - 4u);
            if (top == 0u) sh2_cache_write(c, a & ~3u, v, 4u);
            AOT_ST32(&s->vdp2_vram[o]);
            s->vdp2_vram_epoch++;
            vdp2_mark_dirty_4k(o);
            return 0;
        }
        if (b >= 0x05C00000u && b < 0x05C80000u) {
            uint32_t o = b - 0x05C00000u;
            if (top == 0u) sh2_cache_write(c, a & ~3u, v, 4u);
            AOT_ST32(&s->vdp1_vram[o]);
            vdp1_mark_vram_dirty_4k(o);
            return 0;
        }
        if (b >= 0x00200000u && b < 0x00300000u) {
            uint32_t o = (b - 0x00200000u) & (WRAM_L_SIZE - 4u);
            if (top == 0u) sh2_cache_write(c, a & ~3u, v, 4u);
            sh2_aot_invalidate_wram_l(s, o, 4u);
            AOT_ST32(&s->wram_l[o]);
            return 0;
        }
        if (b >= 0x05F00000u && b < 0x05F80000u) {
            if (top == 0u) sh2_cache_write(c, a & ~3u, v, 4u);
            AOT_ST32(&s->cram[(b - 0x05F00000u) & (CRAM_SIZE - 4u)]);
            s->cram_epoch++;
            return 0;
        }
        if (b >= 0x06000000u) {
            uint32_t o = (b - 0x06000000u) & (WRAM_H_SIZE - 4u);
            if (top == 0u) sh2_cache_write(c, a & ~3u, v, 4u);
            sh2_aot_invalidate_wram_h(s, o, 4u);
            AOT_ST32(&s->wram_h[o]);
            return 0;
        }
        #undef AOT_ST32
    }
    bus_w32(s, a, v);
    return 1;
}
