/* frontend_3ds.c — New Nintendo 3DS / New 2DS LL frontend for SaturnRecomp.
 *
 * Uses libctru + citro3d/citro2d + ndsp to run the Saturn runtime and
 * Princess Crown AOT C modules natively on ARM11 (New 3DS 804 MHz mode).
 *
 * SD card layout (default):
 *   sdmc:/3ds/PrincessCrownRecomp/game.toml
 *   sdmc:/3ds/PrincessCrownRecomp/bios.bin
 *   sdmc:/3ds/PrincessCrownRecomp/rom/<your-disc>.cue  (plus track .bin files)
 */
#include "saturn.h"
#include "savestate.h"
#include "sh2_aot.h"
#include "disc.h"
#include "game_config.h"

#include <3ds.h>
#include <citro3d.h>
#include <citro2d.h>

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <stdbool.h>

/* ---- Zero-overhead RAM-buffered telemetry log (flushed at boot & exit) -- */
#define LOG_BUF_CAP 32768
static char   g_log_buf[LOG_BUF_CAP];
static size_t g_log_len;
static char   g_log_path[560] = "sdmc:/3ds/PrincessCrownRecomp/pcrown_3ds.log";

static void log3ds(const char *fmt, ...)
{
    if (g_log_len >= LOG_BUF_CAP - 128) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(g_log_buf + g_log_len, LOG_BUF_CAP - g_log_len, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t add = (size_t)n;
        if (g_log_len + add >= LOG_BUF_CAP) g_log_len = LOG_BUF_CAP - 1;
        else g_log_len += add;
    }
}

static void log3ds_flush(int truncate_first)
{
    if (!g_log_path[0] || !g_log_len) return;
    FILE *f = fopen(g_log_path, truncate_first ? "wb" : "ab");
    if (f) {
        fwrite(g_log_buf, 1, g_log_len, f);
        fclose(f);
        g_log_len = 0;
    }
}

/* Reserve 1 MiB main thread stack (default 3DS stack is only 32 KiB). */
u32 __stacksize__ = 1024 * 1024;

void bios_hle_install(saturn *s);
int  bios_rom_load(saturn *s, const char *path, char *err, size_t errsz);
void bios_reset_vector(saturn *s, uint32_t *pc, uint32_t *sp);

#define DEFAULT_TOML_PATH "sdmc:/3ds/PrincessCrownRecomp/game.toml"
#define TEX_W             512
#define TEX_H             256
#define MAX_FRAME_W       704
#define MAX_FRAME_H       512

#define AUDIO_NBUFS       8
#define AUDIO_BUF_FRAMES  1024
#define AUDIO_RATE        44100.0f

#define TRANSFER_FLAGS \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) | \
     GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

static inline double ticks_to_ms(u64 ticks)
{
    return (double)ticks * 1000.0 / (double)SYSCLOCK_ARM11;
}

/* Pack ARGB8888 (0xFFRRGGBB) from vdp2_render into linear 512x256 RGB565.
 * If Saturn outputs hi-res (>512 wide) or interlaced (>256 tall), decimate 2:1. */
static void pack_frame_rgb565(const uint32_t *src, int sw, int sh,
                              uint16_t *dst, int *out_w, int *out_h)
{
    int sx_step = (sw > TEX_W) ? 2 : 1;
    int sy_step = (sh > TEX_H) ? 2 : 1;
    int dw = sw / sx_step;
    int dh = sh / sy_step;
    if (dw > TEX_W) dw = TEX_W;
    if (dh > TEX_H) dh = TEX_H;
    if (dw <= 0) dw = 320;
    if (dh <= 0) dh = 224;

    for (int y = 0; y < dh; y++) {
        const uint32_t *srow = src + (size_t)(y * sy_step) * (size_t)sw;
        uint16_t *drow = dst + (size_t)y * TEX_W;
        if (sx_step == 1) {
            for (int x = 0; x < dw; x++) {
                uint32_t p = srow[x];
                drow[x] = (uint16_t)(((p >> 8) & 0xF800u) |
                                     ((p >> 5) & 0x07E0u) |
                                     ((p >> 3) & 0x001Fu));
            }
        } else {
            for (int x = 0; x < dw; x++) {
                uint32_t p = srow[x * 2];
                drow[x] = (uint16_t)(((p >> 8) & 0xF800u) |
                                     ((p >> 5) & 0x07E0u) |
                                     ((p >> 3) & 0x001Fu));
            }
        }
    }
    *out_w = dw;
    *out_h = dh;
}

/* ---- New 3DS Core 2 emulation worker + Core 1 VDP2 work-steal helper --- */
typedef struct {
    saturn     *s;
    volatile int quit;
    double      last_emu_ms;
    LightEvent  ev_start;
    LightEvent  ev_done;
    Thread      thread;
    int         active;
} emu_worker_3ds;

typedef struct {
    saturn     *snap;
    uint16_t   *tex_rgb565;
    int         req_w, req_h;
    int         is_c1;
    volatile int quit;
    volatile int next_y;
    volatile int *shared_next_y;
    volatile int rows_last;
    LightEvent  ev_start;
    LightEvent  ev_done;
    Thread      thread;
    int         active;
} vdp2_worker_3ds;

typedef struct {
    volatile int  quit;
    volatile int  vdp1_req;    /* 1 = Core 2 kicked Frame N+1 VDP1 (highest priority!) */
    double        last_ms;
    LightEvent    ev_wake;     /* single wake event for VDP1, VDP2, or quit */
    LightEvent    ev_done;     /* signaled when Frame N+1 VDP1 finishes */
    Thread        thread;
    int           active;
    /* Preemptive dual-role Core 3: helps Core 0+1 steal Frame N VDP2 strips
     * immediately during V-Blank, preempts in <0.15ms when Core 2 kicks Frame
     * N+1 VDP1, and immediately resumes VDP2 helping once VDP1 finishes!
     * Lock-free 5-state machine: 0=IDLE, 1=AVAIL, 2=RUNNING, 3=DONE, 4=CLOSING. */
    volatile int  vdp2_state;
    LightEvent    ev_vdp2_done;
    saturn       *vdp2_snap;
    uint16_t     *vdp2_tex;
    int           vdp2_w;
    int           vdp2_h;
    volatile int *vdp2_ny;
    volatile int  vdp2_rows_last;
} vdp1_worker_3ds;

static void vdp1_worker_main(void *arg)
{
    vdp1_worker_3ds *w = (vdp1_worker_3ds *)arg;
    for (;;) {
        if (__sync_bool_compare_and_swap(&w->vdp1_req, 1, 0)) {
            u64 t0 = svcGetSystemTick();
            vdp1_3ds_async_run_job();
            w->last_ms = ticks_to_ms(svcGetSystemTick() - t0);
            LightEvent_Signal(&w->ev_done);
            continue;
        }
        if (w->quit) break;
        if (__sync_bool_compare_and_swap(&w->vdp2_state, 1, 2)) {
            __sync_synchronize();
            int got = vdp2_render_rgb565_worksteal_preempt(
                w->vdp2_snap, w->vdp2_tex, TEX_W,
                w->vdp2_w, w->vdp2_h, 1, w->vdp2_ny, 4, w->vdp2_h, &w->vdp1_req);
            w->vdp2_rows_last += got;
            __sync_synchronize();
            int next_st = (w->vdp1_req && *w->vdp2_ny < w->vdp2_h) ? 1 : 3;
            if (!__sync_bool_compare_and_swap(&w->vdp2_state, 2, next_st)) {
                /* Core 0 set state 2 -> 4 (CLOSING) and is waiting on ev_vdp2_done. */
                __sync_lock_test_and_set(&w->vdp2_state, 0);
                LightEvent_Signal(&w->ev_vdp2_done);
            }
            continue;
        }
        LightEvent_Wait(&w->ev_wake);
    }
}

static void vdp1_c3_kick_cb(void *ctx)
{
    vdp1_worker_3ds *w = (vdp1_worker_3ds *)ctx;
    __sync_lock_test_and_set(&w->vdp1_req, 1);
    LightEvent_Signal(&w->ev_wake);
}

static void vdp1_c3_wait_cb(void *ctx)
{
    vdp1_worker_3ds *w = (vdp1_worker_3ds *)ctx;
    LightEvent_Wait(&w->ev_done);
}

static void emu_worker_main(void *arg)
{
    emu_worker_3ds *e = (emu_worker_3ds *)arg;
    for (;;) {
        LightEvent_Wait(&e->ev_start);
        if (e->quit) break;
        u64 t0 = svcGetSystemTick();
        saturn_run_field(e->s);
        __sync_synchronize();
        e->last_emu_ms = ticks_to_ms(svcGetSystemTick() - t0);
        LightEvent_Signal(&e->ev_done);
    }
}

static void vdp2_worker_main(void *arg)
{
    vdp2_worker_3ds *w = (vdp2_worker_3ds *)arg;
    for (;;) {
        LightEvent_Wait(&w->ev_start);
        if (w->quit) break;
        /* Core 1 leaves the last 12 rows (~0.6 ms) to Core 0 so OS preemption
         * never stalls LightEvent_Wait, while still taking ~48% of the frame!
         * Core 3 (if granted by CFW/exheader) runs uncapped to req_h. */
        int stop_y = (w->is_c1 && w->req_h > 24) ? (w->req_h - 12) : w->req_h;
        w->rows_last = vdp2_render_rgb565_worksteal(
            w->snap, w->tex_rgb565, TEX_W, w->req_w, w->req_h, 1, w->shared_next_y, 4, stop_y);
        __sync_synchronize();
        LightEvent_Signal(&w->ev_done);
    }
}

static void render_vdp2_core0(saturn *src, uint32_t *frame_argb, uint16_t *dst_rgb565,
                              int dw, int dh, int *out_w, int *out_h,
                              vdp2_worker_3ds *c1, vdp1_worker_3ds *c3_dual, int use_helpers,
                              double *acc_vdp2_ms)
{
    u64 tv0 = svcGetSystemTick();
    if (dw <= TEX_W && dh <= TEX_H) {
        vdp2_prepare_frame(src);
        int run_c1   = (c1 && c1->active && use_helpers && dh >= 64);
        int offer_c3 = (c3_dual && c3_dual->active && use_helpers && dh >= 64);
        if (run_c1 || offer_c3) {
            volatile int local_ny = 0;
            volatile int *ny = run_c1 ? &c1->next_y : &local_ny;
            *ny = 0;
            if (run_c1) {
                c1->snap = src; c1->tex_rgb565 = dst_rgb565;
                c1->req_w = dw; c1->req_h = dh;
                c1->shared_next_y = ny; c1->rows_last = 0;
            }
            if (offer_c3) {
                c3_dual->vdp2_snap      = src;
                c3_dual->vdp2_tex       = dst_rgb565;
                c3_dual->vdp2_w         = dw;
                c3_dual->vdp2_h         = dh;
                c3_dual->vdp2_ny        = ny;
                c3_dual->vdp2_rows_last = 0;
                LightEvent_Clear(&c3_dual->ev_vdp2_done);
            }
            __sync_synchronize();
            if (offer_c3) {
                __sync_lock_test_and_set(&c3_dual->vdp2_state, 1);
                LightEvent_Signal(&c3_dual->ev_wake);
            }
            if (run_c1) LightEvent_Signal(&c1->ev_start);
            vdp2_render_rgb565_worksteal(src, dst_rgb565, TEX_W, dw, dh, 1, ny, 4, dh);
            if (run_c1) LightEvent_Wait(&c1->ev_done);
            if (offer_c3) {
                for (;;) {
                    int st = __sync_val_compare_and_swap(&c3_dual->vdp2_state, 1, 0);
                    if (st == 1) break;
                    if (st == 3) {
                        __sync_lock_test_and_set(&c3_dual->vdp2_state, 0);
                        break;
                    }
                    if (st == 2) {
                        if (__sync_bool_compare_and_swap(&c3_dual->vdp2_state, 2, 4)) {
                            LightEvent_Wait(&c3_dual->ev_vdp2_done);
                            break;
                        }
                        continue;
                    }
                    break;
                }
            }
        } else {
            if (c1) c1->rows_last = 0;
            if (c3_dual) c3_dual->vdp2_rows_last = 0;
            vdp2_render_rgb565_rows(src, dst_rgb565, TEX_W, dw, dh, 1, 0, dh, 1);
        }
        vdp2_finish_frame();
        *out_w = dw;
        *out_h = dh;
    } else {
        vdp2_render(src, frame_argb, dw, dh, 1);
        pack_frame_rgb565(frame_argb, dw, dh, dst_rgb565, out_w, out_h);
    }
    *acc_vdp2_ms += ticks_to_ms(svcGetSystemTick() - tv0);
}

static void present_rgb565_core0(uint16_t *src_tex, int tex_w, int tex_h,
                                 C3D_Tex *saturnTex, C3D_RenderTarget *topTarget,
                                 int aspect_mode, int *clear_frames, int vsync_on, uint32_t field_idx,
                                 uint32_t *last_tex_nz, uint32_t *c3d_drops,
                                 double *acc_blit_ms, double *acc_draw_ms)
{
    int fh = (tex_h > 0 && tex_h <= TEX_H) ? tex_h : TEX_H;
    u64 tb0 = svcGetSystemTick();
    GSPGPU_FlushDataCache(src_tex, (size_t)TEX_W * (size_t)fh * sizeof(uint16_t));
    u64 tb_flush = svcGetSystemTick() - tb0;

    if ((field_idx & 63u) == 0u) {
        uint32_t nz = 0;
        for (int sy = 0; sy < fh; sy += 8) {
            const uint16_t *r = src_tex + (size_t)sy * TEX_W;
            for (int sx = 0; sx < tex_w; sx += 16)
                if (r[sx]) nz++;
        }
        *last_tex_nz = nz;
    }

    u64 td0 = svcGetSystemTick();
    if (C3D_FrameBegin(vsync_on ? C3D_FRAME_SYNCDRAW : 0)) {
        u64 tx0 = svcGetSystemTick();
        C3D_SyncDisplayTransfer(
            (u32 *)src_tex, GX_BUFFER_DIM(TEX_W, TEX_H),
            (u32 *)saturnTex->data, GX_BUFFER_DIM(TEX_W, TEX_H),
            TRANSFER_FLAGS);
        u64 tx1 = svcGetSystemTick();
        *acc_blit_ms += ticks_to_ms(tb_flush + (tx1 - tx0));

        Tex3DS_SubTexture subtex;
        subtex.width  = (u16)tex_w;
        subtex.height = (u16)tex_h;
        subtex.left   = 0.0f;
        subtex.top    = 1.0f;
        subtex.right  = (float)tex_w / (float)TEX_W;
        subtex.bottom = 1.0f - (float)tex_h / (float)TEX_H;
        C2D_Image img = { saturnTex, &subtex };

        float dst_w = 320.0f, dst_h = 240.0f;
        if (aspect_mode == 1) dst_w = 377.0f;
        else if (aspect_mode == 2) dst_w = 400.0f;
        float dst_x = (400.0f - dst_w) * 0.5f;
        float sx = dst_w / (float)tex_w;
        float sy = dst_h / (float)tex_h;

        if (aspect_mode != 2 && *clear_frames > 0) {
            C2D_TargetClear(topTarget, C2D_Color32(0, 0, 0, 255));
            (*clear_frames)--;
        }
        C2D_SceneBegin(topTarget);
        C2D_DrawImageAt(img, dst_x, 0.0f, 0.5f, NULL, sx, sy);
        C3D_FrameEnd(0);
        *acc_draw_ms += ticks_to_ms((svcGetSystemTick() - td0) - (tx1 - tx0));
    } else {
        (*c3d_drops)++;
        *acc_blit_ms += ticks_to_ms(tb_flush);
        *acc_draw_ms += ticks_to_ms(svcGetSystemTick() - td0);
    }
}

static void snapshot_for_vdp2(saturn *out, const saturn *s)
{
    int disp = s->fb_draw ^ 1;
    /* Zero-copy VDP1 triple-buffering: hand Core 0/1 an immutable pointer to
     * VDP1_FB_PTR(s, disp). If Core 2 erases/writes that bank during Frame N+1,
     * vdp1.c detaches it to the 3rd spare buffer automatically (0 bytes copied!). */
    g_vdp1_fb_snap_3ds = (uint8_t *)VDP1_FB_PTR(s, disp);

    /* 4 KB dirty-page incremental VDP2 VRAM copy: typically copies only 1 x 4 KB
     * page (e.g. LSTA0 line-scroll table) instead of 16 KB or 512 KB! */
    uint64_t d0 = g_vdp2_dirty_4k[0];
    uint64_t d1 = g_vdp2_dirty_4k[1];
    g_vdp2_dirty_4k[0] = 0ULL;
    g_vdp2_dirty_4k[1] = 0ULL;
    g_vdp2_vram_dirty_mask = 0u;
    if (out->vdp2_vram_epoch == 0 || out->vdp2_vram_epoch == ~0ULL || s->vdp2_vram_epoch == 0) {
        d0 = ~0ULL; d1 = ~0ULL;
    }
    g_vdp2_bg_dirty_4k[0] |= d0;
    g_vdp2_bg_dirty_4k[1] |= d1;
    if (d0 == ~0ULL && d1 == ~0ULL) {
        memcpy(out->vdp2_vram, s->vdp2_vram, VDP2_VRAM_SZ);
    } else {
        while (d0) {
            unsigned pg = (unsigned)__builtin_ctzll(d0);
            d0 &= d0 - 1ULL;
            size_t off = (size_t)pg << 12;
            memcpy(out->vdp2_vram + off, s->vdp2_vram + off, 4096u);
        }
        while (d1) {
            unsigned pg = 64u + (unsigned)__builtin_ctzll(d1);
            d1 &= d1 - 1ULL;
            size_t off = (size_t)pg << 12;
            memcpy(out->vdp2_vram + off, s->vdp2_vram + off, 4096u);
        }
    }
    if (out->cram_epoch != s->cram_epoch || s->cram_epoch == 0)
        memcpy(out->cram, s->cram, CRAM_SIZE);
    memcpy(out->vdp2_reg, s->vdp2_reg, sizeof(out->vdp2_reg));
    out->fb_draw         = s->fb_draw;
    out->layer_mask      = s->layer_mask;
    out->layer_lock      = s->layer_lock;
    out->vdp2_vram_epoch = s->vdp2_vram_epoch;
    out->cram_epoch      = s->cram_epoch;
}

/* ---- NDSP stereo 44.1 kHz audio output --------------------------------- */
typedef struct {
    int        ready;
    int        enabled;
    int        started;
    int16_t   *pcm_pool;
    ndspWaveBuf bufs[AUDIO_NBUFS];
    int        next_buf;
    uint32_t   underruns;
    float      cur_rate;
} audio_3ds;

static void audio_3ds_init(audio_3ds *a)
{
    memset(a, 0, sizeof(*a));
    if (R_FAILED(ndspInit())) {
        printf("[audio] ndspInit failed (missing dspfirm.cdc?); running muted\n");
        return;
    }
    a->pcm_pool = (int16_t *)linearAlloc(AUDIO_NBUFS * AUDIO_BUF_FRAMES * 2 * sizeof(int16_t));
    if (!a->pcm_pool) {
        ndspExit();
        return;
    }
    memset(a->pcm_pool, 0, AUDIO_NBUFS * AUDIO_BUF_FRAMES * 2 * sizeof(int16_t));

    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_POLYPHASE);
    ndspChnSetRate(0, AUDIO_RATE);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    a->cur_rate = AUDIO_RATE;

    float mix[12] = {0};
    mix[0] = 1.0f;
    mix[1] = 1.0f;
    ndspChnSetMix(0, mix);

    for (int i = 0; i < AUDIO_NBUFS; i++) {
        a->bufs[i].data_vaddr = a->pcm_pool + (size_t)i * AUDIO_BUF_FRAMES * 2;
        a->bufs[i].nsamples   = AUDIO_BUF_FRAMES;
        a->bufs[i].status     = NDSP_WBUF_FREE;
    }
    a->ready   = 1;
    a->enabled = 1;
}

static void audio_3ds_pump(audio_3ds *a, saturn *s)
{
    if (!a->ready) return;

    if (!a->enabled) {
        /* Keep ring drained so resuming audio has zero stale lag. */
        s->snd_rp = s->snd_wp;
        return;
    }

    int queued = 0;
    for (int i = 0; i < AUDIO_NBUFS; i++) {
        if (a->bufs[i].status == NDSP_WBUF_QUEUED || a->bufs[i].status == NDSP_WBUF_PLAYING)
            queued++;
    }
    uint32_t avail_chk = (s->snd_wp + SATURN_AUDIO_RING_FRAMES - s->snd_rp) %
                         SATURN_AUDIO_RING_FRAMES;
    if (queued == 0) {
        if (a->started) a->underruns++;
        /* Prime 2 x 512-frame (~23 ms) silent cushion buffers before live PCM
         * so exact 59.83 Hz pacing never starves on 1-2 ms OS wake jitter! */
        if (avail_chk >= 368u) {
            for (int p = 0; p < 2; p++) {
                ndspWaveBuf *wb = &a->bufs[a->next_buf];
                if (wb->status != NDSP_WBUF_FREE && wb->status != NDSP_WBUF_DONE) break;
                int16_t *dst = (int16_t *)wb->data_vaddr;
                memset(dst, 0, 512u * 2u * sizeof(int16_t));
                wb->nsamples = 512u;
                DSP_FlushDataCache(dst, 512u * 2u * sizeof(int16_t));
                ndspChnWaveBufAdd(0, wb);
                a->next_buf = (a->next_buf + 1) % AUDIO_NBUFS;
            }
            a->started = 1;
        }
    }

    for (int tried = 0; tried < AUDIO_NBUFS; tried++) {
        ndspWaveBuf *wb = &a->bufs[a->next_buf];
        if (wb->status != NDSP_WBUF_FREE && wb->status != NDSP_WBUF_DONE)
            break;

        uint32_t avail = (s->snd_wp + SATURN_AUDIO_RING_FRAMES - s->snd_rp) %
                         SATURN_AUDIO_RING_FRAMES;
        if (avail < 368u) {
            break;
        }
        uint32_t want = avail;
        if (want > AUDIO_BUF_FRAMES) want = AUDIO_BUF_FRAMES;
        int16_t *dst = (int16_t *)wb->data_vaddr;
        uint32_t got = sound_drain(s, dst, want);
        if (got == 0) break;

        wb->nsamples = got;
        DSP_FlushDataCache(dst, got * 2u * sizeof(int16_t));
        ndspChnWaveBufAdd(0, wb);
        a->next_buf = (a->next_buf + 1) % AUDIO_NBUFS;
        a->started = 1;
    }
}

static void audio_3ds_shutdown(audio_3ds *a)
{
    if (!a->ready) return;
    ndspChnWaveBufClear(0);
    if (a->pcm_pool) linearFree(a->pcm_pool);
    ndspExit();
    memset(a, 0, sizeof(*a));
}

/* ---- Input mapping (Princess Crown New 2DS LL layout) ------------------ */
static void update_saturn_pad(saturn *s, u32 kHeld, const circlePosition *cpad)
{
    uint8_t lo = 0, hi = 0;

    /* Suppress Saturn buttons while SELECT hotkey modifier is held. */
    if (kHeld & KEY_SELECT) {
        s->pad1_lo = 0;
        s->pad1_hi = 0;
        return;
    }

    /* D-Pad + Circle Pad */
    if ((kHeld & KEY_DRIGHT) || cpad->dx >  40) lo |= 0x80u; /* Right */
    if ((kHeld & KEY_DLEFT)  || cpad->dx < -40) lo |= 0x40u; /* Left  */
    if ((kHeld & KEY_DDOWN)  || cpad->dy < -40) lo |= 0x20u; /* Down  */
    if ((kHeld & KEY_DUP)    || cpad->dy >  40) lo |= 0x10u; /* Up    */

    /* Princess Crown ergonomic mapping:
     *   3DS B (bottom) -> Saturn C (Attack / Confirm)
     *   3DS A (right)  -> Saturn B (Guard / Cancel)
     *   3DS Y (left)   -> Saturn A (Item Wheel)
     *   3DS X (top)    -> Saturn Y
     *   3DS L / R      -> Saturn L / R
     *   3DS ZL / ZR    -> Saturn X / Z
     *   3DS START      -> Saturn Start */
    if (kHeld & KEY_START) lo |= 0x08u; /* Start */
    if (kHeld & KEY_Y)     lo |= 0x04u; /* A */
    if (kHeld & KEY_B)     lo |= 0x02u; /* C */
    if (kHeld & KEY_A)     lo |= 0x01u; /* B */

    if (kHeld & KEY_R)     hi |= 0x80u; /* R */
    if (kHeld & KEY_ZL)    hi |= 0x40u; /* X */
    if (kHeld & KEY_X)     hi |= 0x20u; /* Y */
    if (kHeld & KEY_ZR)    hi |= 0x10u; /* Z */
    if (kHeld & KEY_L)     hi |= 0x08u; /* L */

    s->pad1_lo = lo;
    s->pad1_hi = hi;
}

static void save_bup_file(saturn *s, const char *bup_path)
{
    if (!bup_path || !bup_path[0]) return;
    FILE *bf = fopen(bup_path, "wb");
    if (bf) {
        fwrite(s->bup, 1, BUP_SIZE, bf);
        fclose(bf);
        s->bup_dirty = 0;
    }
}

static void wait_for_exit_key(const char *msg)
{
    printf("\n%s\nPress START to exit.\n", msg);
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gspWaitForVBlank();
    }
}

int main(int argc, char **argv)
{
    /* Unlock New 3DS / New 2DS LL 804 MHz CPU + 2 MB L2 cache + Core 1/2 headroom. */
    bool is_n3ds = false;
    APT_CheckNew3DS(&is_n3ds);
    osSetSpeedupEnable(true);
    Result apt_lim_rc = APT_SetAppCpuTimeLimit(is_n3ds ? 80 : 30);

    gfxInitDefault();
    consoleInit(GFX_BOTTOM, NULL);

    printf("PrincessCrownRecomp 3DS (%s 804MHz)\n", is_n3ds ? "N3DS/N2DS" : "O3DS");
    printf("AOT modules: %d\n", sh2_aot_num_modules());
    log3ds("=== PrincessCrownRecomp 3DS v15 ===\n");
    log3ds("hw: new3ds=%d aot_mods=%d apt_lim_rc=%08lX\n",
           (int)is_n3ds, sh2_aot_num_modules(), (unsigned long)apt_lim_rc);

    const char *toml_path = (argc >= 2 && argv[1][0]) ? argv[1] : DEFAULT_TOML_PATH;
    printf("Loading %s...\n", toml_path);

    game_config *g = (game_config *)calloc(1, sizeof(*g));
    disc        *d = (disc *)calloc(1, sizeof(*d));
    iso_fs      *fs = (iso_fs *)calloc(1, sizeof(*fs));
    saturn      *s = (saturn *)calloc(1, sizeof(*s));
    uint32_t    *frame_argb = (uint32_t *)calloc(MAX_FRAME_W * MAX_FRAME_H, sizeof(uint32_t));
    if (!g || !d || !fs || !s || !frame_argb) {
        wait_for_exit_key("ERROR: Out of memory allocating Saturn runtime.");
        goto cleanup_early;
    }

    if (gc_load(g, toml_path) != 0) {
        printf("ERROR: %s\n", g->err);
        wait_for_exit_key("Place game.toml + bios + rom under:\n  sdmc:/3ds/PrincessCrownRecomp/");
        goto cleanup_early;
    }
    printf("Game: %s\nOpening disc...\n", g->name);
    if (disc_open(d, g->disc) != 0) {
        printf("ERROR: %s\n", d->err);
        wait_for_exit_key("Failed to open disc CUE/BIN.");
        goto cleanup_early;
    }
    saturn_ip ip;
    if (ip_read(d, &ip) != 0) {
        wait_for_exit_key("ERROR: Disc is not a valid Sega Saturn image.");
        goto cleanup_early;
    }
    if (iso_read(d, fs) != 0) {
        printf("ERROR: %s\n", d->err);
        wait_for_exit_key("Failed reading ISO9660 filesystem.");
        goto cleanup_early;
    }

    const iso_entry *first_read = NULL;
    uint32_t load_addr = 0, entry = 0, sp = 0;
    for (int i = 0; i < g->nmodules && !first_read; i++) {
        if (!g->modules[i].is_first_read) continue;
        for (int j = 0; j < fs->nentries; j++) {
            if (!fs->entries[j].is_dir && strcmp(fs->entries[j].path, g->modules[i].file) == 0) {
                first_read = &fs->entries[j];
                load_addr  = g->modules[i].load_addr ? g->modules[i].load_addr : ip.first_read_addr;
                entry      = g->modules[i].entry ? g->modules[i].entry : load_addr;
                break;
            }
        }
    }
    if (!first_read) {
        wait_for_exit_key("ERROR: No first_read module found on disc.");
        goto cleanup_early;
    }

    size_t image_size = 0;
    void *image = iso_extract(d, first_read, &image_size);
    if (!image) {
        wait_for_exit_key("ERROR: Could not extract first-read executable.");
        goto cleanup_early;
    }

    saturn_init(s);
    s->layer_mask = 0x3Fu;
    s->area_code = saturn_area_from_ip(ip.area);
    cdb_init(s, d, fs);

    /* Per-game directory beside game.toml for bup.bin, smpc.bin, fastboot_3ds.sav, states. */
    char state_dir[512] = {0};
    char bup_path[540]  = {0};
    {
        const char *slash = strrchr(toml_path, '/');
        size_t dirlen = slash ? (size_t)(slash - toml_path) + 1 : 0;
        if (dirlen && dirlen < sizeof(state_dir) - 32) {
            memcpy(state_dir, toml_path, dirlen);
            state_dir[dirlen] = '\0';
        }
        snprintf(s->smpc_state_path, sizeof(s->smpc_state_path), "%ssmpc.bin", state_dir);
        snprintf(bup_path, sizeof(bup_path), "%sbup.bin", state_dir);
        snprintf(g_log_path, sizeof(g_log_path), "%spcrown_3ds.log", state_dir);
    }

    uint32_t game_hash = savestate_game_hash(g->name[0] ? g->name : ip.product_no);
    /* Default STE=1 (clock/language configured) so first boot auto-boots disc
     * instead of pausing on the Saturn BIOS "Set Date & Time" screen. */
    s->smem[3] = 1; /* English BIOS language */
    s->smpc_ste = 1;
    smpc_persist_load(s);
    {
        FILE *bf = fopen(bup_path, "rb");
        if (bf) {
            fread(s->bup, 1, BUP_SIZE, bf);
            fclose(bf);
        }
    }

    int bios_boot = 0;
    if (g->bios[0]) {
        char err[256] = {0};
        if (bios_rom_load(s, g->bios, err, sizeof(err)) != 0) {
            free(image);
            printf("ERROR: %s\n", err);
            wait_for_exit_key("Failed loading Saturn BIOS ROM.");
            goto cleanup_early;
        }
        bios_reset_vector(s, &entry, &sp);
        bios_boot = 1;
        printf("BIOS loaded -> PC 0x%08lX\n", (unsigned long)entry);
    } else {
        bios_hle_install(s);
        sp = ip.stack_m ? ip.stack_m : 0x06100000u;
        for (size_t i = 0; i < image_size; i++)
            bus_w8(s, load_addr + (uint32_t)i, ((const uint8_t *)image)[i]);
    }
    sh2_reset(&s->master, s, 0, entry, sp);

    /* Fast-boot signature: matches PC window.c's exact hash so PC-exported
     * portable fastboot_3ds.bin loads directly with zero BIOS wait! */
    uint8_t first_read_sig[256] = {0};
    size_t sig_len = image_size < sizeof(first_read_sig) ? image_size : sizeof(first_read_sig);
    if (sig_len) memcpy(first_read_sig, image, sig_len);
    uint32_t fb_hash = game_hash ^ 0x46425431u; /* "FBT1" (matches PC window.c) */
    if (bios_boot) {
        for (size_t i = 0; i < BIOS_SIZE; i += 64) { fb_hash ^= s->bios[i]; fb_hash *= 16777619u; }
        for (size_t i = 0; i < sig_len; i++) { fb_hash ^= first_read_sig[i]; fb_hash *= 16777619u; }
        fb_hash ^= load_addr; fb_hash *= 16777619u;
        fb_hash ^= (uint32_t)image_size; fb_hash *= 16777619u;
    }
    free(image);

    hidScanInput();
    int force_full_bios = (hidKeysHeld() & (KEY_L | KEY_R)) == (KEY_L | KEY_R);
    if (bios_boot && !force_full_bios && sig_len >= 64) {
        char fb_nat_path[560], fb_port_path[560], fb_err[128] = {0};
        snprintf(fb_nat_path,  sizeof(fb_nat_path),  "%sfastboot_3ds.sav", state_dir);
        snprintf(fb_port_path, sizeof(fb_port_path), "%sfastboot_3ds.bin", state_dir);
        uint8_t *bup_bak = (uint8_t *)malloc(BUP_SIZE);
        uint8_t smem_bak[4];
        uint8_t ste_bak = s->smpc_ste;
        memcpy(smem_bak, s->smem, sizeof(smem_bak));
        if (bup_bak) memcpy(bup_bak, s->bup, BUP_SIZE);

        int fb_loaded = 0;
        u64 fb_t0 = svcGetSystemTick();
        if (bup_bak && savestate_load(s, fb_nat_path, fb_hash, fb_err, sizeof(fb_err))) {
            fb_loaded = 1;
            printf("Fast-boot (native) loaded! PC %08lX\n", (unsigned long)s->master.pc);
            log3ds("fastboot: native OK in %.0f ms (PC=%08lX field=%llu)\n",
                   ticks_to_ms(svcGetSystemTick() - fb_t0),
                   (unsigned long)s->master.pc, (unsigned long long)s->frames);
        } else if (bup_bak && savestate_load_portable(s, fb_port_path, fb_hash, fb_err, sizeof(fb_err))) {
            fb_loaded = 1;
            printf("Fast-boot (portable) loaded! PC %08lX\n", (unsigned long)s->master.pc);
            log3ds("fastboot: portable OK in %.0f ms (PC=%08lX field=%llu hash=%08lX)\n",
                   ticks_to_ms(svcGetSystemTick() - fb_t0),
                   (unsigned long)s->master.pc, (unsigned long long)s->frames, (unsigned long)fb_hash);
            /* Also save native snapshot so future boots are even faster. */
            if (savestate_save(s, fb_nat_path, fb_hash, fb_err, sizeof(fb_err)))
                log3ds("fastboot: cached native fastboot_3ds.sav\n");
        } else {
            log3ds("fastboot: miss (%s, hash=%08lX) -> BIOS boot\n", fb_err, (unsigned long)fb_hash);
        }

        if (fb_loaded) {
            memcpy(s->bup, bup_bak, BUP_SIZE);
            memcpy(s->smem, smem_bak, sizeof(smem_bak));
            s->smpc_ste = ste_bak;
            s->bup_dirty = 0;
            s->snd_rp = s->snd_wp = 0;
        } else if (bup_bak) {
            printf("First boot: running Saturn BIOS IPL...\n(Hold SELECT to show video now)\n");
            int reached = 0;
            for (unsigned f = 0; f < 1200 && !s->master.halted && aptMainLoop(); f++) {
                saturn_run_field(s);
                if ((f % 15u) == 0) {
                    hidScanInput();
                    if (hidKeysHeld() & KEY_SELECT) break;
                    printf("  BIOS field %4u/1200 (PC %08lX)\r", f, (unsigned long)s->master.pc);
                }
                if (s->master.pc >= load_addr && s->master.pc < load_addr + (uint32_t)image_size) {
                    size_t m = 0;
                    while (m < sig_len && bus_r8(s, load_addr + (uint32_t)m) == first_read_sig[m]) m++;
                    if (m == sig_len) { reached = 1; break; }
                }
            }
            printf("\n");
            memcpy(s->bup, bup_bak, BUP_SIZE);
            memcpy(s->smem, smem_bak, sizeof(smem_bak));
            s->smpc_ste = ste_bak;
            s->bup_dirty = 0;
            s->snd_rp = s->snd_wp = 0;
            if (reached) {
                if (savestate_save(s, fb_nat_path, fb_hash, fb_err, sizeof(fb_err)))
                    printf("Cached fastboot_3ds.sav!\n");
            }
        }
        free(bup_bak);
    }

    /* ---- Initialize citro3d + citro2d for top screen ------------------- */
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
    C2D_Init(C2D_DEFAULT_MAX_OBJECTS);
    C2D_Prepare();

    C3D_RenderTarget *topTarget = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);

    C3D_Tex saturnTex[2];
    for (int ti = 0; ti < 2; ti++) {
        if (!C3D_TexInitVRAM(&saturnTex[ti], TEX_W, TEX_H, GPU_RGB565)) {
            C3D_TexInit(&saturnTex[ti], TEX_W, TEX_H, GPU_RGB565);
        }
        C3D_TexSetWrap(&saturnTex[ti], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        C3D_TexSetFilter(&saturnTex[ti], GPU_LINEAR, GPU_LINEAR);
    }

    uint16_t *texLinear[2];
    texLinear[0] = (uint16_t *)linearAlloc(TEX_W * TEX_H * sizeof(uint16_t));
    texLinear[1] = (uint16_t *)linearAlloc(TEX_W * TEX_H * sizeof(uint16_t));
    if (texLinear[0]) memset(texLinear[0], 0, TEX_W * TEX_H * sizeof(uint16_t));
    if (texLinear[1]) memset(texLinear[1], 0, TEX_W * TEX_H * sizeof(uint16_t));
    int tex_idx = 0;

    /* ---- Initialize NDSP audio ----------------------------------------- */
    audio_3ds audio;
    audio_3ds_init(&audio);

    /* ---- New 3DS Core 2 emulation worker + Core 1 (& Core 3 probe) VDP2 helpers */
    saturn *snap = (saturn *)calloc(1, sizeof(saturn));
    if (snap) {
        /* Reuse snap->vdp1_fb[0] as our 3rd 256 KB buffer for zero-copy VDP1 triple buffering! */
        vdp1_3ds_init_triple(s, snap->vdp1_fb[0], snap);
    }

    emu_worker_3ds emu;
    memset(&emu, 0, sizeof(emu));
    emu.s = s;
    if (snap && texLinear[0] && texLinear[1]) {
        LightEvent_Init(&emu.ev_start, RESET_ONESHOT);
        LightEvent_Init(&emu.ev_done,  RESET_ONESHOT);
        /* Core 2 is the dedicated New 3DS app core; runs saturn_run_field
         * while Core 0 (+ Core 1/3) handles VDP2 + GSPGPU flush + citro3d! */
        emu.thread = threadCreate(emu_worker_main, &emu, 256 * 1024, 0x28, 2, false);
        if (emu.thread) emu.active = 1;
    }

    vdp2_worker_3ds vdp2_c1;
    vdp1_worker_3ds vdp1_c3;
    memset(&vdp2_c1, 0, sizeof(vdp2_c1));
    memset(&vdp1_c3, 0, sizeof(vdp1_c3));
    if (is_n3ds) {
        vdp2_c1.is_c1 = 1;
        LightEvent_Init(&vdp2_c1.ev_start, RESET_ONESHOT);
        LightEvent_Init(&vdp2_c1.ev_done,  RESET_ONESHOT);
        vdp2_c1.thread = threadCreate(vdp2_worker_main, &vdp2_c1, 128 * 1024, 0x20, 1, false);
        if (vdp2_c1.thread) vdp2_c1.active = 1;

        /* Dedicated Core 3 Async VDP1 worker: runs VDP1 erase + rasterization
         * in parallel with Core 2 SH-2 emulation while Core 0+1 handle VDP2!
         * Reuses snap->vdp1_vram (512 KB, untouched by VDP2) for 0 extra RAM. */
        if (snap) {
            LightEvent_Init(&vdp1_c3.ev_wake,      RESET_ONESHOT);
            LightEvent_Init(&vdp1_c3.ev_done,      RESET_ONESHOT);
            LightEvent_Init(&vdp1_c3.ev_vdp2_done, RESET_ONESHOT);
            vdp1_c3.thread = threadCreate(vdp1_worker_main, &vdp1_c3, 128 * 1024, 0x20, 3, false);
            if (vdp1_c3.thread) {
                vdp1_c3.active = 1;
                vdp1_3ds_set_async_worker(&vdp1_c3, vdp1_c3_kick_cb, vdp1_c3_wait_cb, snap->vdp1_vram);
            }
        }
    }

    /* Runtime toggles */
    /* core_mode: 0 = 4-core: Core2 Emu + Core3 Async VDP1 + Core0+1 VDP2 (default on N3DS),
     *            1 = Core2 Emu + Core0-only VDP2,
     *            2 = Single-Core sync */
    int core_mode           = emu.active ? 0 : 2;
    int use_async_emu       = (core_mode < 2 && emu.active);
    int use_c1_vdp2         = (core_mode == 0 && vdp2_c1.active);
    vdp1_3ds_async_set_enabled(core_mode == 0 && vdp1_c3.active);
    int have_emulated_frame = 0;          /* 1 once `s` holds a completed field to render */
    int frameskip           = 0;          /* 0 = render every field, 1 = skip 1, 2 = skip 2 */
    int aspect_mode         = 1;          /* 0 = 4:3 (320x240), 1 = Saturn 352x224 (377x240), 2 = Full 400x240 */
    int clear_frames        = 3;          /* clear double-buffered topTarget only on boot / aspect change */
    int filter_linear       = 1;
    /* pace_mode: 0 = 60Hz smooth pacer (exact 59.826 Hz Saturn audio/field clock, no VSync cliff),
     *            1 = Hardware VSync (C3D_FRAME_SYNCDRAW),
     *            2 = Uncapped (raw FPS benchmark) */
    int pace_mode           = 0;
    int tex_w_cur           = 320, tex_h_cur = 224;
    int bup_cooldown        = 0;
    /* Exact Saturn NTSC field rate from sound.c (28,636,360 / (1820 * 263) = 59.8261 Hz),
     * matching BOTH 44.1 kHz audio production AND 3DS native 59.83 Hz top LCD! */
    const u64 field_ticks   = (u64)((double)SYSCLOCK_ARM11 / 59.8261 + 0.5);
    u64 pace_next           = svcGetSystemTick() + field_ticks;

    char status_msg[96] = "Running";
    int  hud_dirty      = 1;
    u64 stats_t0        = svcGetSystemTick();
    uint32_t stats_fields = 0;
    double acc_emu_ms   = 0.0, acc_vdp2_ms = 0.0, acc_blit_ms = 0.0, acc_snap_ms = 0.0, acc_draw_ms = 0.0;
    double disp_fps     = 0.0, disp_emu_ms = 0.0, disp_vdp2_ms = 0.0, disp_blit_ms = 0.0, disp_snap_ms = 0.0, disp_draw_ms = 0.0;
    double disp_m_ms    = 0.0, disp_s_ms = 0.0, disp_v1_ms = 0.0, disp_v1e_ms = 0.0, disp_snd_ms = 0.0, disp_cdb_ms = 0.0;
    double disp_aot_pct = 0.0;
    uint32_t disp_pc    = s->master.pc;
    uint32_t field_idx  = 0;
    static const char * const snd_names[4]  = { "44k", "22k", "OFF", "DSP" };
    const char *core_names[3] = { vdp1_c3.active ? "4CORE" : "C2+1", "C2", "1C" };
    static const char * const pace_names[3] = { "60Hz", "VSyc", "Uncp" };

    log3ds("init: core2_emu=%d core1_vdp2=%d core3_vdp1=%d audio=%d slice=%u snd_mode=%d pace=%s\n",
           emu.active, vdp2_c1.active, vdp1_c3.active, audio.ready, (unsigned)g_saturn_3ds_slice,
           g_saturn_3ds_snd_mode, pace_names[pace_mode]);
    log3ds_flush(1); /* write fresh boot header before gameplay loop starts */

    uint32_t log_tick = 0;
    int      auto_prof_active = 0; /* 1 while taking a 1s periodic profile sample */
    uint32_t auto_prof_end = 0;
    uint64_t prev_v1_pix = s->vdp1_pixels;
    uint32_t prev_bg_hits = g_vdp2_bg565_hits;
    uint32_t c3d_drops = 0, last_tex_nz = 0;

    s->prof_master = s->prof_slave = s->prof_vdp1 = s->prof_other = s->prof_video = 0;
    g_saturn_3ds_prof_cdb = 0;
    /* Print static bottom-screen legend ONCE at boot so gameplay HUD only updates
     * 5 short lines/sec (eliminates the ~25 ms consoleInit printf hitch every 0.5s!). */
    consoleClear();
    printf("=== PrincessCrownRecomp 3DS v15 ===\n\n\n\n\n\n\n\n");
    printf("Controls (Princess Crown):\n");
    printf("  D-Pad / C-Pad : Move\n");
    printf("  B=C(Atk)  A=B(Guard)  Y=A(Items)  X=Y\n");
    printf("  L/R=L/R   ZL/ZR=X/Z   START=Start\n\n");
    printf("Hotkeys (hold SELECT +):\n");
    printf("  Up:Skip Down:Snd A:Prof B:Slice\n");
    printf("  Left:Asp Right:Core X:Filt Y:Pace\n");
    printf("  L/R:Load/Save  START:Save BUP & Exit\n");
    while (aptMainLoop() && !s->master.halted) {
        /* Core 2 is ALWAYS asleep at loop top -> Core 0 has exclusive access to `s` & `sdmc:`. */
        hidScanInput();
        u32 kHeld = hidKeysHeld();
        u32 kDown = hidKeysDown();
        circlePosition cpad;
        hidCircleRead(&cpad);

        /* SELECT + hotkey combos */
        if (kHeld & KEY_SELECT) {
            if (kDown & KEY_START) break;
            if (kDown & KEY_DUP) {
                frameskip = (frameskip + 1) % 3;
                snprintf(status_msg, sizeof(status_msg), "FrameSkip = %d", frameskip);
                hud_dirty = 1;
            }
            if (kDown & KEY_DDOWN) {
                g_saturn_3ds_snd_mode = (g_saturn_3ds_snd_mode + 1) % 4;
                audio.enabled = (g_saturn_3ds_snd_mode != 2);
                snprintf(status_msg, sizeof(status_msg), "Sound = %s", snd_names[g_saturn_3ds_snd_mode]);
                hud_dirty = 1;
            }
            if (kDown & KEY_A) {
                g_saturn_3ds_prof = !g_saturn_3ds_prof;
                s->prof_master = s->prof_slave = s->prof_vdp1 = s->prof_other = s->prof_video = 0;
                g_saturn_3ds_prof_cdb = 0;
                snprintf(status_msg, sizeof(status_msg), "Detail Prof = %s", g_saturn_3ds_prof ? "ON" : "OFF");
                hud_dirty = 1;
            }
            if (kDown & KEY_B) {
                g_saturn_3ds_slice = (g_saturn_3ds_slice == 128u) ? 256u
                                   : (g_saturn_3ds_slice == 256u) ? 512u : 128u;
                snprintf(status_msg, sizeof(status_msg), "SH2 Slice = %u", (unsigned)g_saturn_3ds_slice);
                hud_dirty = 1;
            }
            if (kDown & KEY_DLEFT) {
                aspect_mode = (aspect_mode + 1) % 3;
                clear_frames = 3;
                snprintf(status_msg, sizeof(status_msg), "Aspect = %s",
                         aspect_mode == 0 ? "4:3" : (aspect_mode == 1 ? "Wide" : "Full"));
                hud_dirty = 1;
            }
            if (kDown & KEY_DRIGHT && emu.active) {
                core_mode = (core_mode + 1) % 3;
                use_async_emu = (core_mode < 2 && emu.active);
                use_c1_vdp2   = (core_mode == 0 && vdp2_c1.active);
                vdp1_3ds_async_set_enabled(core_mode == 0 && vdp1_c3.active);
                have_emulated_frame = 0;
                g_vdp1_fb_snap_3ds = NULL;
                if (use_async_emu && snap) {
                    snap->vdp2_vram_epoch = ~0ULL;
                    snap->cram_epoch = ~0ULL;
                    vdp2_mark_dirty_all();
                }
                snprintf(status_msg, sizeof(status_msg), "Cores = %s", core_names[core_mode]);
                hud_dirty = 1;
            }
            if (kDown & KEY_X) {
                filter_linear = !filter_linear;
                for (int ti = 0; ti < 2; ti++) {
                    C3D_TexSetFilter(&saturnTex[ti],
                                     filter_linear ? GPU_LINEAR : GPU_NEAREST,
                                     filter_linear ? GPU_LINEAR : GPU_NEAREST);
                }
                snprintf(status_msg, sizeof(status_msg), "Filter = %s", filter_linear ? "Linear" : "Nearest");
                hud_dirty = 1;
            }
            if (kDown & KEY_Y) {
                pace_mode = (pace_mode + 1) % 3;
                pace_next = svcGetSystemTick() + field_ticks;
                snprintf(status_msg, sizeof(status_msg), "Pace = %s", pace_names[pace_mode]);
                hud_dirty = 1;
            }
            if (kDown & KEY_R) {
                char spath[560], serr[96] = {0};
                snprintf(spath, sizeof(spath), "%sstate0.sav", state_dir);
                if (savestate_save(s, spath, game_hash, serr, sizeof(serr)))
                    snprintf(status_msg, sizeof(status_msg), "Saved state0.sav");
                else
                    snprintf(status_msg, sizeof(status_msg), "Save err: %.60s", serr);
                hud_dirty = 1;
            }
            if (kDown & KEY_L) {
                char spath[560], serr[96] = {0};
                snprintf(spath, sizeof(spath), "%sstate0.sav", state_dir);
                if (savestate_load(s, spath, game_hash, serr, sizeof(serr))) {
                    if (snap) {
                        snap->vdp2_vram_epoch = ~0ULL;
                        snap->cram_epoch = ~0ULL;
                    }
                    g_vdp1_fb_snap_3ds = NULL;
                    vdp2_mark_dirty_all();
                    have_emulated_frame = 1;
                    snprintf(status_msg, sizeof(status_msg), "Loaded state0.sav");
                } else
                    snprintf(status_msg, sizeof(status_msg), "Load err: %.60s", serr);
                hud_dirty = 1;
            }
        }

        update_saturn_pad(s, kHeld, &cpad);

        /* Prime frame 0 (or run synchronously when Core 2 async mode is OFF). */
        if (!use_async_emu || !emu.active) {
            u64 te0 = svcGetSystemTick();
            saturn_run_field(s);
            acc_emu_ms += ticks_to_ms(svcGetSystemTick() - te0);
            have_emulated_frame = 1;
        } else if (!have_emulated_frame) {
            LightEvent_Signal(&emu.ev_start);
            LightEvent_Wait(&emu.ev_done);
            have_emulated_frame = 1;
        }

        /* 2. Pump NDSP audio ring buffer & auto-flush Backup RAM (Core 2 asleep). */
        audio_3ds_pump(&audio, s);
        if (s->bup_dirty) {
            if (++bup_cooldown >= 60) {
                save_bup_file(s, bup_path);
                bup_cooldown = 0;
            }
        } else {
            bup_cooldown = 0;
        }

        /* 3. Snapshot telemetry before kicking Core 2 (so HUD printf runs in parallel!). */
        int print_hud = 0;
        field_idx++;
        stats_fields++;
        u64 now = svcGetSystemTick();
        double elapsed_ms = ticks_to_ms(now - stats_t0);
        if (elapsed_ms >= 500.0) {
            disp_fps     = (double)stats_fields * 1000.0 / elapsed_ms;
            disp_emu_ms  = acc_emu_ms  / (double)stats_fields;
            disp_vdp2_ms = acc_vdp2_ms / (double)stats_fields;
            disp_blit_ms = acc_blit_ms / (double)stats_fields;
            disp_snap_ms = acc_snap_ms / (double)stats_fields;
            disp_draw_ms = acc_draw_ms / (double)stats_fields;
            disp_m_ms    = ticks_to_ms(s->prof_master) / (double)stats_fields;
            disp_s_ms    = ticks_to_ms(s->prof_slave)  / (double)stats_fields;
            disp_v1_ms   = ticks_to_ms(s->prof_vdp1)   / (double)stats_fields;
            disp_v1e_ms  = ticks_to_ms(s->prof_video)  / (double)stats_fields;
            disp_snd_ms  = ticks_to_ms(s->prof_other)  / (double)stats_fields;
            disp_cdb_ms  = ticks_to_ms(g_saturn_3ds_prof_cdb) / (double)stats_fields;
            s->prof_master = s->prof_slave = s->prof_vdp1 = s->prof_other = s->prof_video = 0;
            g_saturn_3ds_prof_cdb = 0;
            stats_fields = 0;
            acc_emu_ms = acc_vdp2_ms = acc_blit_ms = acc_snap_ms = acc_draw_ms = 0.0;
            stats_t0 = now;

            uint64_t total_insns = s->aot_retired + s->fastpath_hits + s->slowpath_hits;
            disp_aot_pct = total_insns ? (100.0 * (double)s->aot_retired / (double)total_insns) : 0.0;
            disp_pc = s->master.pc;
            uint64_t dv1_pix = s->vdp1_pixels - prev_v1_pix;
            prev_v1_pix = s->vdp1_pixels;
            int act_slots = 0;
            for (int qi = 0; qi < 32; qi++) if (s->scsp_slot[qi].active) act_slots++;

            /* Zero-overhead RAM log every ~5s, plus automatic 1s subsystem
             * profile samples at t=5s, t=45s, t=90s, t=120s, t=150s. */
            log_tick++;
            if (!auto_prof_active && !g_saturn_3ds_prof &&
                (log_tick == 10u || log_tick == 90u || log_tick == 180u ||
                 log_tick == 240u || log_tick == 300u)) {
                g_saturn_3ds_prof = 1;
                auto_prof_active = 1;
                auto_prof_end = log_tick + 2u;
            } else if (auto_prof_active && log_tick >= auto_prof_end) {
                uint32_t dbg_hits = g_vdp2_bg565_hits - prev_bg_hits;
                prev_bg_hits = g_vdp2_bg565_hits;
                log3ds("[prof t=%us f%llu] FPS=%.1f Emu=%.1f (M=%.1f S=%.1f V1=%.1f V1e=%.1f SND=%.1f CDB=%.1f) V2=%.1f(c1r=%d c3r=%d bgh=%u) c3v1=%.1f Snap=%.1f Blit=%.1f Draw=%.1f AOT=%.1f%% snd=%s sl=%u pace=%s slots=%d v1px=%llu nz=%u\n",
                       (unsigned)(log_tick / 2u), (unsigned long long)s->frames,
                       disp_fps, disp_emu_ms, disp_m_ms, disp_s_ms, disp_v1_ms, disp_v1e_ms, disp_snd_ms, disp_cdb_ms,
                       disp_vdp2_ms, vdp2_c1.rows_last, vdp1_c3.vdp2_rows_last, (unsigned)dbg_hits, vdp1_c3.last_ms,
                       disp_snap_ms, disp_blit_ms, disp_draw_ms, disp_aot_pct,
                       snd_names[g_saturn_3ds_snd_mode], (unsigned)g_saturn_3ds_slice, pace_names[pace_mode],
                       act_slots, (unsigned long long)dv1_pix, (unsigned)last_tex_nz);
                g_saturn_3ds_prof = 0;
                auto_prof_active = 0;
            } else if ((log_tick % 10u) == 0u) {
                uint32_t dbg_hits = g_vdp2_bg565_hits - prev_bg_hits;
                prev_bg_hits = g_vdp2_bg565_hits;
                log3ds("[t=%us f%llu] FPS=%.1f %dx%d Emu=%.1f V2=%.1f(c1r=%d c3r=%d bgh=%u) c3v1=%.1f Snap=%.1f Blit=%.1f Draw=%.1f AOT=%.1f%% snd=%s core=%s pace=%s slots=%d v1px=%llu nz=%u drop=%u ur=%u\n",
                       (unsigned)(log_tick / 2u), (unsigned long long)s->frames,
                       disp_fps, tex_w_cur, tex_h_cur, disp_emu_ms, disp_vdp2_ms,
                       vdp2_c1.rows_last, vdp1_c3.vdp2_rows_last, (unsigned)dbg_hits, vdp1_c3.last_ms,
                       disp_snap_ms, disp_blit_ms, disp_draw_ms,
                       disp_aot_pct, snd_names[g_saturn_3ds_snd_mode], core_names[core_mode], pace_names[pace_mode],
                       act_slots, (unsigned long long)dv1_pix, (unsigned)last_tex_nz, (unsigned)c3d_drops, (unsigned)audio.underruns);
            }
            if ((log_tick & 1u) == 0u) print_hud = 1;
        }
        if (hud_dirty) { print_hud = 1; hud_dirty = 0; }

        /* 4. Snapshot Frame N (if rendering), then kick Frame N+1 on Core 2!
         *    Core 0 (+ Core 1/3) renders VDP2 + Flush + C3D/C2D + HUD completely
         *    in parallel while Core 2 emulates Frame N+1! */
        int do_render = (frameskip == 0) || ((field_idx % (uint32_t)(frameskip + 1)) == 0);
        int dw = 320, dh = 224;
        if (do_render) {
            vdp2_display_size(s, &dw, &dh);
            if (use_async_emu && emu.active) {
                u64 ts0 = svcGetSystemTick();
                snapshot_for_vdp2(snap, s);
                acc_snap_ms += ticks_to_ms(svcGetSystemTick() - ts0);
            }
        }

        int emu_kicked = 0;
        if (use_async_emu && emu.active && !s->master.halted) {
            __sync_synchronize();
            LightEvent_Signal(&emu.ev_start);
            emu_kicked = 1;
        }

        if (do_render) {
            tex_idx ^= 1;
            uint16_t *cur_tex = texLinear[tex_idx];
            saturn *vdp_src = (use_async_emu && emu.active) ? snap : s;
            render_vdp2_core0(vdp_src, frame_argb, cur_tex, dw, dh,
                              &tex_w_cur, &tex_h_cur, &vdp2_c1, &vdp1_c3, use_c1_vdp2, &acc_vdp2_ms);
            present_rgb565_core0(cur_tex, tex_w_cur, tex_h_cur,
                                 &saturnTex[tex_idx], topTarget, aspect_mode, &clear_frames, (pace_mode == 1),
                                 field_idx, &last_tex_nz, &c3d_drops,
                                 &acc_blit_ms, &acc_draw_ms);
        }

        if (print_hud) {
            char hbuf[320];
            int hlen;
            if (g_saturn_3ds_prof) {
                hlen = snprintf(hbuf, sizeof(hbuf),
                    "\x1b[2;1H"
                    "FPS:%5.1f | %3dx%3d | Sk:%d | Sl:%3u   \n"
                    "Emu:%4.1f V2:%4.1f Sn:%3.1f Bl:%3.1f ms \n"
                    "M:%4.1f S:%4.1f V1:%4.1f SND:%4.1f ms   \n"
                    "Core:%-5s Snd:%-3s Pce:%-4s %s/%s    \n"
                    "Status: %-31.31s\n",
                    disp_fps, tex_w_cur, tex_h_cur, frameskip, (unsigned)g_saturn_3ds_slice,
                    disp_emu_ms, disp_vdp2_ms, disp_snap_ms, disp_blit_ms,
                    disp_m_ms, disp_s_ms, disp_v1_ms, disp_snd_ms,
                    core_names[core_mode], snd_names[g_saturn_3ds_snd_mode], pace_names[pace_mode],
                    aspect_mode == 0 ? "4:3" : (aspect_mode == 1 ? "Wid" : "Ful"),
                    filter_linear ? "Lin" : "Nrs", status_msg);
            } else {
                hlen = snprintf(hbuf, sizeof(hbuf),
                    "\x1b[2;1H"
                    "FPS:%5.1f | %3dx%3d | Sk:%d | Sl:%3u   \n"
                    "Emu:%4.1f V2:%4.1f Sn:%3.1f Bl:%3.1f ms \n"
                    "AOT:%5.1f%% (%d mod) PC:%08lX        \n"
                    "Core:%-5s Snd:%-3s Pce:%-4s %s/%s    \n"
                    "Status: %-31.31s\n",
                    disp_fps, tex_w_cur, tex_h_cur, frameskip, (unsigned)g_saturn_3ds_slice,
                    disp_emu_ms, disp_vdp2_ms, disp_snap_ms, disp_blit_ms,
                    disp_aot_pct, sh2_aot_num_modules(), (unsigned long)disp_pc,
                    core_names[core_mode], snd_names[g_saturn_3ds_snd_mode], pace_names[pace_mode],
                    aspect_mode == 0 ? "4:3" : (aspect_mode == 1 ? "Wid" : "Ful"),
                    filter_linear ? "Lin" : "Nrs", status_msg);
            }
            if (hlen > 0) { fwrite(hbuf, 1, (size_t)hlen, stdout); fflush(stdout); }
        }

        /* Join Core 2 before aptMainLoop() so sleep/HOME/exit are 100% race-free. */
        if (emu_kicked) {
            LightEvent_Wait(&emu.ev_done);
            acc_emu_ms += emu.last_emu_ms;
        }

        /* Smooth 59.826 Hz software pacer: locks fast scenes at exact 100% Saturn
         * speed (matching 44.1 kHz audio & 3DS 59.83 Hz LCD) with zero VSync cliff.
         * 2.0 ms spin margin absorbs 3DS kernel timer wake jitter, and <1-frame
         * phase-lock keeps average rate pinned to 59.83 FPS instead of 58.1 FPS! */
        if (pace_mode == 0) {
            u64 t_now = svcGetSystemTick();
            if (t_now < pace_next) {
                u64 rem = pace_next - t_now;
                s64 ns = (s64)(rem * 1000000000ULL / (u64)SYSCLOCK_ARM11);
                if (ns > 2500000LL) svcSleepThread(ns - 2000000LL);
                while (svcGetSystemTick() < pace_next) { }
                pace_next += field_ticks;
            } else if ((t_now - pace_next) < field_ticks) {
                pace_next += field_ticks;
            } else {
                pace_next = t_now + field_ticks;
            }
        }
    }

    /* Clean shutdown (Core 2 is already quiescent). */
    log3ds("exit: fields=%llu halted=%d fault=%s fault_pc=%08lX slave_halt=%d m68k_halt=%d aot=%llu fast=%llu slow=%llu\n",
           (unsigned long long)s->frames, s->master.halted,
           s->master.fault ? s->master.fault : "none",
           (unsigned long)s->master.fault_pc,
           s->slave.halted, s->sound_cpu.halted,
           (unsigned long long)s->aot_retired,
           (unsigned long long)s->fastpath_hits,
           (unsigned long long)s->slowpath_hits);
    log3ds_flush(0);
    if (emu.active) {
        emu.quit = 1;
        LightEvent_Signal(&emu.ev_start);
        threadJoin(emu.thread, U64_MAX);
        threadFree(emu.thread);
    }
    if (vdp2_c1.active) {
        vdp2_c1.quit = 1;
        LightEvent_Signal(&vdp2_c1.ev_start);
        threadJoin(vdp2_c1.thread, U64_MAX);
        threadFree(vdp2_c1.thread);
    }
    if (vdp1_c3.active) {
        vdp1_3ds_async_wait(s);
        vdp1_3ds_async_set_enabled(0);
        vdp1_c3.quit = 1;
        LightEvent_Signal(&vdp1_c3.ev_wake);
        threadJoin(vdp1_c3.thread, U64_MAX);
        threadFree(vdp1_c3.thread);
    }
    g_vdp1_fb_snap_3ds = NULL;
    if (s->bup_dirty) save_bup_file(s, bup_path);
    smpc_persist_save(s);

    audio_3ds_shutdown(&audio);
    C3D_TexDelete(&saturnTex[0]);
    C3D_TexDelete(&saturnTex[1]);
    if (texLinear[0]) linearFree(texLinear[0]);
    if (texLinear[1]) linearFree(texLinear[1]);
    C2D_Fini();
    C3D_Fini();

    free(snap);
    disc_close(d);
    iso_free(fs);
cleanup_early:
    free(frame_argb);
    free(s);
    free(fs);
    free(d);
    free(g);
    gfxExit();
    return 0;
}
