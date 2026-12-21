/* window.c — SDL2 front end.
 *
 * Boots a title under the interpreter and presents what the video hardware
 * currently holds, one emulated frame at a time. The composite is deliberately
 * simple for now: VDP2 back screen, then the VDP1 display framebuffer over it.
 * That is enough to see the moment the game starts drawing, which is the point
 * -- this is a debugging window that happens to be the eventual game window.
 *
 * The title bar carries live state (PC, instruction count, fault reason) so no
 * font rendering is needed to know what the machine is doing.
 */
#include "saturn.h"
#include "savestate.h"
#include "sh2_aot.h"
#include "vulkan_renderer.h"
#include "frame_pacing.h"
#include "geometry_interp.h"
#include "game_overlay.h"
#include "disc.h"
#include "game_config.h"
#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

void bios_hle_install(saturn *s);
int  bios_rom_load(saturn *s, const char *path, char *err, size_t errsz);
void bios_reset_vector(saturn *s, uint32_t *pc, uint32_t *sp);

#define FB_W 512
#define FB_H 256

/* Panel size: framebuffer + palette/VRAM columns + a text readout. */
#define PANEL_W 784
#define PANEL_H 372

static saturn g_sys;
static saturn g_picture; /* Immutable graphics inputs while the next field runs. */
typedef struct {
    saturn *system;SDL_sem *start,*done;SDL_Thread *thread;
    int quit;uint64_t begin,end;
} field_worker;
static int run_field_worker(void *arg) {
    field_worker *w=arg;
    for(;;){SDL_SemWait(w->start);if(w->quit)break;
        w->begin=SDL_GetPerformanceCounter();saturn_run_field(w->system);
        w->end=SDL_GetPerformanceCounter();SDL_SemPost(w->done);
    }
    return 0;
}
static void picture_snapshot(saturn *out,saturn *s) {
    memcpy(out->vdp1_vram,s->vdp1_vram,sizeof out->vdp1_vram);
    memcpy(out->vdp2_vram,s->vdp2_vram,sizeof out->vdp2_vram);
    memcpy(out->cram,s->cram,sizeof out->cram);
    memcpy(out->vdp2_reg,s->vdp2_reg,sizeof out->vdp2_reg);
    out->fb_draw=s->fb_draw;out->layer_mask=s->layer_mask;out->frames=s->frames;
    out->master=s->master;
    out->snd_wp=s->snd_wp;out->snd_rp=s->snd_rp;
#define TAKE_PROFILE(f) out->f+=s->f;s->f=0
    TAKE_PROFILE(prof_master);TAKE_PROFILE(prof_slave);TAKE_PROFILE(prof_vdp1);
    TAKE_PROFILE(prof_video);TAKE_PROFILE(prof_other);
    TAKE_PROFILE(fastpath_hits);TAKE_PROFILE(slowpath_hits);
#undef TAKE_PROFILE
}

static uint32_t g_pixels[PANEL_W * PANEL_H];
/* The real output: the VDP2 composite at its native size, scaled to the
 * window. The debug panel is still available on F1, but it is a development
 * view -- what a Saturn actually puts on the screen is this. */
static uint32_t g_frame[704 * 512];
static int      g_debug;

/* Saturn RGB555 (bit 15 = opaque) -> ARGB8888. */
static uint32_t rgb555(uint16_t p)
{
    uint32_t r = (p      ) & 0x1F;
    uint32_t g = (p >>  5) & 0x1F;
    uint32_t b = (p >> 10) & 0x1F;
    r = (r << 3) | (r >> 2);
    g = (g << 3) | (g >> 2);
    b = (b << 3) | (b >> 2);
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

/* VDP2 back-screen colour. BKTAU/BKTAL (0x25F800AC/AE) point into VDP2 VRAM. */
static uint32_t back_colour(saturn *s)
{
    uint16_t bktau = s->vdp2_reg[0xAC >> 1];
    uint16_t bktal = s->vdp2_reg[0xAE >> 1];
    uint32_t addr  = (((uint32_t)(bktau & 0x7) << 16) | bktal) << 1;
    if (addr + 1 < VDP2_VRAM_SZ) {
        uint16_t c = (uint16_t)((s->vdp2_vram[addr] << 8) | s->vdp2_vram[addr + 1]);
        if (c) return rgb555(c);
    }
    return 0xFF000000u;
}

static void compose(saturn *s)
{
    /* The buffer being displayed is the one that is not the draw target. */
    const uint8_t *fb = s->vdp1_fb[s->fb_draw ^ 1];
    uint32_t back = back_colour(s);

    for (int y = 0; y < FB_H; y++) {
        for (int x = 0; x < FB_W; x++) {
            uint32_t o = (uint32_t)(y * FB_W + x) * 2u;
            uint16_t p = (uint16_t)((fb[o] << 8) | fb[o + 1]);
            g_pixels[y * FB_W + x] = p ? rgb555(p) : back;
        }
    }
}

/* Display size from VDP2 TVMD (0x25F80000). */

/* Keyboard -> Saturn digital pad.
 *
 * INTBACK peripheral data, the form the BIOS and games actually read
 * (smpc.c intback_peripheral inverts these, so here they are ACTIVE HIGH):
 *   byte 1 (pad1_lo): b7 Right b6 Left b5 Down b4 Up b3 Start b2 A b1 C b0 B
 *   byte 2 (pad1_hi): b7 R     b6 X    b5 Y    b4 Z  b3 L
 */
/* Gamepad support (PS5 DualSense HIDAPI + generic SDL2 GameController).
 *
 * Three selectable Saturn mappings (configured in F1 -> Input & Motion and
 * persisted in settings.ini under [Input] ControllerLayout):
 *
 *   0: PS5 / Princess Crown (default)
 *      Cross=C (Atk/Confirm), Circle=B (Guard/Cancel), Square=A (Item Wheel),
 *      Triangle=Y, L1/R1=L/R (Map/Bags/L+R Transform), L2/R2=X/Z, Options=Start
 *   1: PS5 / Vanillaware (Sq=Atk)
 *      Square=C (Atk/Confirm), Cross=A (Item Wheel), Circle=B (Guard/Cancel),
 *      Triangle=Y, L1/R1=L/R, L2/R2=X/Z, Options=Start
 *   2: Saturn Classic (6-Button)
 *      Cross=A, Circle=B, R1=C, Square=X, Triangle=Y, L1=Z, L2/R2=L/R, Options=Start
 *
 * DualSense convenience hotkeys (Create/Share suppresses Saturn buttons while held):
 *   Touchpad click / PS button / Create+Triangle : Toggle F1 Settings menu
 *   R3 / Create+Options                          : Toggle F4 Fast-Forward
 *   Create+R1 / Create+L1                        : Save / Load State (F5 / F7)
 *   Create+D-Pad Right / Left                    : Next / Previous State Slot (F6)
 *
 * SATURN_PAD=0 ignores controllers entirely. */
static SDL_GameController *g_pad;
static char g_pad_label[128];
static int  g_pad_l2_on, g_pad_r2_on;

typedef struct pad_host_state {
    int dpad_up, dpad_down, dpad_left, dpad_right;
    int btn_a, btn_b, btn_x, btn_y;          /* PS5: Cross, Circle, Square, Triangle */
    int btn_l1, btn_r1, btn_start, btn_back; /* PS5: L1, R1, Options, Create */
    Sint16 axis_lx, axis_ly;
    Sint16 axis_l2, axis_r2;
} pad_host_state;

static uint8_t signed_axis_byte(Sint16 axis)
{
    int value = (int)axis + 32768;
    return (uint8_t)((value * 255 + 32767) / 65535);
}

static uint8_t trigger_axis_byte(Sint16 axis)
{
    int value = axis;
    if (value <= 0) return 0;
    if (value >= 32767) return 255;
    return (uint8_t)((value * 255 + 16383) / 32767);
}

static const char *pad_type_label(SDL_GameControllerType type)
{
    switch (type) {
    case SDL_CONTROLLER_TYPE_PS5: return "PS5 DualSense";
    case SDL_CONTROLLER_TYPE_PS4: return "PS4 DualShock 4";
    case SDL_CONTROLLER_TYPE_PS3: return "PS3 Controller";
    case SDL_CONTROLLER_TYPE_XBOXONE: return "Xbox One/Series";
    case SDL_CONTROLLER_TYPE_XBOX360: return "Xbox 360";
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO: return "Switch Pro";
    case SDL_CONTROLLER_TYPE_VIRTUAL: return "Virtual Pad";
    default: return "Gamepad";
    }
}

static const char *pad_layout_name(int layout)
{
    switch (layout) {
    case 1: return "PS5 / Vanillaware (Sq=Atk)";
    case 2: return "Saturn Classic (6-Button)";
    default: return "PS5 / Princess Crown";
    }
}

static int pad_type_priority(SDL_GameControllerType type)
{
    switch (type) {
    case SDL_CONTROLLER_TYPE_PS5: return 100;
    case SDL_CONTROLLER_TYPE_PS4: return 85;
    case SDL_CONTROLLER_TYPE_PS3: return 80;
    case SDL_CONTROLLER_TYPE_VIRTUAL: return 10;
    default: return 50;
    }
}

static void pad_open_index(int index, int layout)
{
    SDL_GameController *pad = SDL_GameControllerOpen(index);
    if (!pad) return;
    if (g_pad) SDL_GameControllerClose(g_pad);
    g_pad = pad;
    g_pad_l2_on = g_pad_r2_on = 0;
    {
        SDL_GameControllerType type = SDL_GameControllerGetType(g_pad);
        const char *name = SDL_GameControllerName(g_pad);
        const char *kind = pad_type_label(type);
        if (name && *name)
            snprintf(g_pad_label, sizeof g_pad_label, "%s (%s)", name, kind);
        else
            snprintf(g_pad_label, sizeof g_pad_label, "%s", kind);
        fprintf(stderr, "[pad] %s connected [layout: %s]\n",
                g_pad_label, pad_layout_name(layout));
    }
}

static void pad_open_first(int layout)
{
    int i, best = -1, best_prio = -1;
    if (g_pad) return;
    for (i = 0; i < SDL_NumJoysticks(); i++) {
        int prio;
        if (!SDL_IsGameController(i)) continue;
        prio = pad_type_priority(SDL_GameControllerTypeForIndex(i));
        if (prio > best_prio) {
            best_prio = prio;
            best = i;
        }
    }
    if (best >= 0) pad_open_index(best, layout);
}

static void pad_on_added(int device_index, int layout)
{
    if (!SDL_IsGameController(device_index)) return;
    if (!g_pad) {
        pad_open_index(device_index, layout);
        return;
    }
    /* Prefer a newly connected PS5/physical controller over a lower-priority
     * or virtual pad that happened to enumerate first. */
    if (pad_type_priority(SDL_GameControllerTypeForIndex(device_index)) >
        pad_type_priority(SDL_GameControllerGetType(g_pad))) {
        pad_open_index(device_index, layout);
    }
}

static void pad_close(SDL_JoystickID which, int layout)
{
    if (!g_pad) return;
    if (SDL_JoystickInstanceID(
            SDL_GameControllerGetJoystick(g_pad)) != which) return;
    SDL_GameControllerClose(g_pad);
    g_pad = NULL;
    g_pad_label[0] = '\0';
    g_pad_l2_on = g_pad_r2_on = 0;
    fprintf(stderr, "[pad] disconnected\n");
    pad_open_first(layout);
}

static void pad_map_host_to_saturn(const pad_host_state *in, int layout,
                                   int pad1_analog, int *io_l2_on, int *io_r2_on,
                                   uint8_t *io_lo, uint8_t *io_hi,
                                   uint8_t *out_x, uint8_t *out_y,
                                   uint8_t *out_l, uint8_t *out_r)
{
    const Sint16 dead = 8000;
    uint8_t l_val = trigger_axis_byte(in->axis_l2);
    uint8_t r_val = trigger_axis_byte(in->axis_r2);
    uint8_t on_th  = pad1_analog ? 145u : 64u;
    uint8_t off_th = pad1_analog ?  85u : 32u;
    int l2_on, r2_on;

    *out_x = signed_axis_byte(in->axis_lx);
    *out_y = signed_axis_byte(in->axis_ly);
    *out_l = l_val;
    *out_r = r_val;

    /* Real 3D Control Pad hysteresis (145/85) in analog mode; snappy digital
     * trigger threshold (64/32, ~25% pull) for Standard Digital Pad games. */
    l2_on = l_val >= on_th || (l_val > off_th && *io_l2_on);
    r2_on = r_val >= on_th || (r_val > off_th && *io_r2_on);
    *io_l2_on = l2_on;
    *io_r2_on = r2_on;

    /* Hold Create/Share to use hotkey chords without leaking Saturn inputs. */
    if (in->btn_back) return;

    /* In standard-pad mode the host stick remains a D-pad convenience.
     * A 3D Control Pad reports the stick as full-range X/Y and keeps its
     * physical D-pad separate, matching the real peripheral. */
    if (in->dpad_right || (!pad1_analog && in->axis_lx >  dead)) *io_lo |= 0x80;
    if (in->dpad_left  || (!pad1_analog && in->axis_lx < -dead)) *io_lo |= 0x40;
    if (in->dpad_down  || (!pad1_analog && in->axis_ly >  dead)) *io_lo |= 0x20;
    if (in->dpad_up    || (!pad1_analog && in->axis_ly < -dead)) *io_lo |= 0x10;
    if (in->btn_start)                                           *io_lo |= 0x08;

    if (layout == 2) {
        /* Saturn Classic (6-Button): Cross=A, Circle=B, R1=C, Square=X,
         * Triangle=Y, L1=Z, L2=L, R2=R. */
        if (in->btn_a)  *io_lo |= 0x04;   /* Saturn A */
        if (in->btn_b)  *io_lo |= 0x01;   /* Saturn B */
        if (in->btn_r1) *io_lo |= 0x02;   /* Saturn C */
        if (in->btn_x)  *io_hi |= 0x40;   /* Saturn X */
        if (in->btn_y)  *io_hi |= 0x20;   /* Saturn Y */
        if (in->btn_l1) *io_hi |= 0x10;   /* Saturn Z */
        if (l2_on)      *io_hi |= 0x08;   /* Saturn L */
        if (r2_on)      *io_hi |= 0x80;   /* Saturn R */
    } else if (layout == 1) {
        /* PS5 / Vanillaware (Sq=Atk): Square=C (Attack/Confirm), Cross=A
         * (Item Wheel), Circle=B (Guard/Cancel), Triangle=Y, L1/R1=L/R,
         * L2/R2=X/Z (or L/R in 3D analog mode). */
        if (in->btn_a)  *io_lo |= 0x04;   /* Saturn A (Item Wheel) */
        if (in->btn_b)  *io_lo |= 0x01;   /* Saturn B (Guard / Cancel) */
        if (in->btn_x)  *io_lo |= 0x02;   /* Saturn C (Attack / Confirm) */
        if (in->btn_y)  *io_hi |= 0x20;   /* Saturn Y */
        if (in->btn_l1) *io_hi |= 0x08;   /* Saturn L */
        if (in->btn_r1) *io_hi |= 0x80;   /* Saturn R */
        if (l2_on)      *io_hi |= pad1_analog ? 0x08 : 0x40; /* L (3D) or X */
        if (r2_on)      *io_hi |= pad1_analog ? 0x80 : 0x10; /* R (3D) or Z */
    } else {
        /* PS5 / Princess Crown (default): Cross=C (Attack/Confirm/Talk),
         * Circle=B (Guard/Evade/Cancel), Square=A (Item Wheel), Triangle=Y,
         * L1/R1=L/R (Map/Bags/L+R Transform), L2/R2=X/Z (or L/R in 3D mode). */
        if (in->btn_x)  *io_lo |= 0x04;   /* Saturn A (Item Wheel) */
        if (in->btn_b)  *io_lo |= 0x01;   /* Saturn B (Guard / Evade / Cancel) */
        if (in->btn_a)  *io_lo |= 0x02;   /* Saturn C (Attack / Confirm / Talk) */
        if (in->btn_y)  *io_hi |= 0x20;   /* Saturn Y */
        if (in->btn_l1) *io_hi |= 0x08;   /* Saturn L */
        if (in->btn_r1) *io_hi |= 0x80;   /* Saturn R */
        if (l2_on)      *io_hi |= pad1_analog ? 0x08 : 0x40; /* L (3D) or X */
        if (r2_on)      *io_hi |= pad1_analog ? 0x80 : 0x10; /* R (3D) or Z */
    }
}

static void poll_pad(saturn *s, int layout)
{
    const Uint8 *k = SDL_GetKeyboardState(NULL);
    uint8_t lo = 0, hi = 0;

    if (k[SDL_SCANCODE_RIGHT] || k[SDL_SCANCODE_D]) lo |= 0x80;
    if (k[SDL_SCANCODE_LEFT]  || k[SDL_SCANCODE_A]) lo |= 0x40;
    if (k[SDL_SCANCODE_DOWN]  || k[SDL_SCANCODE_S]) lo |= 0x20;
    if (k[SDL_SCANCODE_UP]    || k[SDL_SCANCODE_W]) lo |= 0x10;
    if (k[SDL_SCANCODE_RETURN])                     lo |= 0x08;  /* Start */
    if (k[SDL_SCANCODE_Z])                          lo |= 0x04;  /* A     */
    if (k[SDL_SCANCODE_C])                          lo |= 0x02;  /* C     */
    if (k[SDL_SCANCODE_X])                          lo |= 0x01;  /* B     */

    if (k[SDL_SCANCODE_E])                          hi |= 0x80;  /* R     */
    if (k[SDL_SCANCODE_R])                          hi |= 0x40;  /* X     */
    if (k[SDL_SCANCODE_T])                          hi |= 0x20;  /* Y     */
    if (k[SDL_SCANCODE_Y])                          hi |= 0x10;  /* Z     */
    if (k[SDL_SCANCODE_Q])                          hi |= 0x08;  /* L     */

    /* Controller input is OR-ed onto the keyboard, so both stay live and a
     * player can use either without a mode switch. */
    if (g_pad) {
        #define BTN(b) SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_##b)
        pad_host_state st;
        st.dpad_up    = BTN(DPAD_UP);
        st.dpad_down  = BTN(DPAD_DOWN);
        st.dpad_left  = BTN(DPAD_LEFT);
        st.dpad_right = BTN(DPAD_RIGHT);
        st.btn_a      = BTN(A);
        st.btn_b      = BTN(B);
        st.btn_x      = BTN(X);
        st.btn_y      = BTN(Y);
        st.btn_l1     = BTN(LEFTSHOULDER);
        st.btn_r1     = BTN(RIGHTSHOULDER);
        st.btn_start  = BTN(START);
        st.btn_back   = BTN(BACK);
        st.axis_lx    = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX);
        st.axis_ly    = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY);
        st.axis_l2    = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
        st.axis_r2    = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
        #undef BTN
        pad_map_host_to_saturn(&st, layout, s->pad1_analog,
                               &g_pad_l2_on, &g_pad_r2_on,
                               &lo, &hi,
                               &s->pad1_x, &s->pad1_y,
                               &s->pad1_l, &s->pad1_r);
    }

    s->pad1_lo = lo;
    s->pad1_hi = hi;
}

static void display_size(saturn *s, int *w, int *h)
{
    uint16_t tvmd = s->vdp2_reg[0];
    static const int hw[4] = { 320, 352, 640, 704 };
    static const int vh[4] = { 224, 240, 256, 256 };
    *w = hw[tvmd & 1 ? 1 : 0];
    *h = vh[(tvmd >> 4) & 3];
    if (*w <= 0 || *w > FB_W) *w = 320;
    if (*h <= 0 || *h > FB_H) *h = 224;
}


/* SDL audio callback: runs on SDL's thread, so it only moves the ring's READ
 * pointer while the runtime thread only moves the write pointer. Never alter
 * the source rate here: adaptive resampling hid underruns by changing pitch.
 * Buffer a short lead, drain at the SCSP's exact 44.1 kHz, and ramp only the
 * edge of a genuine underrun so it cannot become a full-scale click. */
/* SATURN_SNDBUF=<frames>: audio lead in frames. Lower = less latency, more
 * risk of an underrun ramp; higher = smoother under load but laggier. */
static uint32_t snd_target(void)
{
    static uint32_t v;
    if (!v) {
        const char *e = getenv("SATURN_SNDBUF");
        v = e ? (uint32_t)strtoul(e, NULL, 0) : SND_TARGET;
        if (v < 256u)  v = 256u;
        if (v > 8192u) v = 8192u;
    }
    return v;
}

/* Sleep most of a field deadline, then use the performance counter for the
 * short final phase. Eco mode (used on integrated GPUs) tightens the sleep
 * margin and yields the thread until the final 0.5 ms to lower laptop CPU draw. */
static void pace_until(uint64_t deadline, uint64_t freq, int eco)
{
    uint64_t now = SDL_GetPerformanceCounter();
    if (now >= deadline) return;
    {
        double remain = (double)(deadline - now) / (double)freq;
        double margin = eco ? 0.0015 : 0.003;
        if (remain > margin + 0.001) {
            Uint32 ms = (Uint32)((remain - margin) * 1000.0);
            if (ms) SDL_Delay(ms);
        }
    }
    while ((now = SDL_GetPerformanceCounter()) < deadline) {
#ifdef _WIN32
        if (eco && (deadline - now) > freq / 2000u) SwitchToThread();
        else YieldProcessor();
#endif
    }
}

#define FRAMEPROF_CAP 2048u
static double frameprof_interval_ms[FRAMEPROF_CAP];
static unsigned frameprof_count;
static uint64_t frameprof_last_present;
static double frameprof_emu_ms, frameprof_render_ms, frameprof_wait_ms, frameprof_present_ms;
static uint64_t frameprof_late;

static double interpolation_intervals[600];
static unsigned interpolation_samples;
static uint64_t interpolation_last;
static int compare_double(const void *aa, const void *bb)
{
    double a = *(const double *)aa, b = *(const double *)bb;
    return (a > b) - (a < b);
}

static void frameprof_add(uint64_t present_tick, uint64_t freq,
                          uint64_t emu_begin, uint64_t emu_end,
                          uint64_t render_end, uint64_t present_begin,
                          unsigned report_every,
                          double target_secs)
{
    double interval_ms = 0.0;
    uint64_t prev_present = frameprof_last_present;
    if (prev_present)
        interval_ms = 1000.0 * (double)(present_tick - prev_present) /
                      (double)freq;
    frameprof_last_present = present_tick;
    if (!interval_ms) return;

    double emu_ms = 1000.0 * (double)(emu_end - emu_begin) / (double)freq;
    double render_ms = 1000.0 * (double)(render_end - emu_end) / (double)freq;
    double wait_ms = 1000.0 * (double)(present_begin - render_end) / (double)freq;
    double present_ms = 1000.0 * (double)(present_tick - present_begin) / (double)freq;
    if (interval_ms > 28.0 && getenv("SATURN_VK_TIMING")) {
        double gap_ms = emu_begin >= prev_present
            ? 1000.0 * (double)(emu_begin - prev_present) / (double)freq : 0.0;
        fprintf(stderr, "[spike] interval=%.2fms gap/ev=%.2f emu=%.2f render=%.2f wait=%.2f present=%.2f\n",
                interval_ms, gap_ms, emu_ms, render_ms, wait_ms, present_ms);
    }

    if (frameprof_count < FRAMEPROF_CAP)
        frameprof_interval_ms[frameprof_count++] = interval_ms;
    frameprof_emu_ms += emu_ms;
    frameprof_render_ms += render_ms;
    frameprof_wait_ms += wait_ms;
    frameprof_present_ms += present_ms;
    if (interval_ms > target_secs * 1500.0) frameprof_late++;

    if (frameprof_count >= report_every) {
        double sorted[FRAMEPROF_CAP];
        unsigned n = frameprof_count;
        memcpy(sorted, frameprof_interval_ms, n * sizeof sorted[0]);
        qsort(sorted, n, sizeof sorted[0], compare_double);
        fprintf(stderr,
                "[frame] %u presented | interval ms p50 %.3f p95 %.3f p99 %.3f worst %.3f late %llu "
                "| avg emu %.3f render %.3f wait %.3f present %.3f\n",
                n, sorted[(n - 1u) * 50u / 100u], sorted[(n - 1u) * 95u / 100u],
                sorted[(n - 1u) * 99u / 100u], sorted[n - 1u],
                (unsigned long long)frameprof_late,
                frameprof_emu_ms / n, frameprof_render_ms / n,
                frameprof_wait_ms / n,
                frameprof_present_ms / n);
        frameprof_count = 0;
        frameprof_emu_ms = frameprof_render_ms = 0.0;
        frameprof_wait_ms = frameprof_present_ms = 0.0;
        frameprof_late = 0;
    }
}

static SDL_atomic_t audio_missing_frames, audio_underruns, audio_gain, audio_fast_forward;

static void audio_cb(void *user, Uint8 *stream, int len)
{
    saturn *s = (saturn *)user;
    uint32_t frames = (uint32_t)len / 4u;         /* stereo, 16-bit */
    int16_t *out = (int16_t *)stream;
    static int primed;
    uint32_t fill = (s->snd_wp + SATURN_AUDIO_RING_FRAMES - s->snd_rp) % SATURN_AUDIO_RING_FRAMES;
    uint32_t got, i;
    uint32_t target = snd_target();

    if (SDL_AtomicGet(&audio_fast_forward)) {
        /* Keep the audio ring trimmed to a fresh target lead while muting
         * host output during fast-forward, so resuming normal speed has no
         * crackle or multi-second audio lag. */
        if (fill > target)
            s->snd_rp = (s->snd_rp + (fill - target)) % SATURN_AUDIO_RING_FRAMES;
        SDL_memset(stream, 0, (size_t)len);
        return;
    }

    if (!primed) {
        if (fill < target) {
            SDL_AtomicAdd(&audio_missing_frames, (int)frames);
            SDL_memset(stream, 0, (size_t)len);
            return;
        }
        primed = 1;
    }

    got = sound_drain(s, out, frames);
    if (got < frames) {
        SDL_AtomicAdd(&audio_missing_frames, (int)(frames - got));
        SDL_AtomicAdd(&audio_underruns, 1);
        uint32_t fade = frames - got;
        int16_t last_l = got ? out[(got - 1u) * 2u + 0u] : 0;
        int16_t last_r = got ? out[(got - 1u) * 2u + 1u] : 0;
        if (fade > 64u) fade = 64u;
        for (i = 0; i < fade; i++) {
            uint32_t gain = fade - i - 1u;
            out[(got + i) * 2u + 0u] = (int16_t)((int32_t)last_l * (int32_t)gain / (int32_t)fade);
            out[(got + i) * 2u + 1u] = (int16_t)((int32_t)last_r * (int32_t)gain / (int32_t)fade);
        }
        SDL_memset(out + (got + fade) * 2u, 0,
                   (size_t)(frames - got - fade) * 4u);
        primed = 0;
    }
    /* Playback gain belongs to the host output. The SCSP ring, CD audio and
     * diagnostic WAV recordings retain their original samples and timing. */
    int gain = SDL_AtomicGet(&audio_gain);
    if (!gain) SDL_memset(stream, 0, (size_t)len);
    else if (gain != 100)
        for (i = 0; i < frames * 2u; ++i)
            out[i] = (int16_t)((int32_t)out[i] * gain / 100);
}

static int apply_window_mode(SDL_Window *window, saturn_vk_renderer *vk,
                             int fullscreen, int width, int height)
{
    if (SDL_SetWindowFullscreen(window, 0) != 0) return 0;
    if (!fullscreen) {
        SDL_SetWindowBordered(window, SDL_TRUE);
        SDL_SetWindowSize(window, width, height);
        return 1;
    }
#ifdef _WIN32
    /* Intel Windows Vulkan WSI (DirectFlip / Independent Flip) stalls
     * vkAcquireNextImageKHR for 25-570 ms every 15 frames when a borderless
     * swapchain matches the exact monitor size. Only needed if the D3D11/DXGI
     * zero-copy presentation bridge is disabled (e.g. SATURN_VK_DXGI=0). */
    if (vk && saturn_vk_is_integrated(vk) && !saturn_vk_uses_dxgi(vk)) {
        int disp = SDL_GetWindowDisplayIndex(window);
        SDL_Rect b;
        if (disp < 0) disp = 0;
        if (SDL_GetDisplayBounds(disp, &b) == 0 && b.w > 0 && b.h > 0) {
            SDL_SetWindowBordered(window, SDL_FALSE);
            SDL_SetWindowPosition(window, b.x, b.y);
            SDL_SetWindowSize(window, b.w, b.h + 1);
            return 1;
        }
    }
#endif
    (void)vk;
    SDL_SetWindowSize(window, width, height);
    return SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN_DESKTOP) == 0;
}

static void settings_apply(SDL_Window *window, saturn_vk_renderer *vk,
    saturn_runtime_settings *current, saturn_runtime_settings next,
    unsigned changed)
{
    char error[512] = {0};
    saturn_settings_normalize(&next);
    unsigned quality = GAME_OVERLAY_INTERNAL_SCALE | GAME_OVERLAY_TEXTURE_FILTER |
                       GAME_OVERLAY_ANTIALIASING | GAME_OVERLAY_MODEL_SMOOTHING |
                       GAME_OVERLAY_ASPECT_MODE | GAME_OVERLAY_PRESENT_FILTER |
                       GAME_OVERLAY_MESH_TRANSPARENCY | GAME_OVERLAY_PIXEL_UPSCALER |
                       GAME_OVERLAY_CRT_MODE | GAME_OVERLAY_COLOR_MODE;
    if (vk && (changed & quality) && !saturn_vk_set_quality(vk, &next, error, sizeof error)) {
        next.internal_scale = current->internal_scale;
        next.texture_filter = current->texture_filter;
        next.antialiasing = current->antialiasing;
        next.model_smoothing = current->model_smoothing;
        next.aspect_mode = current->aspect_mode;
        next.present_filter = current->present_filter;
        next.mesh_transparency = current->mesh_transparency;
        next.pixel_upscaler = current->pixel_upscaler;
        next.crt_mode = current->crt_mode;
        next.color_mode = current->color_mode;
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Rendering setting unavailable", error, window);
    }
    if (vk && (changed & GAME_OVERLAY_INTERPOLATION)) {
        if (!next.interpolation) saturn_vk_interpolation_disable(vk);
        else if (!saturn_vk_interpolation_enable(vk)) {
            next.interpolation = 0;
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Interpolation unavailable",
                                     "Could not allocate interpolation history.", window);
        }
    }
    if (changed & (GAME_OVERLAY_WINDOW | GAME_OVERLAY_FULLSCREEN)) {
        int ok = apply_window_mode(window, vk, next.fullscreen, next.window_width, next.window_height);
        if (!ok) {
            next.fullscreen = !!(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN);
            SDL_GetWindowSize(window, &next.window_width, &next.window_height);
            fprintf(stderr, "[settings] window change failed: %s\n", SDL_GetError());
        }
    }
    SDL_AtomicSet(&audio_gain, next.muted ? 0 : next.volume);
    if (changed & GAME_OVERLAY_CONTROLLER_LAYOUT) {
        fprintf(stderr, "[pad] layout: %s\n", pad_layout_name(next.controller_layout));
    }
    *current = next;
}

static int save_bup_atomic(const saturn *s, const char *path)
{
    char tmp[540];
    FILE *bf;
    size_t written;
    if (!path || !path[0]) return 0;
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    bf = fopen(tmp, "wb");
    if (!bf) return 0;
    written = fwrite(s->bup, 1, BUP_SIZE, bf);
    if (fflush(bf) != 0) written = 0;
    fclose(bf);
    if (written != BUP_SIZE) {
        remove(tmp);
        return 0;
    }
#ifdef _WIN32
    if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        remove(tmp);
        return 0;
    }
#else
    if (rename(tmp, path) != 0) {
        remove(tmp);
        return 0;
    }
#endif
    return 1;
}

static void settings_save_error(SDL_Window *window)
{
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Settings could not be saved",
        "The setting is active for this session, but the shared settings file could not be written.", window);
}

typedef struct diagnostics_window {
    SDL_Window *window;
    SDL_Renderer *renderer;
    SDL_Texture *texture;
} diagnostics_window;

static void diagnostics_close(diagnostics_window *view)
{
    if (view->texture) SDL_DestroyTexture(view->texture);
    if (view->renderer) SDL_DestroyRenderer(view->renderer);
    if (view->window) SDL_DestroyWindow(view->window);
    memset(view, 0, sizeof *view);
}

static void diagnostics_toggle(diagnostics_window *view)
{
    if (view->window) { diagnostics_close(view); return; }
    view->window = SDL_CreateWindow("SaturnRecomp Diagnostics", SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED, PANEL_W, PANEL_H, SDL_WINDOW_RESIZABLE);
    if (view->window) view->renderer = SDL_CreateRenderer(view->window, -1, SDL_RENDERER_SOFTWARE);
    if (view->renderer) view->texture = SDL_CreateTexture(view->renderer,
        SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, PANEL_W, PANEL_H);
    if (!view->texture) {
        fprintf(stderr, "[diagnostics] window unavailable: %s\n", SDL_GetError());
        diagnostics_close(view);
    }
}

static void diagnostics_render(diagnostics_window *view, saturn *s)
{
    if (!view->texture) return;
    debugview_render(s, g_pixels, PANEL_W, PANEL_H);
    SDL_UpdateTexture(view->texture, NULL, g_pixels, PANEL_W * (int)sizeof(uint32_t));
    SDL_RenderClear(view->renderer);
    SDL_RenderCopy(view->renderer, view->texture, NULL, NULL);
    SDL_RenderPresent(view->renderer);
}

int main(int argc, char **argv)
{
    game_config g;
    disc d;
    iso_fs fs;
    saturn_ip ip;
    saturn *s = &g_sys;
    const iso_entry *first_read = NULL;
    void *image = NULL;
    size_t image_size = 0;
    uint32_t load_addr = 0, entry = 0, sp;

    SDL_Window   *win = NULL;
    SDL_Renderer *ren = NULL;
    SDL_Texture  *tex = NULL;
    SDL_Texture  *frametex = NULL;
    saturn_vk_renderer *vk = NULL;
    game_overlay *overlay = NULL;
    diagnostics_window diagnostics = {0};
    saturn_runtime_settings settings;
    char settings_path[4096] = {0};
    int use_vk = 0;
    char vk_error[512] = {0};
    int           g_texw = 0, g_texh = 0;
    int running = 1, paused = 0;
    Uint64 settings_save_at = 0;
    Uint64 bup_save_at = 0;
    unsigned settings_save_retries = 0;
    int release_overlay_input = 0;
    int no_bios = 0;
    int bios_boot = 0;
    uint64_t frame = 0, prof_next = 180, prof_interval = 180, prof_frame_mark = 0;
    SDL_AudioDeviceID audio_dev = 0;

    /* Field pacing state. One emulated field is always paired with one host
     * presentation; the frontend never catches up by silently skipping
     * intermediate pictures. */
    uint64_t perf_freq = 1, field_deadline = 0, fps_mark = 0, fps_count = 0, prof_mark = 0;
    double   field_secs = (double)(CYC_PER_LINE * LINES_TOTAL) /
                          (double)MASTER_CLOCK_NTSC;
    double   cur_fps = 0.0, audio_correction = 0.0;
    uint64_t title_mark = 0;
    int      have_frame = 0, uncapped = 0, fast_forward = 0, headless = 0, profile = 0, frame_profile = 0;
    int      state_slot = 1, pending_state_op = 0;
    char     state_dir[512] = "";
    char     state_toast[96] = "";
    Uint64   state_toast_until = 0;
    uint32_t game_hash = 0;
    uint64_t test_save_frame = 0, test_load_frame = 0;
    int      test_save_done = 0, test_load_done = 0;
    const char *test_state_path = getenv("SATURN_TEST_STATE_PATH");
    if (getenv("SATURN_TEST_SAVESTATE_FRAME"))
        test_save_frame = strtoull(getenv("SATURN_TEST_SAVESTATE_FRAME"), NULL, 0);
    if (getenv("SATURN_TEST_LOADSTATE_FRAME"))
        test_load_frame = strtoull(getenv("SATURN_TEST_LOADSTATE_FRAME"), NULL, 0);
    unsigned frameprof_interval = 300;
    uint64_t max_frames = 0;
    unsigned present_hz=0;
    field_worker worker={0};int worker_pending=0,field_ready=0;
    geometry_clock presentation_clock={0,MASTER_CLOCK_NTSC,CYC_PER_LINE*LINES_TOTAL,120};
    uint64_t presentation_deadline=0,presentation_total=0,presentation_mark=0,presentation_mark_count=0;
    double presentation_fps=0;
    if(getenv("SATURN_PRESENT_HZ"))present_hz=(unsigned)atoi(getenv("SATURN_PRESENT_HZ"));
    if(present_hz && (present_hz<60 || present_hz>240)) {fprintf(stderr,"SATURN_PRESENT_HZ must be 60..240\n");return 2;}
    presentation_clock.hz=present_hz;

    if (argc < 2) {
        fprintf(stderr,
            "usage: saturnwin <games/<name>/game.toml> [nobios]\n"
            "  F1 = settings, F2 = interpolation, F4 = fast-forward, F5 = save state, F6 = slot, F7 = load state, space = pause, esc = quit\n");
        return 2;
    }
    /* A field is LINES_TOTAL scanlines of machine time now, so there is no
     * instructions-per-frame knob: SATURN_SLICE tunes the interleave. */
    for (int k = 1; k < argc; k++)
        if (!strcmp(argv[k], "nobios")) no_bios = 1;

    if (gc_load(&g, argv[1]) != 0) { fprintf(stderr, "error: %s\n", g.err); return 1; }
    if (disc_open(&d, g.disc) != 0) { fprintf(stderr, "error: %s\n", d.err); return 1; }
    if (ip_read(&d, &ip) != 0) { fprintf(stderr, "error: not a Saturn disc\n"); return 1; }
    if (iso_read(&d, &fs) != 0) { fprintf(stderr, "error: %s\n", d.err); return 1; }

    for (int i = 0; i < g.nmodules && !first_read; i++) {
        if (!g.modules[i].is_first_read) continue;
        for (int j = 0; j < fs.nentries; j++)
            if (!fs.entries[j].is_dir &&
                strcmp(fs.entries[j].path, g.modules[i].file) == 0) {
                first_read = &fs.entries[j];
                load_addr  = g.modules[i].load_addr ? g.modules[i].load_addr
                                                    : ip.first_read_addr;
                entry      = g.modules[i].entry ? g.modules[i].entry : load_addr;
                break;
            }
    }
    if (!first_read) { fprintf(stderr, "error: no first_read module on disc\n"); return 1; }

    image = iso_extract(&d, first_read, &image_size);
    if (!image) { fprintf(stderr, "error: cannot read %s\n", first_read->path); return 1; }

    saturn_init(s);
    /* saturn_init clears the whole machine, including the console-area latch.
     * Select the region afterwards so the BIOS sees the disc's real region. */
    s->area_code = getenv("SATURN_AREA")
                 ? (uint8_t)strtoul(getenv("SATURN_AREA"), NULL, 0)
                 : saturn_area_from_ip(ip.area);
    cdb_init(s, &d, &fs);
    /* Keep the windowed runner's battery-backed SMPC and internal Backup RAM
     * state in the per-game directory beside game.toml so saves and RTC persist. */
    char bup_path[512];
    int  bup_raw = getenv("SATURN_BUPRAW") != NULL;
    bup_path[0] = '\0';
    {
        const char *toml = argv[1];
        const char *slash = strrchr(toml, '/');
        const char *bslash = strrchr(toml, 92);   /* backslash */
        const char *cut = slash > bslash ? slash : bslash;
        size_t dirlen = cut ? (size_t)(cut - toml) + 1 : 0;
        if (dirlen && dirlen < sizeof(s->smpc_state_path) - 16) {
            memcpy(s->smpc_state_path, toml, dirlen);
            strcpy(s->smpc_state_path + dirlen, "smpc.bin");
            memcpy(bup_path, toml, dirlen);
            strcpy(bup_path + dirlen, "bup.bin");
            memcpy(state_dir, toml, dirlen);
            state_dir[dirlen] = '\0';
        } else {
            strcpy(s->smpc_state_path, "smpc.bin");
            strcpy(bup_path, "bup.bin");
            state_dir[0] = '\0';
        }
        game_hash = savestate_game_hash(g.name[0] ? g.name : ip.product_no);
        smpc_persist_load(s);
        if (getenv("SATURN_SMEM")) {
            unsigned a0, b0, c0, d0;
            if (sscanf(getenv("SATURN_SMEM"), "%x,%x,%x,%x", &a0, &b0, &c0, &d0) == 4) {
                s->smem[0] = (uint8_t)a0; s->smem[1] = (uint8_t)b0;
                s->smem[2] = (uint8_t)c0; s->smem[3] = (uint8_t)d0;
                s->smpc_ste = 1;
            }
        }
        if (!bup_raw) {
            FILE *bf = fopen(bup_path, "rb");
            if (bf) {
                if (fread(s->bup, 1, BUP_SIZE, bf) != BUP_SIZE)
                    fprintf(stderr, "[bup] warning: short read on %s\n", bup_path);
                fclose(bf);
            }
        }
    }
    smpc_padseq_load_env(s);
    if (g.bios[0] && !no_bios) {
        char err[256];
        if (bios_rom_load(s, g.bios, err, sizeof(err)) != 0) {
            fprintf(stderr, "error: %s\n", err);
            return 1;
        }
        bios_reset_vector(s, &entry, &sp);
        bios_boot = 1;
        printf("BIOS %s -> reset PC 0x%08X SP 0x%08X\n", g.bios, entry, sp);
    } else {
        bios_hle_install(s);
        sp = ip.stack_m ? ip.stack_m : 0x06100000u;
        printf("no BIOS configured - using HLE stubs\n");
    }
    /* Only stand in for the IPL when there is no real BIOS. On the BIOS
     * path the IPL fetches the 1st-read itself over the CD block, and
     * pre-loading 447KB at 0x06004000 lands straight on the work area the
     * IPL is using for its own code and literals -- the window booted the
     * game over the BIOS and showed black. boot.c has always got this
     * right; this loop never had the test. */
    if (!bios_boot)
        for (size_t i = 0; i < image_size; i++)
            bus_w8(s, load_addr + (uint32_t)i, ((const uint8_t *)image)[i]);

    sh2_reset(&s->master, s, 0, entry, sp);

    /* Hybrid boot, same as boot.c: run the real BIOS until its work area is
     * built, then stand in for the IPL -- load the first-read image, stub the
     * SCU user vectors (they point into the CD player we just overwrote),
     * and jump to the game with V-Blank enabled. */
    if (bios_boot && getenv("SATURN_HANDOFF")) {
        uint32_t stop = (uint32_t)strtoul(getenv("SATURN_HANDOFF"), NULL, 0);
        uint64_t guard = 0;
        sh2 *c = &s->master;
        while (guard < (uint64_t)stop && !c->halted)
            guard += saturn_run_field(s);
        printf("handoff at BIOS PC 0x%08X after %llu instructions\n",
               c->pc, (unsigned long long)guard);
        for (size_t i = 0; i < image_size; i++)
            bus_w8(s, load_addr + (uint32_t)i, ((const uint8_t *)image)[i]);
        if (!getenv("SATURN_NOPROTECT")) {
            s->prot_lo = load_addr & 0x0FFFFFFFu;
            s->prot_hi = s->prot_lo + (uint32_t)image_size;
        }
        entry = load_addr;
        sp    = ip.stack_m ? ip.stack_m : 0x06100000u;
        if (!getenv("SATURN_NOSTUBVEC")) {
            const uint32_t stub = 0x06000F00u;
            bus_w16(s, stub + 0, 0x000B);   /* rts */
            bus_w16(s, stub + 2, 0x0009);   /* nop */
            for (uint32_t v = 0x40; v <= 0x5F; v++)
                bus_w32(s, 0x06000900u + v * 4u, stub);
        }
        s->scu_ipend = 0;
        s->scu_reg[0xA0 >> 2] = 0xFFFFFFFFu & ~0x3u;
        c->sr &= ~SR_I;
        c->pc = entry;
        c->r[15] = sp;
        bios_boot = 0;   /* the window now runs the GAME, not the BIOS UI */
    }
    uint8_t first_read_sig[256] = {0};
    size_t first_read_sig_len = image_size < sizeof first_read_sig ? image_size : sizeof first_read_sig;
    uint32_t fastboot_hash = game_hash ^ 0x46425431u; /* "FBT1" */
    if (first_read_sig_len) memcpy(first_read_sig, image, first_read_sig_len);
    if (bios_boot) {
        uint32_t h = fastboot_hash;
        for (size_t i = 0; i < BIOS_SIZE; i += 64) { h ^= s->bios[i]; h *= 16777619u; }
        for (size_t i = 0; i < first_read_sig_len; i++) { h ^= first_read_sig[i]; h *= 16777619u; }
        h ^= load_addr; h *= 16777619u;
        h ^= (uint32_t)image_size; h *= 16777619u;
        fastboot_hash = h;
    }
    free(image);

    printf("%s\n", g.name);
    if (bios_boot)
        printf("1st-read left to the IPL (CD block serves it)\n");
    else
        printf("loaded %s (%zu bytes) at 0x%08X, entry 0x%08X\n",
               first_read->path, image_size, load_addr, entry);
    printf("space = pause, f = step one frame, esc = quit\n");

    /* Windows otherwise permits a 15.6 ms scheduler tick, large enough to
     * miss an entire Saturn field when the pacer asks for a 1 ms yield. */
    SDL_SetHint(SDL_HINT_TIMER_RESOLUTION, "1");
    /* Enable native HIDAPI support for PS5 DualSense over USB & Bluetooth and
     * preserve positional face buttons (Cross=A, Circle=B, Square=X, Triangle=Y). */
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_PLAYER_LED, "1");
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");
#ifdef _WIN32
    /* Keep Vulkan's drawable and the overlay in physical pixels while SDL
     * input/window coordinates follow the monitor's logical DPI scale. */
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_SCALING, "1");
#endif
    /* GAMECONTROLLER pulls in the joystick subsystem too. A missing or broken
     * controller driver must not stop the emulator from running, so this is a
     * separate, non-fatal init rather than a flag on the one above. */
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    {
        const char *override_path = getenv("SATURN_SETTINGS_FILE");
        char *base = SDL_GetBasePath();
        snprintf(settings_path, sizeof settings_path, "%s%s",
            override_path && *override_path ? override_path : (base ? base : ""),
            override_path && *override_path ? "" : "settings.ini");
        if (base) SDL_free(base);
        saturn_settings_load(&settings, settings_path);
        /* An explicit diagnostic override, including 0, wins over persisted
         * preferences without changing the settings file at startup. */
        if (getenv("SATURN_PRESENT_HZ")) {
            settings.interpolation = present_hz != 0;
            if (present_hz) settings.target_hz = (int)present_hz;
        }
        present_hz = settings.interpolation ? (unsigned)settings.target_hz : 0;
        presentation_clock.hz = present_hz;
        SDL_AtomicSet(&audio_gain, settings.muted ? 0 : settings.volume);
    }
    /* Authentic BIOS fast-boot: skip the ~9-second Saturn logo animation by
     * loading (or building once on first launch) a validated post-IPL snapshot
     * right at 1st-read entry, while always preserving current bup.bin & smpc.bin. */
    {
        int do_skip_bios = settings.skip_bios;
        if (getenv("SATURN_SKIP_BIOS"))
            do_skip_bios = atoi(getenv("SATURN_SKIP_BIOS")) != 0;
        else if (getenv("SATURN_PADSEQ") || getenv("SATURN_PADSEQ_FILE") ||
                 getenv("SATURN_TEST_LOADSTATE_FRAME") || getenv("SATURN_NO_FASTBOOT"))
            do_skip_bios = 0;
        if (bios_boot && do_skip_bios && first_read_sig_len >= 64) {
            char fb_path[540], fb_err[256] = {0};
            uint8_t *bup_bak = (uint8_t *)malloc(BUP_SIZE);
            uint8_t smem_bak[4];
            uint8_t ste_bak = s->smpc_ste;
            memcpy(smem_bak, s->smem, sizeof smem_bak);
            if (bup_bak) memcpy(bup_bak, s->bup, BUP_SIZE);
            snprintf(fb_path, sizeof fb_path, "%sfastboot.sav", state_dir);
            if (bup_bak && savestate_load(s, fb_path, fastboot_hash, fb_err, sizeof fb_err)) {
                memcpy(s->bup, bup_bak, BUP_SIZE);
                memcpy(s->smem, smem_bak, sizeof smem_bak);
                s->smpc_ste = ste_bak;
                s->bup_dirty = 0;
                s->snd_rp = s->snd_wp = 0;
                bios_boot = 0;
                fprintf(stderr, "[boot] BIOS skipped via cache (%s -> PC %08X, field %llu)\n",
                        fb_path, s->master.pc, (unsigned long long)s->frames);
            } else if (bup_bak) {
                int reached = 0;
                fprintf(stderr, "[boot] building fast-boot cache (first run skips BIOS logo once)...\n");
                for (unsigned f = 0; f < 1200 && !s->master.halted; f++) {
                    saturn_run_field(s);
                    if (s->master.pc >= load_addr &&
                        s->master.pc < load_addr + (uint32_t)image_size) {
                        size_t m = 0;
                        while (m < first_read_sig_len &&
                               bus_r8(s, load_addr + (uint32_t)m) == first_read_sig[m])
                            m++;
                        if (m == first_read_sig_len &&
                            (sh2_aot_num_modules() == 0 || s->aot_retired > 0)) {
                            reached = 1;
                            break;
                        }
                    }
                }
                memcpy(s->bup, bup_bak, BUP_SIZE);
                memcpy(s->smem, smem_bak, sizeof smem_bak);
                s->smpc_ste = ste_bak;
                s->bup_dirty = 0;
                s->snd_rp = s->snd_wp = 0;
                if (reached) {
                    bios_boot = 0;
                    if (savestate_save(s, fb_path, fastboot_hash, fb_err, sizeof fb_err))
                        fprintf(stderr, "[boot] BIOS skipped -> game PC %08X (field %llu); cached %s\n",
                                s->master.pc, (unsigned long long)s->frames, fb_path);
                    else
                        fprintf(stderr, "[boot] BIOS skipped -> game PC %08X (cache save skipped: %s)\n",
                                s->master.pc, fb_err);
                } else {
                    fprintf(stderr, "[boot] fast-boot guard reached at PC %08X; continuing normally\n",
                            s->master.pc);
                }
            }
            free(bup_bak);
        }
    }
    if (!getenv("SATURN_PAD") || strcmp(getenv("SATURN_PAD"), "0") != 0) {
        if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0)
            fprintf(stderr, "[pad] controllers unavailable: %s\n", SDL_GetError());
        else
            pad_open_first(settings.controller_layout);
    }
    /* Open at 4:3. PANEL_W/PANEL_H size the DEBUG panel (784x372, about 2.1:1);
     * using them for the window made every game open stretched wide. */
    {
        const char *rd = getenv("SATURN_RENDERER");
        headless = getenv("SATURN_HEADLESS") != NULL;
        /* Vulkan is the production renderer. The named SDL backends remain
         * available as an explicit software oracle/capture fallback. */
        use_vk = !headless && (!rd || !*rd || !strcmp(rd, "vulkan"));
    }
    win = SDL_CreateWindow("SaturnRecomp", SDL_WINDOWPOS_CENTERED,
                           SDL_WINDOWPOS_CENTERED, settings.window_width, settings.window_height,
                           SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | (use_vk ? SDL_WINDOW_VULKAN : 0) |
                           (getenv("SATURN_VK_HIDDEN") ? SDL_WINDOW_HIDDEN : 0));
    /* The field pacer below already targets the Saturn field clock. A second host-display
     * vsync wait turns a slightly-late field into a full missed refresh and
     * can quantize 50-55 fps of work down to 30 fps. */
    if (!win) {
        fprintf(stderr, "SDL window setup failed: %s\n", SDL_GetError());
        return 1;
    }
#ifdef _WIN32
    /* Real-time presentation competes poorly with compilers, indexers and
     * sync clients at the default process class. Above Normal is deliberately
     * below HIGH/REALTIME, but gives the field/audio deadlines precedence over
     * background work. */
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
#endif
    /* SATURN_RENDERER=vulkan is the default. opengl|software|direct3d selects
     * the retained software-compositor oracle and an SDL presentation backend.
     *
     * This exists for SCREEN CAPTURE. SDL defaults to Direct3D on Windows, and
     * OBS's plain "Window Capture (BitBlt)" cannot read a D3D-composed window
     * -- it records a black rectangle. An OpenGL or software window is drawn
     * through GDI and captures fine. (The alternative, for anyone who wants to
     * keep D3D, is to set OBS's capture method to "Windows 10 (1903+)".) */
    if (use_vk) {
        vk = saturn_vk_create_with_gpu(win, s, settings.gpu_preference, vk_error, sizeof vk_error);
        if (!vk) {
            const char *rd = getenv("SATURN_RENDERER");
            if (rd && !strcmp(rd, "vulkan")) {
                fprintf(stderr, "Vulkan setup failed: %s\n", vk_error);
                return 1;
            }
            fprintf(stderr, "[video] Vulkan unavailable (%s); using software oracle\n", vk_error);
            SDL_DestroyWindow(win);
            use_vk = 0;
            win = SDL_CreateWindow("SaturnRecomp", SDL_WINDOWPOS_CENTERED,
                                   SDL_WINDOWPOS_CENTERED, settings.window_width, settings.window_height,
                                   SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
            if (!win) { fprintf(stderr, "SDL window fallback failed: %s\n", SDL_GetError()); return 1; }
        }
    }
    if (!use_vk) {
        const char *rd = getenv("SATURN_RENDERER");
        if (rd && *rd && strcmp(rd, "vulkan")) SDL_SetHint(SDL_HINT_RENDER_DRIVER, rd);
        ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED);
        /* Headless profiling and remote desktops may expose no accelerated
         * renderer. Software presentation is the oracle fallback. */
        if (!ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
        { SDL_RendererInfo ri;
          if (ren && SDL_GetRendererInfo(ren, &ri) == 0)
              fprintf(stderr, "[video] software oracle / SDL present: %s\n", ri.name); }
        tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                SDL_TEXTUREACCESS_STREAMING, PANEL_W, PANEL_H);
        if (!ren || !tex) {
            fprintf(stderr, "SDL setup failed: %s\n", SDL_GetError());
            return 1;
        }
    }
    /* Keep every F1 control reachable at the smallest output preset. */
    SDL_SetWindowMinimumSize(win, SATURN_MIN_WINDOW_WIDTH, SATURN_MIN_WINDOW_HEIGHT);
    if (settings.fullscreen &&
        !apply_window_mode(win, vk, 1, settings.window_width, settings.window_height)) {
        fprintf(stderr, "[settings] fullscreen unavailable: %s\n", SDL_GetError());
        settings.fullscreen = 0;
    }
    if (use_vk) {
        if (!saturn_vk_set_quality(vk, &settings, vk_error, sizeof vk_error)) {
            fprintf(stderr, "[video] saved rendering options unavailable: %s\n", vk_error);
            settings.internal_scale = 1;
            settings.texture_filter = settings.antialiasing = settings.model_smoothing = 0;
            settings.aspect_mode = settings.present_filter = settings.mesh_transparency = 0;
            settings.pixel_upscaler = settings.crt_mode = settings.color_mode = 0;
            saturn_vk_set_quality(vk, &settings, vk_error, sizeof vk_error);
        }
        overlay = game_overlay_create(win, vk_error, sizeof vk_error);
        if (!overlay || !saturn_vk_attach_overlay(vk, overlay, vk_error, sizeof vk_error)) {
            fprintf(stderr, "[video] settings overlay unavailable: %s\n", vk_error);
            game_overlay_destroy(overlay);
            overlay = NULL;
        }
        if (s->frames > 0)
            saturn_vk_sync_from_cpu(vk, s, vk_error, sizeof vk_error);
    }

    /* Audio. The core fills a ring from the scheduler and the callback drains
     * it at the SCSP's exact 44.1 kHz.  Pitch is never altered to hide a slow
     * field; the field path is optimized to remain ahead of the device. */
    {
        SDL_AudioSpec want, got;
        SDL_memset(&want, 0, sizeof want);
        want.freq     = 44100;
        want.format   = AUDIO_S16SYS;
        want.channels = 2;
        /* Device buffer: 512 frames is ~12 ms, half the previous 1024.
         * Combined with the smaller SND_TARGET this roughly halves the
         * input-to-sound delay. */
        want.samples  = 512;
        want.callback = audio_cb;
        want.userdata = s;
        /* allowed_changes = 0 makes SDL hand back EXACTLY this format and
         * build a converter if the device disagrees. The old call passed a
         * non-NULL `obtained` to SDL_OpenAudio, which does the opposite: it
         * lets the device dictate terms and returns its native spec with no
         * conversion layer. On WASAPI that is 48 kHz float32, so our signed
         * 16-bit frames were being read as floats -- bit patterns that land
         * in the denormal range, i.e. inaudible. That is exactly why
         * SATURN_WAV had audio in it while the window was silent. */
        audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &got, 0);
        if (!audio_dev)
            fprintf(stderr, "audio unavailable: %s (running silent)\n", SDL_GetError());
        else {
            fprintf(stderr, "[audio] device %u: %d Hz %d ch fmt 0x%04X buf %u\n",
                    (unsigned)audio_dev, got.freq, got.channels,
                    (unsigned)got.format, (unsigned)got.samples);
            SDL_PauseAudioDevice(audio_dev, 0);
        }
    }

    if(present_hz && (!use_vk || !saturn_vk_interpolation_enable(vk))) {
        if (getenv("SATURN_PRESENT_HZ")) {
            fprintf(stderr,"[interp] Vulkan interpolation initialization failed\n");return 2;
        }
        fprintf(stderr,"[interp] saved interpolation unavailable with this renderer\n");
        present_hz = 0;
        presentation_clock.hz = 0;
        settings.interpolation = 0;
    }
    perf_freq = SDL_GetPerformanceFrequency();
    if (!perf_freq) perf_freq = 1;
    fps_mark  = SDL_GetPerformanceCounter();
    prof_mark = fps_mark;
    uncapped  = getenv("SATURN_UNCAP") != NULL;
    headless  = getenv("SATURN_HEADLESS") != NULL;
    profile   = getenv("SATURN_PROF") != NULL;
    frame_profile = getenv("SATURN_FRAMEPROF") != NULL;
    if (getenv("SATURN_FRAMEPROF_INTERVAL")) {
        unsigned v = (unsigned)strtoul(getenv("SATURN_FRAMEPROF_INTERVAL"), NULL, 0);
        if (v) frameprof_interval = v > FRAMEPROF_CAP ? FRAMEPROF_CAP : v;
    }
    if (getenv("SATURN_PROF_INTERVAL")) {
        uint64_t v = strtoull(getenv("SATURN_PROF_INTERVAL"), NULL, 0);
        if (v) prof_interval = prof_next = v;
    }
    if (getenv("SATURN_MAX_FRAMES"))
        max_frames = strtoull(getenv("SATURN_MAX_FRAMES"), NULL, 0);
    { const char *fpsenv = getenv("SATURN_FPS");
      if (fpsenv) { double v = atof(fpsenv); if (v > 1.0) field_secs = 1.0 / v; } }

    frt_irq_init();
    if(use_vk) {
        worker.system=s;worker.start=SDL_CreateSemaphore(0);worker.done=SDL_CreateSemaphore(0);
        if(!worker.start||!worker.done)return 2;
        worker.thread=SDL_CreateThread(run_field_worker,"Saturn field",&worker);
        if(!worker.thread)return 2;
    }
    while (running) {
        if(worker_pending){SDL_SemWait(worker.done);worker_pending=0;field_ready=1;}

        SDL_Event e;
        unsigned previous_hz = present_hz;
        int presentation_was_active = use_vk && saturn_vk_presentation_active(vk);
        int overlay_captured = game_overlay_is_open(overlay);
        int overlay_input = overlay_captured;
        int step_one = 0, advanced;   /* fields run this iteration (always 0 or 1) */
        double pace_period = field_secs;
        uint64_t emu_begin = 0, emu_end = 0, render_end = 0;
        uint64_t present_begin = 0, present_end = 0;

        if (overlay_input) game_overlay_input_begin(overlay);
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) running = 0;
            if (e.type == SDL_WINDOWEVENT && e.window.windowID == SDL_GetWindowID(win) &&
                e.window.event == SDL_WINDOWEVENT_CLOSE) running = 0;
            if (diagnostics.window) {
                Uint32 id = SDL_GetWindowID(diagnostics.window);
                if ((e.type == SDL_WINDOWEVENT && e.window.windowID == id &&
                     e.window.event == SDL_WINDOWEVENT_CLOSE) ||
                    (e.type == SDL_KEYDOWN && e.key.windowID == id && e.key.keysym.sym == SDLK_ESCAPE)) {
                    diagnostics_close(&diagnostics);
                    continue;
                }
                if ((e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) && e.key.windowID == id) continue;
            }
            /* Hot-plug: a pad plugged in mid-session should just start
             * working, and unplugging one must not leave a dangling handle. */
            if (e.type == SDL_CONTROLLERDEVICEADDED)
                pad_on_added(e.cdevice.which, settings.controller_layout);
            if (e.type == SDL_CONTROLLERDEVICEREMOVED)
                pad_close(e.cdevice.which, settings.controller_layout);
            /* Create/Share + Triangle toggles the settings panel even when a
             * wrapper (e.g. DS4Windows / XInput) does not expose Touchpad. */
            if (overlay && e.type == SDL_CONTROLLERBUTTONDOWN &&
                e.cbutton.button == SDL_CONTROLLER_BUTTON_Y &&
                g_pad && SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_BACK)) {
                if (!overlay_input) {
                    game_overlay_input_begin(overlay);
                    overlay_input = 1;
                }
                game_overlay_toggle(overlay);
                overlay_captured = 1;
                continue;
            }
            /* A closed settings panel does no layout, input-context work or
             * drawable-size queries. Start its input frame on F1, Touchpad or PS. */
            if (overlay && !overlay_input &&
                ((e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.sym == SDLK_F1) ||
                 (e.type == SDL_CONTROLLERBUTTONDOWN &&
                  (e.cbutton.button == SDL_CONTROLLER_BUTTON_TOUCHPAD ||
                   e.cbutton.button == SDL_CONTROLLER_BUTTON_GUIDE)))) {
                game_overlay_input_begin(overlay);
                overlay_input = 1;
            }
            if (overlay_input && game_overlay_event(overlay, &e)) { overlay_captured = 1; continue; }
            if (e.type == SDL_KEYDOWN) {
                switch (e.key.keysym.sym) {
                case SDLK_ESCAPE: running = 0; break;
                case SDLK_F2:
                    if(!e.key.repeat && use_vk) {
                        saturn_runtime_settings next = settings;
                        next.interpolation = !next.interpolation;
                        settings_apply(win, vk, &settings, next, GAME_OVERLAY_INTERPOLATION);
                        settings_save_at = SDL_GetTicks64() + 250;
                        settings_save_retries = 0;
                        fprintf(stderr,"[video] interpolation %s, target %d Hz (F2)\n",
                                settings.interpolation ? "on" : "off", settings.target_hz);
                    }
                    break;
                case SDLK_F3:
                    if(!e.key.repeat && use_vk && getenv("SATURN_GEOMETRY_CAPTURE")) {
                        char start[32];
                        /* Allow both framebuffer histories to finish after
                         * enabling capture; game logic and F2 stay untouched. */
                        snprintf(start,sizeof start,"%llu",(unsigned long long)s->frames+4);
#ifdef _WIN32
                        /* SDL and the runner may use different CRT environment
                         * caches. Update the CRT read by the renderer. */
                        _putenv_s("SATURN_GEOMETRY_START",start);
#else
                        setenv("SATURN_GEOMETRY_START",start,1);
#endif
                        fprintf(stderr,"[geometry] F3 capture armed at field %s: %s\n",start,getenv("SATURN_GEOMETRY_CAPTURE"));
                    }
                    break;
                case SDLK_F4:
                    if (!e.key.repeat) {
                        fast_forward = !fast_forward;
                        SDL_AtomicSet(&audio_fast_forward, fast_forward);
                        field_deadline = 0;
                        presentation_deadline = 0;
                        audio_correction = 0.0;
                        fprintf(stderr, "[speed] fast-forward %s (F4)\n",
                                fast_forward ? "on" : "off");
                    }
                    break;
                case SDLK_F5:
                    if (!e.key.repeat) pending_state_op = 1;
                    break;
                case SDLK_F6:
                    if (!e.key.repeat) {
                        state_slot = (state_slot % 5) + 1;
                        snprintf(state_toast, sizeof state_toast, "State slot %d", state_slot);
                        state_toast_until = SDL_GetTicks64() + 2000;
                        title_mark = 0;
                        fprintf(stderr, "[state] selected slot %d (F6)\n", state_slot);
                    }
                    break;
                case SDLK_F7:
                    if (!e.key.repeat) pending_state_op = 2;
                    break;
                case SDLK_SPACE:  paused = !paused; break;
                case SDLK_f:      step_one = 1; break;
                case SDLK_F1:
                    if (!e.key.repeat) {
                        if (!use_vk) g_debug = !g_debug;
                        else if (!overlay) diagnostics_toggle(&diagnostics);
                    }
                    break;
                default: break;
                }
            }
            if (e.type == SDL_CONTROLLERBUTTONDOWN) {
                int back_held = g_pad && SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_BACK);
                if (e.cbutton.button == SDL_CONTROLLER_BUTTON_RIGHTSTICK ||
                    (back_held && e.cbutton.button == SDL_CONTROLLER_BUTTON_START)) {
                    fast_forward = !fast_forward;
                    SDL_AtomicSet(&audio_fast_forward, fast_forward);
                    field_deadline = 0;
                    presentation_deadline = 0;
                    audio_correction = 0.0;
                    fprintf(stderr, "[speed] fast-forward %s (pad)\n",
                            fast_forward ? "on" : "off");
                } else if (back_held && !game_overlay_is_open(overlay)) {
                    if (e.cbutton.button == SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) {
                        pending_state_op = 1;
                    } else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_LEFTSHOULDER) {
                        pending_state_op = 2;
                    } else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) {
                        state_slot = (state_slot % 5) + 1;
                        snprintf(state_toast, sizeof state_toast, "State slot %d", state_slot);
                        state_toast_until = SDL_GetTicks64() + 2000;
                        title_mark = 0;
                        fprintf(stderr, "[state] selected slot %d (pad)\n", state_slot);
                    } else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_LEFT) {
                        state_slot = ((state_slot + 3) % 5) + 1;
                        snprintf(state_toast, sizeof state_toast, "State slot %d", state_slot);
                        state_toast_until = SDL_GetTicks64() + 2000;
                        title_mark = 0;
                        fprintf(stderr, "[state] selected slot %d (pad)\n", state_slot);
                    }
                }
            }
        }
        if (overlay_input) game_overlay_input_end(overlay);
        if (overlay_input) {
            static const game_overlay_resolution resolutions[] = {
                {640,480}, {960,720}, {1280,720}, {1280,960}, {1600,900},
                {1920,1080}, {1920,1440}, {2560,1440}, {3840,2160}
            };
            int dw = 0, dh = 0, ww = 0, wh = 0;
            SDL_Vulkan_GetDrawableSize(win, &dw, &dh);
            SDL_GetWindowSize(win, &ww, &wh);
            float dpi = ww > 0 ? (float)dw / ww : 1.0f;
            game_overlay_view view = {0};
            view.settings = settings;
            view.capabilities = GAME_OVERLAY_ALL_SETTINGS;
            view.resolutions = resolutions;
            view.resolution_count = sizeof resolutions / sizeof *resolutions;
            view.native_width = g_texw > 0 ? g_texw : 320;
            view.native_height = g_texh > 0 ? g_texh : 224;
            view.internal_width = view.native_width * settings.internal_scale;
            view.internal_height = view.native_height * settings.internal_scale;
            view.game_fps = (float)cur_fps;
            view.present_fps = (float)(present_hz ? presentation_fps : cur_fps);
            view.game_title = g.name;
            view.renderer_name = saturn_vk_device_name(vk);
            view.controller_name = g_pad_label[0] ? g_pad_label : NULL;
            view.state_slot = state_slot;
            saturn_vk_interpolation_stats(vk, &view.interpolation_matches, &view.interpolation_span);
            game_overlay_actions actions = {0};
            const game_overlay_draw_data *draw = game_overlay_build(overlay, &view, &actions, dw, dh, dpi);
            if (actions.changed) {
                settings_apply(win, vk, &settings, actions.settings, actions.changed);
                if (actions.changed & GAME_OVERLAY_GPU_PREFERENCE) {
                    /* Switching Vulkan ICDs (e.g. NVIDIA <-> Intel) on an already-bound
                     * Win32 HWND swapchain can fail under Optimus; persist immediately
                     * so the new GPU is selected cleanly on next launch. */
                    saturn_settings_save(&settings, settings_path);
                    settings_save_at = 0;
                    settings_save_retries = 0;
                    snprintf(state_toast, sizeof state_toast, "GPU preference saved (restart to apply)");
                    state_toast_until = SDL_GetTicks64() + 3000;
                    title_mark = 0;
                    fprintf(stderr, "[video] GPU preference saved (%d) — restart game to apply\n",
                            settings.gpu_preference);
                } else {
                    settings_save_at = SDL_GetTicks64() + 250;
                    settings_save_retries = 0;
                }
            }
            if (actions.next_slot) {
                state_slot = (state_slot % 5) + 1;
                snprintf(state_toast, sizeof state_toast, "State slot %d", state_slot);
                state_toast_until = SDL_GetTicks64() + 2000;
                title_mark = 0;
            }
            if (actions.save_state) pending_state_op = 1;
            if (actions.load_state) pending_state_op = 2;
            if (actions.resume) game_overlay_set_open(overlay, 0);
            if (vk) saturn_vk_overlay_draw(vk, game_overlay_is_open(overlay) ? draw : NULL);
            if (actions.diagnostics) diagnostics_toggle(&diagnostics);
            if (actions.quit) running = 0;
        } else if (use_vk) saturn_vk_overlay_draw(vk, NULL);
        /* Apply controls immediately, but coalesce a slider/key-repeat burst
         * into one atomic disk write. Closing the panel flushes immediately. */
        if (settings_save_at &&
            (SDL_GetTicks64() >= settings_save_at ||
             (!settings_save_retries && (!running || !game_overlay_is_open(overlay))))) {
            if (saturn_settings_save(&settings, settings_path)) {
                settings_save_at = 0;
                settings_save_retries = 0;
            } else if (++settings_save_retries < 10) {
                /* A Windows reader may briefly deny atomic replacement.
                 * Keep processing input and rendering between attempts. */
                settings_save_at = SDL_GetTicks64() + 50;
            } else {
                settings_save_at = 0;
                settings_save_error(win);
            }
        }
        present_hz = use_vk && settings.interpolation ? (unsigned)settings.target_hz : 0;
        int presentation_active = use_vk && saturn_vk_presentation_active(vk);
        int presentation_changed = previous_hz != present_hz || presentation_was_active != presentation_active;
        if (presentation_changed) {
            presentation_clock.hz = present_hz;
            presentation_clock.credit = 0;
            presentation_deadline = field_deadline = interpolation_last = 0;
            interpolation_samples = 0;
            presentation_mark = 0;
            presentation_mark_count = presentation_total;
        }
        if (overlay_captured || game_overlay_is_open(overlay)) release_overlay_input = 1;
        poll_pad(s, settings.controller_layout);
        if (release_overlay_input || (diagnostics.window && SDL_GetKeyboardFocus() == diagnostics.window)) {
            /* A held Enter/face button used to resume the menu must not turn
             * into Start/an attack until the player releases it. */
            if (!overlay_captured && !game_overlay_is_open(overlay) &&
                !s->pad1_lo && !s->pad1_hi && !s->pad1_l && !s->pad1_r &&
                abs((int)s->pad1_x - 128) < 32 && abs((int)s->pad1_y - 128) < 32)
                release_overlay_input = 0;
            s->pad1_lo = s->pad1_hi = s->pad1_l = s->pad1_r = 0;
            s->pad1_x = s->pad1_y = 128;
        }

        advanced = 0;
        if (paused && !step_one) {
            field_deadline = 0;
            presentation_deadline=0;interpolation_last=0;
            audio_correction = 0.0;
            frameprof_last_present = 0;
        } else {
            /* The Saturn master clock yields 59.826... fields/s with the
             * scheduler's 1820x263 field. The host audio device is a separate
             * crystal, so apply only a smoothed +/-0.1% trim; the former raw
             * +/-1% correction visibly modulated frame delivery. */
            double period = field_secs;
            if (audio_dev && !uncapped && !fast_forward) {
                uint32_t fill = (s->snd_wp + SATURN_AUDIO_RING_FRAMES - s->snd_rp) % SATURN_AUDIO_RING_FRAMES;
                double   tgt  = (double)snd_target();
                double   err  = ((double)fill - tgt) / tgt;
                if (err >  1.0) err =  1.0;
                if (err < -1.0) err = -1.0;
                {
                    double wanted = 0.001 * err;
                    audio_correction += (wanted - audio_correction) * 0.02;
                }
                period = field_secs * (1.0 + audio_correction);
            }
            pace_period = period;

            if(field_ready){emu_begin=worker.begin;emu_end=worker.end;field_ready=0;}
            else {emu_begin = SDL_GetPerformanceCounter();saturn_run_field(s);emu_end = SDL_GetPerformanceCounter();}
            frame++;
            advanced = 1;
        }

        if (use_vk && (advanced || !have_frame || !presentation_active || presentation_changed)) {
            int dw, dh;
            vdp2_display_size(s, &dw, &dh);
            if (dw < 1) dw = 320; if (dh < 1) dh = 224;
            if (dw > 704) dw = 704; if (dh > 512) dh = 512;
            {
                uint64_t tv = profile ? __rdtsc() : 0;
                if (!(presentation_active ? saturn_vk_interpolation_begin(vk,s,dw,dh,vk_error,sizeof vk_error) : saturn_vk_render(vk, s, dw, dh, vk_error, sizeof vk_error))) {
                    fprintf(stderr, "[video] Vulkan frame failed: %s\n", vk_error);
                    running = 0;
                }
                if (profile) s->prof_video += __rdtsc() - tv;
            }
            g_texw = dw; g_texh = dh; have_frame = 1;
            /* Capture the actual compute output at a reproducible field,
             * including VDP1's live command stream rather than CPU shadows. */
            {
                static int capture_done;
                static uint64_t last_capture_frame;
                const char *capture_path = getenv("SATURN_VK_CAPTURE");
                const char *capture_field = getenv("SATURN_VK_CAPTURE_FRAME");
                const char *capture_every = getenv("SATURN_VK_CAPTURE_EVERY");
                uint64_t every = capture_every ? strtoull(capture_every, NULL, 0) : 0;
                uint64_t first = capture_field ? strtoull(capture_field, NULL, 0) : 1;
                if (capture_path && (capture_field || every) && s->frames >= first &&
                    s->frames != last_capture_frame &&
                    (every ? (s->frames - first) % every == 0 : !capture_done)) {
                    char numbered_path[1024];
                    const char *path = capture_path;
                    if (every) {
                        snprintf(numbered_path, sizeof numbered_path, "%s-%06llu.png",
                                 capture_path, (unsigned long long)s->frames);
                        path = numbered_path;
                    } else capture_done = 1;
                    last_capture_frame = s->frames;
                    if (saturn_vk_readback(vk, g_frame, dw, dh, vk_error, sizeof vk_error) &&
                        png_write(path, g_frame, dw, dh) == 0)
                        fprintf(stderr, "[video] captured Vulkan field %llu to %s\n",
                                (unsigned long long)s->frames, path);
                    else fprintf(stderr, "[video] capture failed: %s\n", vk_error);
                }
            }
        } else if (!use_vk && g_debug) {
            debugview_render(s, g_pixels, PANEL_W, PANEL_H);
            SDL_UpdateTexture(tex, NULL, g_pixels, PANEL_W * (int)sizeof(uint32_t));
        } else if (!use_vk && (advanced || !have_frame)) {
            /* Compositing is the most expensive thing this loop does, so only
             * do it when a field actually advanced. */
            int dw, dh;
            vdp2_display_size(s, &dw, &dh);
            if (dw < 1) dw = 320;
            if (dh < 1) dh = 224;
            if (dw > 704) dw = 704;
            if (dh > 512) dh = 512;
            if (profile) {
                uint64_t tv = __rdtsc();
                vdp2_render(s, g_frame, dw, dh, 1);
                s->prof_video += __rdtsc() - tv;
            } else {
                vdp2_render(s, g_frame, dw, dh, 1);
            }
            if (dw != g_texw || dh != g_texh) {
                if (frametex) SDL_DestroyTexture(frametex);
                frametex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                             SDL_TEXTUREACCESS_STREAMING, dw, dh);
                g_texw = dw; g_texh = dh;
            }
            SDL_UpdateTexture(frametex, NULL, g_frame, dw * (int)sizeof(uint32_t));
            have_frame = 1;
        }
        /* Diagnostics consumes the completed field before the worker starts
         * modifying guest state for the next one. */
        diagnostics_render(&diagnostics, s);
        if (bup_path[0] && !bup_raw) {
            if (s->bup_dirty) {
                s->bup_dirty = 0;
                bup_save_at = SDL_GetTicks64() + 500;
            }
            if (bup_save_at && SDL_GetTicks64() >= bup_save_at) {
                if (save_bup_atomic(s, bup_path)) bup_save_at = 0;
                else bup_save_at = SDL_GetTicks64() + 250;
            }
        }
        if (test_save_frame && !test_save_done && frame >= test_save_frame) {
            pending_state_op = 1;
            test_save_done = 1;
        } else if (test_load_frame && !test_load_done && frame >= test_load_frame) {
            pending_state_op = 2;
            test_load_done = 1;
        }
        if(present_hz && (advanced || presentation_changed)) {
            picture_snapshot(&g_picture,s);
            if(advanced && running && !paused && !pending_state_op && (!max_frames || frame<max_frames)) {
                SDL_SemPost(worker.start);worker_pending=1;
            }
        }
        if (!headless && !use_vk) {
            SDL_Texture *show = g_debug ? tex : frametex;
            SDL_RenderClear(ren);
            if (show) {
                /* Always present the game at the Saturn's 4:3 DISPLAY aspect,
                 * pillar/letterboxed inside whatever the window happens to be.
                 * The framebuffer is 320x224, 352x240 or 704x480 depending on
                 * mode -- none of those are 4:3 in square pixels -- so copying
                 * to the full window stretched every one of them differently.
                 * The debug panel keeps its own layout and is drawn as-is. */
                SDL_Rect dst;
                int ww = 0, wh = 0;
                SDL_GetRendererOutputSize(ren, &ww, &wh);
                if (g_debug) {
                    dst.x = dst.y = 0; dst.w = ww; dst.h = wh;
                } else if (settings.aspect_mode == 2) {
                    dst.x = dst.y = 0; dst.w = ww; dst.h = wh;
                } else if (settings.aspect_mode == 1 && g_texw > 0 && g_texh > 0 && ww >= g_texw && wh >= g_texh) {
                    int kx = ww / g_texw, ky = wh / g_texh, k = kx < ky ? kx : ky;
                    dst.w = g_texw * k; dst.h = g_texh * k;
                    dst.x = (ww - dst.w) / 2; dst.y = (wh - dst.h) / 2;
                } else if (ww * 3 <= wh * 4) {      /* window taller than 4:3 */
                    dst.w = ww; dst.h = ww * 3 / 4;
                    dst.x = (ww - dst.w) / 2; dst.y = (wh - dst.h) / 2;
                } else {                            /* window wider than 4:3 */
                    dst.h = wh; dst.w = wh * 4 / 3;
                    dst.x = (ww - dst.w) / 2; dst.y = (wh - dst.h) / 2;
                }
                SDL_RenderCopy(ren, show, NULL, &dst);
            }
        }
        /* Submit enhanced 4x/FXAA/CRT compute work BEFORE pace_until() when not
         * running multi-picture interpolation, so the GPU executes shaders in
         * parallel with CPU frame pacing instead of blocking after the deadline. */
        int use_interp_loop = use_vk && present_hz && advanced && !fast_forward;
        if (!headless && use_vk && !use_interp_loop && presentation_active) {
            if (!saturn_vk_interpolation_render(vk, present_hz ? &g_picture : s,
                    1.0f, g_texw, g_texh, vk_error, sizeof vk_error)) {
                fprintf(stderr, "[video] enhanced frame failed: %s\n", vk_error);
                running = 0;
            }
        }
        render_end = SDL_GetPerformanceCounter();

        /* Ordinary late fields keep the same clock timeline. Re-anchoring
         * every deadline at the last actual present made alternating heavy
         * and light fields permanently slow the game and drain its audio. */
        int fast_mode = uncapped || fast_forward;
        int eco_pace = !getenv("SATURN_STRICT_PACE");
        if ((!present_hz || fast_forward) && advanced && !fast_mode && !step_one && field_deadline)
            pace_until(field_deadline, perf_freq, eco_pace);
        present_begin = SDL_GetPerformanceCounter();
        if (!headless && running) {
            if(use_interp_loop) {
                unsigned pictures=geometry_bank(&presentation_clock);
                for(unsigned picture=0;picture<pictures;picture++) {
                    float alpha=(float)geometry_pay(&presentation_clock);
                    if(!saturn_vk_interpolation_render(vk,&g_picture,alpha,g_texw,g_texh,vk_error,sizeof vk_error)) {running=0;break;}
                    const char *interp_capture=getenv("SATURN_INTERP_CAPTURE");
                    const char *interp_field=getenv("SATURN_INTERP_CAPTURE_FRAME");
                    if(interp_capture && interp_field && frame==strtoull(interp_field,NULL,0)) {
                        char path[1024];snprintf(path,sizeof path,"%s-%u.png",interp_capture,picture);
                        if(saturn_vk_readback(vk,g_frame,g_texw,g_texh,vk_error,sizeof vk_error))png_write(path,g_frame,g_texw,g_texh);
                        fprintf(stderr,"[interp-capture] field %llu picture %u alpha %.6f\n",(unsigned long long)frame,picture,alpha);
                    }
                    if(!uncapped && !step_one && presentation_deadline)pace_until(presentation_deadline,perf_freq,eco_pace);
                    if(!saturn_vk_present(vk,vk_error,sizeof vk_error)){running=0;break;}
                    uint64_t now=SDL_GetPerformanceCounter();presentation_total++;
                    if(interpolation_last && interpolation_samples<600)
                        interpolation_intervals[interpolation_samples++]=1000.0*(double)(now-interpolation_last)/perf_freq;
                    interpolation_last=now;
                    if(interpolation_samples==600) {
                        qsort(interpolation_intervals,600,sizeof(double),compare_double);
                        fprintf(stderr,"[interp-timing] p50 %.3f p95 %.3f p99 %.3f worst %.3f ms\n",
                            interpolation_intervals[300],interpolation_intervals[570],interpolation_intervals[594],interpolation_intervals[599]);
                        interpolation_samples=0;
                    }
                    presentation_deadline=saturn_next_field_deadline(presentation_deadline,now,
                        (uint64_t)((double)perf_freq/present_hz*(pace_period/field_secs)+0.5));
                    if(!presentation_mark)presentation_mark=now;
                    if(now-presentation_mark>=perf_freq) {
                        presentation_fps=(double)(presentation_total-presentation_mark_count)*perf_freq/(now-presentation_mark);
                        presentation_mark=now;presentation_mark_count=presentation_total;
                    }
                }
            } else if (use_vk) {
                {
                    static int disp_capture_done;
                    const char *disp_path = getenv("SATURN_VK_CAPTURE_DISPLAY");
                    const char *disp_field = getenv("SATURN_VK_CAPTURE_FRAME");
                    uint64_t target_f = disp_field ? strtoull(disp_field, NULL, 0) : 1;
                    if (disp_path && !disp_capture_done && s->frames >= target_f) {
                        uint32_t *disp_buf = (uint32_t *)malloc(4096u * 2160u * sizeof(uint32_t));
                        int cw = 0, ch = 0;
                        disp_capture_done = 1;
                        if (disp_buf && saturn_vk_readback_display(vk, disp_buf, &cw, &ch, 4096, 2160, vk_error, sizeof vk_error) &&
                            png_write(disp_path, disp_buf, cw, ch) == 0)
                            fprintf(stderr, "[video] captured display %dx%d field %llu to %s\n",
                                    cw, ch, (unsigned long long)s->frames, disp_path);
                        else fprintf(stderr, "[video] display capture failed: %s\n", vk_error);
                        free(disp_buf);
                    }
                }
                if (!saturn_vk_present(vk, vk_error, sizeof vk_error)) {
                    fprintf(stderr, "[video] Vulkan present failed: %s\n", vk_error);
                    running = 0;
                }
            } else SDL_RenderPresent(ren);
            present_end = SDL_GetPerformanceCounter();
        } else {
            present_end = present_begin;
        }
        if (pending_state_op && !worker_pending) {
            char state_path[540], state_err[256] = {0};
            if (test_state_path && test_state_path[0])
                snprintf(state_path, sizeof state_path, "%s", test_state_path);
            else
                snprintf(state_path, sizeof state_path, "%sstate%d.sav", state_dir, state_slot);
            if (pending_state_op == 1) {
                int ok = 1;
                if (use_vk) ok = saturn_vk_sync_to_cpu(vk, s, state_err, sizeof state_err);
                if (ok) ok = savestate_save(s, state_path, game_hash, state_err, sizeof state_err);
                if (ok) {
                    snprintf(state_toast, sizeof state_toast, "Saved slot %d", state_slot);
                    fprintf(stderr, "[state] saved slot %d (%s, frame %llu, PC %08X)\n",
                            state_slot, state_path, (unsigned long long)s->frames, s->master.pc);
                } else {
                    snprintf(state_toast, sizeof state_toast, "Save failed");
                    fprintf(stderr, "[state] save slot %d failed: %s\n", state_slot, state_err);
                }
            } else if (pending_state_op == 2) {
                int ok = 0;
                if (bup_path[0] && !bup_raw && (s->bup_dirty || bup_save_at)) {
                    save_bup_atomic(s, bup_path);
                    s->bup_dirty = 0;
                    bup_save_at = 0;
                }
                if (audio_dev) SDL_LockAudioDevice(audio_dev);
                ok = savestate_load(s, state_path, game_hash, state_err, sizeof state_err);
                if (audio_dev) SDL_UnlockAudioDevice(audio_dev);
                if (ok && use_vk)
                    ok = saturn_vk_sync_from_cpu(vk, s, state_err, sizeof state_err);
                if (ok) {
                    have_frame = 0;
                    field_deadline = 0;
                    presentation_deadline = 0;
                    audio_correction = 0.0;
                    if (present_hz) picture_snapshot(&g_picture, s);
                    snprintf(state_toast, sizeof state_toast, "Loaded slot %d", state_slot);
                    fprintf(stderr, "[state] loaded slot %d (%s, frame %llu, PC %08X)\n",
                            state_slot, state_path, (unsigned long long)s->frames, s->master.pc);
                } else {
                    snprintf(state_toast, sizeof state_toast, "Load failed");
                    fprintf(stderr, "[state] load slot %d failed: %s\n", state_slot, state_err);
                }
            }
            state_toast_until = SDL_GetTicks64() + 2500;
            title_mark = 0;
            pending_state_op = 0;
        }

        if (advanced && !fast_mode && !step_one)
            field_deadline = saturn_next_field_deadline(field_deadline, present_end,
                (uint64_t)(pace_period * (double)perf_freq + 0.5));
        else if (advanced)
            field_deadline = 0;

        /* Achieved PRESENTED field rate. Since advanced is limited to one,
         * this can no longer report fields that the renderer silently skipped. */
        {
            uint64_t now = present_end;
            double el = (double)(now - fps_mark) / (double)perf_freq;
            fps_count += (uint64_t)advanced;
            if (el >= 0.5) {
                cur_fps = (double)fps_count / el;
                fps_count = 0;
                fps_mark = now;
            }
        }

        if (frame_profile && advanced && !headless)
            frameprof_add(present_end, perf_freq, emu_begin, emu_end,
                          render_end, present_begin, frameprof_interval,
                          pace_period);

        /* SATURN_PROF in the window: report after the field's VDP2 composite
         * and presentation so each interval owns all work for its last field. */
        if (profile && frame >= prof_next && advanced) {
            saturn *s=present_hz?&g_picture:&g_sys;
            uint64_t pnow = present_end;
            double pel = (double)(pnow - prof_mark) / (double)perf_freq;
            double interval_fps = pel > 0.0
                ? (double)(frame - prof_frame_mark) / pel : 0.0;
            double m = (double)s->prof_master, sl = (double)s->prof_slave;
            double v1 = (double)s->prof_vdp1;
            double v2 = (double)s->prof_video, oth = (double)s->prof_other;
            double tot = m + sl + v1 + v2 + oth;
            if (tot < 1) tot = 1;
            fprintf(stderr, "[prof] %.1f presented fps | master %.1f%% slave %.1f%% VDP1 %.1f%% VDP2 %.1f%% sound/cd %.1f%% "
                    "| fast %.1f%% | %dx%d\n", interval_fps,
                    100.0 * m / tot, 100.0 * sl / tot, 100.0 * v1 / tot,
                    100.0 * v2 / tot, 100.0 * oth / tot,
                    100.0 * (double)s->fastpath_hits /
                        (double)(s->fastpath_hits + s->slowpath_hits + 1),
                    g_texw, g_texh);
            if (audio_dev) {
                int missing = SDL_AtomicSet(&audio_missing_frames, 0);
                int underruns = SDL_AtomicSet(&audio_underruns, 0);
                uint32_t fill = (s->snd_wp + SATURN_AUDIO_RING_FRAMES - s->snd_rp) % SATURN_AUDIO_RING_FRAMES;
                fprintf(stderr, "[audio-prof] queued %u | underruns %d | missing %.2f ms\n",
                        fill, underruns, (double)missing * 1000.0 / 44100.0);
            }
            s->prof_master = s->prof_slave = s->prof_vdp1 = 0;
            s->prof_video = s->prof_other = 0;
            s->fastpath_hits = s->slowpath_hits = 0;
            if (getenv("SATURN_OPHIST")) sh2_report_ophist(stderr);
            prof_mark = pnow;
            prof_frame_mark = frame;
            do { prof_next += prof_interval; } while (prof_next <= frame);
        }

        if (paused && !step_one) SDL_Delay(8);

        /* Updating the Win32 window title forces a non-client redraw that drops
         * Windows DirectFlip on Intel Vulkan WSI and stalls vkAcquireNextImageKHR
         * by 30-570 ms every tick. Skip title updates in fullscreen (where no
         * title bar is visible) and throttle windowed updates to 1 Hz. */
        if (!headless && !settings.fullscreen &&
            (!title_mark || present_end - title_mark >= perf_freq)) {
            title_mark = present_end;
            sh2 *c = present_hz?&g_picture.master:&s->master;
            char title[320];
            snprintf(title, sizeof(title),
                     "SaturnRecomp%s - %s | %.1f/%.2f fps | %dx%d | frame %llu | PC %08X | %llu instr | %s%s",
                     sh2_aot_enabled() ? " [AOT]" : "",
                     bios_boot ? "BIOS boot (disc inserted)" : g.name,
                     cur_fps, 1.0 / field_secs, g_texw, g_texh,
                     (unsigned long long)frame, c->pc,
                     (unsigned long long)c->cycles,
                     c->halted ? "HALTED: " : (paused ? "paused" : "running"),
                     c->halted ? c->fault : "");
            if (state_toast[0] && SDL_GetTicks64() < state_toast_until) {
                size_t used = strlen(title);
                snprintf(title + used, sizeof title - used, " | %s", state_toast);
            }
            if (fast_forward) {
                size_t used = strlen(title);
                snprintf(title + used, sizeof title - used, " | FF [F4]");
            }
            if(present_hz && !fast_forward) {
                size_t used=strlen(title);
                snprintf(title+used,sizeof(title)-used," | interp %.1f/%u Hz [F2]",presentation_fps,present_hz);
            }
            if(use_vk && !present_hz && !fast_forward) {
                size_t used=strlen(title);snprintf(title+used,sizeof title-used," | F1: Settings | F4: FF | F5/F7: State %d",state_slot);
            }
            SDL_SetWindowTitle(win, title);
        }
        /* Clean, deterministic exit for PGO training and automated visual
         * runs.  Exiting through the normal tail matters: GCC writes its
         * profile counters at process shutdown, while force-killing a helper
         * loses the workload data we just collected. */
        if (max_frames && frame >= max_frames) running = 0;
    }

    if(worker.thread) {
        if(worker_pending)SDL_SemWait(worker.done);
        worker.quit=1;SDL_SemPost(worker.start);SDL_WaitThread(worker.thread,NULL);
        SDL_DestroySemaphore(worker.start);SDL_DestroySemaphore(worker.done);
    }
    if (settings_save_at) {
        int saved = 0;
        /* Rendering has stopped, so a bounded final retry cannot hitch play. */
        for (unsigned attempt = 0; attempt < 10 && !saved; ++attempt) {
            saved = saturn_settings_save(&settings, settings_path);
            if (!saved) SDL_Delay(50);
        }
        if (!saved) settings_save_error(win);
    }
    if(present_hz)fprintf(stderr,"[interp] total fields %llu presentations %llu\n",(unsigned long long)frame,(unsigned long long)presentation_total);
    printf("\nstopped at PC=0x%08X after %llu instructions%s%s\n",
           s->master.pc, (unsigned long long)s->master.cycles,
           s->master.halted ? " - HALTED: " : "",
           s->master.halted ? s->master.fault : "");
    /* Emit actual completed work once at shutdown; benchmark budgets alone
     * cannot distinguish a full run from an early window/renderer exit. */
    fprintf(stderr, "[runtime] fields %llu cycles %llu\n",
            (unsigned long long)s->frames, (unsigned long long)s->master.cycles);
    if (sh2_aot_num_modules() > 0) sh2_aot_report(s, stderr);
    saturn_report_trace(s, stdout);

    if (bup_path[0] && !bup_raw) {
        save_bup_atomic(s, bup_path);
    }
    if (g_pad) { SDL_GameControllerClose(g_pad); g_pad = NULL; }
    if (audio_dev) SDL_CloseAudioDevice(audio_dev);
    diagnostics_close(&diagnostics);
    saturn_vk_destroy(vk);
    game_overlay_destroy(overlay);
    if (frametex) SDL_DestroyTexture(frametex);
    if (tex) SDL_DestroyTexture(tex);
    if (ren) SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    iso_free(&fs);
    disc_close(&d);
    return 0;
}
