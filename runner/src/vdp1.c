/* vdp1.c — VDP1 command list execution and rasterisation.
 *
 * VDP1 is not a "3D chip". It walks a linked list of 32-byte command tables in
 * its own VRAM and rasterises each one into the draw framebuffer. Everything
 * the Saturn draws in 3D is a *distorted sprite*: a textured quadrilateral with
 * four independent corners. See docs/HARDWARE.md §5.
 *
 * Coverage here: local/system/user coordinate commands, polygon and polyline
 * and line, and all three sprite forms, with colour bank / CLUT / RGB texture
 * modes, end-code transparency, half-brightness and mesh. Gouraud interpolation
 * is applied per-vertex across the quad.
 *
 * The rasteriser walks the quad the way the hardware does: it steps along the
 * two "vertical" edges A->D and B->C together, and for each step draws the
 * horizontal span between the two interpolated points, sampling the texture on
 * a matching parametric grid. That reproduces the Saturn's characteristic
 * forward texture mapping -- including its warping on non-planar quads -- which
 * a triangle rasteriser would not.
 */
#include "saturn.h"
#include "vulkan_renderer.h"
#include <string.h>
#include <stdlib.h>

/* Monotonic counter bumped whenever the VDP1 display framebuffer changes
 * (swap, erase, reset, or direct bus write). Starts at 1 and never wraps to 0
 * so a 0 epoch on a snapshot always forces a full copy. */
uint32_t g_vdp1_disp_epoch = 1u;
uint64_t g_vdp1_vram_dirty_4k[2] = { ~0ULL, ~0ULL };
static inline void vdp1_bump_disp_epoch(void)
{
    if (++g_vdp1_disp_epoch == 0u) g_vdp1_disp_epoch = 1u;
}

#ifdef __3DS__
uint8_t *g_vdp1_fb_3ds[2]     = { NULL, NULL };
uint8_t *g_vdp1_fb_spare_3ds  = NULL;
uint8_t *g_vdp1_fb_snap_3ds   = NULL;
const saturn *g_vdp2_snap_ptr_3ds = NULL;

volatile int g_vdp1_3ds_async_done = 0;
int          g_vdp1_3ds_async_busy = 0;
int          g_vdp1_3ds_async_en   = 0;

static void           *g_vdp1_3ds_ctx       = NULL;
static vdp1_3ds_cb_fn  g_vdp1_3ds_kick      = NULL;
static vdp1_3ds_cb_fn  g_vdp1_3ds_wait      = NULL;
static uint8_t        *g_vdp1_vram_snap_3ds = NULL;

typedef struct {
    int      do_erase;
    int      do_draw;
    uint8_t *erase_fb;
    uint16_t ew_val;
    uint32_t ew_x1, ew_y1, ew_x3, ew_y3;
    uint8_t *draw_fb;
    int32_t  local_x, local_y;
    uint32_t draw_flags;
    /* Results written by Core 3, committed by Core 2: */
    uint32_t res_commands, res_pixels, res_copr;
    uint8_t  res_cef, res_hit_end;
    int32_t  res_local_x, res_local_y;
} vdp1_3ds_job;

static vdp1_3ds_job g_vdp1_job;

void vdp1_3ds_init_triple(saturn *s, uint8_t *spare_256k, const saturn *snap_ptr)
{
    g_vdp1_fb_3ds[0]    = s->vdp1_fb[0];
    g_vdp1_fb_3ds[1]    = s->vdp1_fb[1];
    g_vdp1_fb_spare_3ds = spare_256k;
    g_vdp1_fb_snap_3ds  = NULL;
    g_vdp2_snap_ptr_3ds = snap_ptr;
    if (spare_256k) memset(spare_256k, 0, VDP1_FB_SZ);
}

void vdp1_3ds_detach_for_erase(int bank)
{
    int b = bank & 1;
    if (g_vdp1_fb_3ds[b] && g_vdp1_fb_3ds[b] == g_vdp1_fb_snap_3ds && g_vdp1_fb_spare_3ds) {
        uint8_t *old = g_vdp1_fb_3ds[b];
        g_vdp1_fb_3ds[b] = g_vdp1_fb_spare_3ds;
        g_vdp1_fb_spare_3ds = old;
    }
}

void vdp1_3ds_ensure_writable(int bank)
{
    int b = bank & 1;
    if (g_vdp1_fb_3ds[b] && g_vdp1_fb_3ds[b] == g_vdp1_fb_snap_3ds && g_vdp1_fb_spare_3ds) {
        uint8_t *old = g_vdp1_fb_3ds[b];
        memcpy(g_vdp1_fb_spare_3ds, old, VDP1_FB_SZ);
        g_vdp1_fb_3ds[b] = g_vdp1_fb_spare_3ds;
        g_vdp1_fb_spare_3ds = old;
    }
}

void vdp1_3ds_sync_to_struct(saturn *s)
{
    if (g_vdp1_3ds_async_busy) vdp1_3ds_async_wait(s);
    if (!g_vdp1_fb_3ds[0] || !g_vdp1_fb_3ds[1]) return;
    /* Copy live triple-buffered FBs back into s->vdp1_fb[0/1] for savestate save.
     * Handle possible bank0/bank1 pointer swap via spare buffer. */
    if (g_vdp1_fb_3ds[0] == s->vdp1_fb[1] && g_vdp1_fb_3ds[1] == s->vdp1_fb[0]) {
        memcpy(g_vdp1_fb_spare_3ds, s->vdp1_fb[0], VDP1_FB_SZ);
        memcpy(s->vdp1_fb[0], s->vdp1_fb[1], VDP1_FB_SZ);
        memcpy(s->vdp1_fb[1], g_vdp1_fb_spare_3ds, VDP1_FB_SZ);
        g_vdp1_fb_3ds[0] = s->vdp1_fb[0];
        g_vdp1_fb_3ds[1] = s->vdp1_fb[1];
    } else {
        if (g_vdp1_fb_3ds[0] != s->vdp1_fb[0]) {
            uint8_t *src0 = g_vdp1_fb_3ds[0];
            if (g_vdp1_fb_3ds[1] == s->vdp1_fb[0]) {
                memcpy(s->vdp1_fb[1], g_vdp1_fb_3ds[1], VDP1_FB_SZ);
                g_vdp1_fb_3ds[1] = s->vdp1_fb[1];
            }
            memcpy(s->vdp1_fb[0], src0, VDP1_FB_SZ);
            if (src0 != s->vdp1_fb[1]) g_vdp1_fb_spare_3ds = src0;
            g_vdp1_fb_3ds[0] = s->vdp1_fb[0];
        }
        if (g_vdp1_fb_3ds[1] != s->vdp1_fb[1]) {
            uint8_t *src1 = g_vdp1_fb_3ds[1];
            memcpy(s->vdp1_fb[1], src1, VDP1_FB_SZ);
            if (src1 != s->vdp1_fb[0]) g_vdp1_fb_spare_3ds = src1;
            g_vdp1_fb_3ds[1] = s->vdp1_fb[1];
        }
    }
    g_vdp1_fb_snap_3ds = NULL;
}

void vdp1_3ds_sync_from_struct(saturn *s)
{
    if (g_vdp1_3ds_async_busy) vdp1_3ds_async_wait(s);
    if (!g_vdp1_fb_3ds[0] && !g_vdp1_fb_spare_3ds) return;
    /* Find which of the 3 buffers is NOT s->vdp1_fb[0/1] to preserve spare_3ds. */
    uint8_t *sp = g_vdp1_fb_spare_3ds;
    if (sp == s->vdp1_fb[0] || sp == s->vdp1_fb[1]) {
        if (g_vdp1_fb_3ds[0] != s->vdp1_fb[0] && g_vdp1_fb_3ds[0] != s->vdp1_fb[1]) sp = g_vdp1_fb_3ds[0];
        else if (g_vdp1_fb_3ds[1] != s->vdp1_fb[0] && g_vdp1_fb_3ds[1] != s->vdp1_fb[1]) sp = g_vdp1_fb_3ds[1];
    }
    g_vdp1_fb_3ds[0]    = s->vdp1_fb[0];
    g_vdp1_fb_3ds[1]    = s->vdp1_fb[1];
    g_vdp1_fb_spare_3ds = sp;
    g_vdp1_fb_snap_3ds  = NULL;
    if (sp) memset(sp, 0, VDP1_FB_SZ);
}
#endif

/* Command table field offsets. */
#define CMDCTRL 0x00
#define CMDLINK 0x02
#define CMDPMOD 0x04
#define CMDCOLR 0x06
#define CMDSRCA 0x08
#define CMDSIZE 0x0A
#define CMDXA   0x0C
#define CMDYA   0x0E
#define CMDXB   0x10
#define CMDYB   0x12
#define CMDXC   0x14
#define CMDYC   0x16
#define CMDXD   0x18
#define CMDYD   0x1A
#define CMDGRDA 0x1C

#define FB_W 512
#define FB_H 256

typedef struct {
    saturn        *s;
    const uint8_t *vram;
    uint8_t       *fb;
    uint8_t       *meshfb;                  /* one flag per pixel, see saturn.h */
    int32_t  local_x, local_y;
    int32_t  sys_x1, sys_y1;          /* system clip, lower-right */
    int32_t  usr_x0, usr_y0, usr_x1, usr_y1;
    uint32_t commands, pixels;
    uint32_t typecnt[16], skipcnt;
    uint32_t typepix[16];   /* pixels each command type actually wrote */
    uint32_t cur_addr;      /* command being executed, for SATURN_V1PIX */
    uint16_t cur_ctrl, cur_pmod, cur_colr;
    uint32_t cur_srca;
    uint32_t draw_flags;
} vctx;

static uint32_t draw_flags(const saturn *s)
{
    if (!(s->vdp1_reg[1] & 8u)) return 0;
    return SATURN_VDP1_DIE |
        ((s->vdp1_reg[1] & 4u) ? SATURN_VDP1_DIL : 0) |
        (((s->vdp2_reg[0] & 0xc0u) == 0xc0u) ? SATURN_VDP1_FIELD_SELECT : 0);
}

/* Hardware-started command lists are resumed by vdp1_tick() from the machine
 * scheduler.  SaturnRecomp has one Saturn instance per process, so keeping the
 * private raster context here avoids exposing renderer internals in saturn.h. */
static struct {
    saturn *s;
    vctx c;
    uint32_t addr, ret_addr;
    int guard;
    uint64_t wait;
    int active;
} async_v1;

/* Optional window-renderer sink. Keeping the binding here means every core
 * and raster unit test continues to build without Vulkan. There is one Saturn
 * per process today, matching async_v1's existing lifetime. */
static struct {
    saturn *s;
    saturn_vdp1_gpu_sink sink;
} gpu_v1;

void vdp1_gpu_bind(saturn *s, const saturn_vdp1_gpu_sink *sink)
{
    if (!sink) {
        if (!s || gpu_v1.s == s) memset(&gpu_v1, 0, sizeof gpu_v1);
        return;
    }
    gpu_v1.s = s;
    gpu_v1.sink = *sink;
}

int vdp1_is_active(const saturn *s)
{
    return (async_v1.active && async_v1.s == s) ? 1 : 0;
}

void vdp1_state_save(const saturn *s, vdp1_async_snap *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!async_v1.active || async_v1.s != s) return;
    out->active = 1;
    out->addr = async_v1.addr;
    out->ret_addr = async_v1.ret_addr;
    out->guard = async_v1.guard;
    out->wait = async_v1.wait;
    out->local_x = async_v1.c.local_x;
    out->local_y = async_v1.c.local_y;
    out->sys_x1 = async_v1.c.sys_x1;
    out->sys_y1 = async_v1.c.sys_y1;
    out->usr_x0 = async_v1.c.usr_x0;
    out->usr_y0 = async_v1.c.usr_y0;
    out->usr_x1 = async_v1.c.usr_x1;
    out->usr_y1 = async_v1.c.usr_y1;
    out->commands = async_v1.c.commands;
    out->pixels = async_v1.c.pixels;
    memcpy(out->typecnt, async_v1.c.typecnt, sizeof(out->typecnt));
    out->skipcnt = async_v1.c.skipcnt;
    memcpy(out->typepix, async_v1.c.typepix, sizeof(out->typepix));
    out->cur_addr = async_v1.c.cur_addr;
    out->cur_ctrl = async_v1.c.cur_ctrl;
    out->cur_pmod = async_v1.c.cur_pmod;
    out->cur_colr = async_v1.c.cur_colr;
    out->cur_srca = async_v1.c.cur_srca;
    out->draw_flags = async_v1.c.draw_flags;
}

void vdp1_state_load(saturn *s, const vdp1_async_snap *in)
{
    memset(&async_v1, 0, sizeof(async_v1));
    if (!s || !in || !in->active) return;
    async_v1.s = s;
    async_v1.active = 1;
    async_v1.addr = in->addr;
    async_v1.ret_addr = in->ret_addr;
    async_v1.guard = in->guard;
    async_v1.wait = in->wait;
    async_v1.c.s = s;
    async_v1.c.vram = s->vdp1_vram;
    async_v1.c.fb = VDP1_FB_PTR(s, s->fb_draw & 1);
    async_v1.c.meshfb = s->vdp1_meshfb[s->fb_draw & 1];
    async_v1.c.local_x = in->local_x;
    async_v1.c.local_y = in->local_y;
    async_v1.c.sys_x1 = in->sys_x1;
    async_v1.c.sys_y1 = in->sys_y1;
    async_v1.c.usr_x0 = in->usr_x0;
    async_v1.c.usr_y0 = in->usr_y0;
    async_v1.c.usr_x1 = in->usr_x1;
    async_v1.c.usr_y1 = in->usr_y1;
    async_v1.c.commands = in->commands;
    async_v1.c.pixels = in->pixels;
    memcpy(async_v1.c.typecnt, in->typecnt, sizeof(async_v1.c.typecnt));
    async_v1.c.skipcnt = in->skipcnt;
    memcpy(async_v1.c.typepix, in->typepix, sizeof(async_v1.c.typepix));
    async_v1.c.cur_addr = in->cur_addr;
    async_v1.c.cur_ctrl = in->cur_ctrl;
    async_v1.c.cur_pmod = in->cur_pmod;
    async_v1.c.cur_colr = in->cur_colr;
    async_v1.c.cur_srca = in->cur_srca;
    async_v1.c.draw_flags = in->draw_flags;
}

int vdp1_gpu_is_bound(const saturn *s)
{
    return gpu_v1.s == s && gpu_v1.sink.enqueue != NULL;
}

static int gpu_emit(vctx *c, const saturn_vk_vdp1_op *op)
{
#ifdef __3DS__
    (void)c; (void)op;
    return 0;
#else
    /* Interpolation deliberately renders into private CPU buffers and must
     * never become a real hardware draw. */
    if (!c->s || c->s->vdp1_fb_override || !vdp1_gpu_is_bound(c->s)) return 0;
    return gpu_v1.sink.enqueue(gpu_v1.sink.userdata, op);
#endif
}

void vdp1_gpu_fb_write(saturn *s, unsigned target, uint32_t byte_offset,
                       unsigned size, uint32_t value)
{
    saturn_vk_vdp1_op op;

    if (!vdp1_gpu_is_bound(s) || (size != 1u && size != 2u && size != 4u))
        return;

    memset(&op, 0, sizeof op);
    op.kind = SATURN_VK_VDP1_FB_WRITE;
    op.target = target & 1u;
    op.chr = byte_offset & (VDP1_FB_SZ - 1u);
    op.tw = size;
    op.flat = value;
    gpu_v1.sink.enqueue(gpu_v1.sink.userdata, &op);
}

static void vctx_init(vctx *c, saturn *s)
{
    memset(c, 0, sizeof(*c));
    c->s = s;
    c->vram = s->vdp1_vram;
#ifdef __3DS__
    if (!s->vdp1_fb_override) vdp1_3ds_ensure_writable(s->fb_draw & 1);
#endif
    c->fb = s->vdp1_fb_override ? s->vdp1_fb_override : VDP1_FB_PTR(s, s->fb_draw);
    c->meshfb = s->vdp1_mesh_override ? s->vdp1_mesh_override
                                      : s->vdp1_meshfb[s->fb_draw];
    c->sys_x1 = FB_W - 1;
    c->sys_y1 = FB_H - 1;
    c->local_x = s->vdp1_local_x;
    c->local_y = s->vdp1_local_y;
    c->usr_x1 = FB_W - 1;
    c->usr_y1 = FB_H - 1;
}

static inline uint16_t vram16_p(const uint8_t *vram, uint32_t a)
{
    a &= (VDP1_VRAM_SZ - 1u);
    return (uint16_t)((vram[a] << 8) | vram[(a + 1u) & (VDP1_VRAM_SZ - 1u)]);
}

static uint16_t vram16(saturn *s, uint32_t a)
{
    return vram16_p(s->vdp1_vram, a);
}

/* Used only by the interpolation pass, which patches vertex words in place
 * and restores them before returning. */
static void vram_w16(saturn *s, uint32_t a, uint16_t v)
{
    a &= (VDP1_VRAM_SZ - 1);
    s->vdp1_vram[a]     = (uint8_t)(v >> 8);
    s->vdp1_vram[a + 1] = (uint8_t)v;
}

/* Sign-extend a VDP1 13-bit coordinate. */
static int32_t coord(uint16_t v)
{
    int32_t x = v & 0x1FFF;
    if (v & 0x1000) x -= 0x2000;
    return x;
}

/* Sign-extend an arbitrary value into VDP1's 13-bit coordinate space. Edge
 * deltas go through here: the hardware wraps them, it does not widen them. */
static int32_t se13(int32_t v)
{
    v &= 0x1FFF;
    if (v & 0x1000) v -= 0x2000;
    return v;
}

/* Texture coordinate DDA, ported from Ymir vdp1_steppers.hpp TextureStepper.
 *
 * We used to map a pixel to a texel with a truncating divide
 * (`tx = j * tw / (n + 1)`). That biases every sample the same direction
 * instead of distributing the error, so textures sample the wrong texel and
 * skew across a stretched quad. The hardware runs a Bresenham DDA with an
 * accumulator, and -- the part that is easy to miss -- sets it up DIFFERENTLY
 * for minification (more texels than pixels) than for magnification: the
 * minifying branch bumps the numerator, the magnifying branch drops the
 * denominator so the last pixel lands exactly on the last texel.
 *
 * `length` is the number of pixels to cover; start/end are the first and last
 * texel. Flipping swaps start and end so the DDA runs backwards, which is not
 * the same as mirroring the result afterwards once rounding is involved. */
typedef struct { int32_t num, den, accum, value, inc; } texstep;

static void ts_setup(texstep *t, int32_t length, int32_t start, int32_t end)
{
    int32_t delta = end - start;
    int32_t ad    = delta < 0 ? -delta : delta;

    t->value = start;
    t->inc   = delta >= 0 ? 1 : -1;
    t->num   = ad;
    t->den   = length;
    if (length <= ad) {                 /* minification */
        t->num += 1;
        t->accum = ad - (length << 1);
        if (delta >= 0) t->accum += 1;
    } else {                            /* magnification */
        t->den -= 1;
        t->accum = length - (length << 1);
        if (delta < 0) t->accum += 1;
    }
    t->num <<= 1;
    t->den <<= 1;
}

/* Drain any pending texel steps, then advance one pixel -- the order Ymir's
 * software renderer uses (vdp_renderer_sw.cpp:1510). */
static void ts_advance(texstep *t)
{
    while (t->accum >= 0) { t->value += t->inc; t->accum -= t->den; }
    t->accum += t->num;
}

/* Quad edge walker, ported from Ymir vdp1_steppers.hpp `Edge`.
 *
 * We used to find a row's endpoints with a truncating lerp
 * (`lx = xa + (xd - xa) * i / steps`). That is not what the hardware does and
 * the error does not stay small: truncation biases every row the same way, so
 * a quad whose edges are not axis-aligned skews, and long quads stretch.
 *
 * The hardware runs a nested Bresenham: an outer accumulator decides whether
 * this pixel advances the edge at all (the edge is walked over `delta` steps,
 * not over its own length), and inner X and Y accumulators each decide whether
 * that axis moves. `accumTarget` is -1 when the corresponding delta is
 * negative, which is what makes stepping symmetric in both directions.
 *
 * Ymir additionally shifts every counter left by 32-13 so they wrap at 13 bits
 * through int32 overflow. That is deliberately NOT reproduced here: signed
 * overflow is undefined in C, and the wrap only matters for coordinates far
 * outside the framebuffer. The stepping arithmetic below is otherwise
 * identical. */
typedef struct {
    int32_t x, y, xInc, yInc;
    uint32_t xNum, yNum, xDen, yDen, xAccum, yAccum, xAccumTarget, yAccumTarget;
    uint32_t num, den, accum, accumTarget;
} edgestep;

static void edge_setup(edgestep *e, int32_t x1, int32_t y1,
                       int32_t x2, int32_t y2, int32_t delta)
{
    int32_t dx  = se13(x2 - x1), dy = se13(y2 - y1);
    int32_t adx = dx < 0 ? -dx : dx;
    int32_t ady = dy < 0 ? -dy : dy;
    int32_t dmaj = adx > ady ? adx : ady;

    e->x = x1; e->y = y1;
    e->xInc = dx >= 0 ? 1 : -1;
    e->yInc = dy >= 0 ? 1 : -1;
    e->xNum = (uint32_t)(adx << 1);
    e->yNum = (uint32_t)(ady << 1);
    e->xDen = e->yDen = (uint32_t)(dmaj << 1);
    e->xAccum = e->yAccum = (uint32_t)~dmaj;
    e->xAccumTarget = (uint32_t)(dy < 0 ? -1 : 0);
    e->yAccumTarget = (uint32_t)(dx < 0 ? -1 : 0);
    e->num   = (uint32_t)(dmaj << 1);
    e->den   = (uint32_t)(delta << 1);
    e->accum = (uint32_t)~delta;
    e->accumTarget = adx >= ady ? e->yAccumTarget : e->xAccumTarget;

    /* Ymir keeps these as signed 13-bit counters by shifting them into the
     * high bits of a 32-bit word. Unsigned arithmetic gives the same defined
     * two's-complement wrap in C. Omitting this changes long perspective
     * edges once an accumulator crosses the 13-bit boundary. */
    e->xNum <<= 19; e->yNum <<= 19;
    e->xDen <<= 19; e->yDen <<= 19;
    e->xAccum <<= 19; e->yAccum <<= 19;
    e->xAccumTarget <<= 19; e->yAccumTarget <<= 19;
    e->num <<= 19; e->den <<= 19;
    e->accum <<= 19; e->accumTarget <<= 19;
}

static void edge_step(edgestep *e)
{
    e->accum += e->num;
    if ((int32_t)e->accum >= (int32_t)e->accumTarget) {
        e->accum -= e->den;
        e->xAccum += e->xNum;
        if ((int32_t)e->xAccum >= (int32_t)e->xAccumTarget) { e->xAccum -= e->xDen; e->x += e->xInc; }
        e->yAccum += e->yNum;
        if ((int32_t)e->yAccum >= (int32_t)e->yAccumTarget) { e->yAccum -= e->yDen; e->y += e->yInc; }
    }
}

/* Span walker, ported from Ymir vdp1_steppers.hpp `LineStepper`.
 *
 * The span used to be a plain linear interpolation, `px = lx + (rx-lx)*j/n`.
 * C integer division truncates TOWARD ZERO, so the minor-axis error is biased
 * down for a left-to-right span and up for a right-to-left one -- the two
 * halves of a quad strip round opposite ways and stop abutting, which is what
 * the visible seams between adjacent polygons were. The hardware runs a
 * Bresenham whose accumulator starts at `adx + 1`, i.e. half a step, so it
 * rounds to nearest regardless of direction.
 *
 * The counters are held as uint32 and compared as int32: Ymir shifts them left
 * by 32-13 so they wrap the way the hardware's 13-bit counters do, and doing
 * that arithmetic in a signed type would be undefined. */
#define LS_SHIFT 19

typedef struct {
    int32_t  x, y;
    int32_t  xMajInc, yMajInc, xMinInc, yMinInc;
    int32_t  aaXInc, aaYInc;      /* corner pixel that fills a diagonal step */
    uint32_t num, den, accum, accumTarget;
} linestep;

static void line_setup(linestep *L, int32_t x1, int32_t y1, int32_t x2, int32_t y2)
{
    int32_t dx = x2 - x1, dy = y2 - y1;
    int32_t adx = dx < 0 ? -dx : dx;
    int32_t ady = dy < 0 ? -dy : dy;
    int32_t at;

    L->x = x1; L->y = y1;
    if (adx >= ady) {                        /* x-major */
        L->xMajInc = dx >= 0 ? 1 : -1; L->yMajInc = 0;
        L->xMinInc = 0;                L->yMinInc = dy >= 0 ? 1 : -1;
    } else {                                 /* y-major: major/minor swap */
        int32_t t;
        L->xMajInc = 0;                L->yMajInc = dy >= 0 ? 1 : -1;
        L->xMinInc = dx >= 0 ? 1 : -1; L->yMinInc = 0;
        t = dx;  dx  = dy;  dy  = t;
        t = adx; adx = ady; ady = t;
    }

    /* Ymir: `if (!antiAlias && dx < 0) ++m_accumTarget;` -- and the TEXTURED
     * SPAN inside a quad is built with antiAlias TRUE
     * (vdp_renderer_sw.cpp:1240 `LineStepper line{coord1, coord2, true}`), so
     * the bump is NOT applied there. We applied it unconditionally, which made
     * every right-to-left span (dx < 0 after the major/minor swap) step its
     * minor axis one position earlier than the hardware. Two adjacent quads of
     * opposite winding then disagree by a pixel along their shared edge, which
     * shows up as a seam. Only the anti-aliased DrawLine/DrawPolyLine commands
     * want the bump, and we do not route them through here. */
    at = 0;
    (void)dx;

    {
        /* The anti-aliased span (Ymir LineStepper with antiAlias = true) also
         * shifts both counters down by one and remembers a CORNER offset. On
         * the step where the minor axis moves, the hardware plots a second
         * pixel at that corner; without it a diagonal span is a bare staircase
         * and every quad drawn at an angle is riddled with single-pixel holes
         * -- which is what every 3-D model in every title looked like. */
        int32_t acc = (int32_t)(adx + 1) - 1;
        int32_t tgt = at - 1;
        int samesign = (x1 > x2) == (y1 > y2);
        if (L->xMajInc != 0) {                 /* x-major */
            L->aaXInc = samesign ? 0 : -L->xMajInc;
            L->aaYInc = samesign ? -L->yMinInc : 0;
        } else {                               /* y-major */
            L->aaXInc = samesign ? 0 : -L->xMinInc;
            L->aaYInc = samesign ? -L->yMajInc : 0;
        }
        L->num         = (uint32_t)(ady << 1) << LS_SHIFT;
        L->den         = (uint32_t)(adx << 1) << LS_SHIFT;
        L->accum       = (uint32_t)acc        << LS_SHIFT;
        L->accumTarget = (uint32_t)tgt        << LS_SHIFT;
        L->accum      += L->num;
    }

    /* Ymir pre-backs-up one major step because its loop steps before plotting. */
    L->x -= L->xMajInc;
    L->y -= L->yMajInc;
}

/* Returns non-zero when the minor axis stepped, i.e. when the caller owes the
 * span one extra pixel at (aaXInc, aaYInc) from the NEW position. */
static int line_step(linestep *L)
{
    L->x += L->xMajInc;
    L->y += L->yMajInc;
    L->accum -= L->num;
    if ((int32_t)L->accum <= (int32_t)L->accumTarget) {
        L->accum += L->den;
        L->x += L->xMinInc;
        L->y += L->yMinInc;
        return 1;
    }
    return 0;
}

/* NOT a correctness gap -- an earlier version of this comment said it was, and
 * that was a misreading of Ymir. Ymir's QuadStepper does classify a quad as
 * degenerate (cross products of consecutive edge pairs, `(signSum & ~4) == 0`),
 * but `plottedSegmentsMax = IsDegenerate() ? 2 : 1` does NOT plot two spans per
 * step. Read the loop at vdp_renderer_sw.cpp:1505-1530: it is an EARLY-EXIT
 * guard. A quad may be clipped out part-way through and come back into view, so
 * the renderer counts contiguous runs of plotted lines and only `break`s once it
 * has seen `plottedSegmentsMax` of them -- one run for a regular quad, two for a
 * degenerate one, which can reappear. It never draws anything extra.
 *
 * Our span loop runs `for (i = 0; i <= steps; i++)` with no early break, so it
 * already plots every step Ymir would and then some. Adding IsDegenerate() here
 * would be a pure PERFORMANCE optimisation (stop stepping sooner), never a fix
 * for missing geometry. Do not "fix" this expecting gaps to close. */

/* SATURN_V1PIX=x,y -- name every command that writes that pixel, in order.
 * Bounding boxes cannot answer "what actually drew this?" when a dozen quads
 * overlap; this can, and it is the difference between fixing the right command
 * and patching a plausible-looking wrong one. */
static void pixprobe(vctx *c, int32_t x, int32_t y, uint16_t colour)
{
#ifdef __3DS__
    (void)c; (void)x; (void)y; (void)colour;
    return;
#else
    static int px = -2, py = -2;
    if (px == -2) {
        const char *e = getenv("SATURN_V1PIX");
        px = py = -1;
        if (e) { int a, b; if (sscanf(e, "%d,%d", &a, &b) == 2) { px = a; py = b; } }
    }
    if (px < 0 || x != px || y != py) return;
    printf("[v1pix] f%llu clk=%llu %d,%d <- cmd %05X COMM=%u ctrl=%04X "
           "pmod=%04X colr=%04X srca=%05X colour=%04X\n",
           (unsigned long long)c->s->frames,
           (unsigned long long)c->s->clk, x, y, c->cur_addr,
           c->cur_ctrl & 0xFu, c->cur_ctrl, c->cur_pmod, c->cur_colr,
           c->cur_srca, colour);
#endif
}

static void put(vctx *c, int32_t x, int32_t y, uint16_t colour, uint16_t pmod)
{
    uint32_t o;
    int mesh = (pmod & 0x0100u) != 0;
#ifdef __3DS__
    const int mesh_blend = 0;
#else
    static int mesh_blend = -1;
#endif

    if (x < 0 || y < 0 || x >= FB_W) return;
    if (x > c->sys_x1 || y > c->sys_y1) return;

    /* User clipping. CMDPMOD bit 10 arms it and bit 9 picks the sense: 0 draws
     * INSIDE the window set by command 0x8, 1 draws OUTSIDE it. The window was
     * being latched and then never consulted, so every command that asked to
     * be clipped drew over the whole framebuffer instead (Ymir
     * VDP1IsPixelClipped: reject when "is outside" != clippingMode). */
    if (pmod & 0x0400u) {
        int outside = (x < c->usr_x0 || x > c->usr_x1 ||
                       y < c->usr_y0 || y > c->usr_y1);
        if (outside != (int)((pmod >> 9) & 1u)) return;
    }

    /* Mesh is a checkerboard write mask on Saturn hardware, not alpha blend.
     * Keep that hardware/Ymir behaviour as the default: Sonic R relies on it
     * for character shadows, and averaging the mesh colour with the road turns
     * those shadows into conspicuous solid brown polygons.  The smoother
     * transparent-mesh enhancement remains available explicitly. */
#ifndef __3DS__
    if (mesh_blend < 0) mesh_blend = getenv("SATURN_MESHBLEND") != NULL;
#endif
    if (mesh && !mesh_blend && (((x + y) & 1) != 0)) return;

    /* Clipping, texture/Gouraud sampling and mesh use the original draw Y.
     * FBCR.DIE then packs the selected field into the 256-row framebuffer
     * (Ymir VDP1PlotPixel). A 448-line command must not be clipped at 256. */
    if (c->draw_flags & SATURN_VDP1_DIE) {
        if ((c->draw_flags & SATURN_VDP1_FIELD_SELECT) &&
            (y & 1) != ((c->draw_flags & SATURN_VDP1_DIL) != 0)) return;
        y >>= 1;
    }
    if (y >= FB_H) return;

    o = ((uint32_t)y * FB_W + (uint32_t)x) * 2u;

    /* Colour calculation. CMDPMOD bits 1-0 are a 2-bit MODE, and bit 2
     * (gouraud) is separate and has already been folded into `colour` by the
     * caller -- so this switches on `pmod & 3`, never `pmod & 7`.
     *
     * Ymir vdp_renderer_sw.cpp:1130. Mode 1 is the one worth spelling out: it
     * is SHADOW, which dims whatever is already in the framebuffer and does
     * not write the source colour at all. We previously treated mode 1 as
     * "halve the source" and had no shadow at all, and a later attempt to read
     * bits 1-0 as two independent flags made mode 3 halve the source *and*
     * blend it. Both are wrong; the hardware picks exactly one of four. */
    switch (pmod & 3u) {
    case 0:                                  /* Replace                     */
        break;
    case 1: {                                /* Shadow: halve DESTINATION   */
        uint16_t un = (uint16_t)((c->fb[o] << 8) | c->fb[o + 1]);
        if (!(un & 0x8000u)) return;         /* transparent dst: nothing     */
        colour = (uint16_t)(0x8000u
               | (((un        & 0x1Fu) >> 1))
               | (((un >>  5) & 0x1Fu) >> 1) << 5
               | (((un >> 10) & 0x1Fu) >> 1) << 10);
        break;
    }
    case 2: {                                /* Half-luminance of SOURCE    */
        uint16_t r = (uint16_t)( colour        & 0x1Fu);
        uint16_t g = (uint16_t)((colour >>  5) & 0x1Fu);
        uint16_t b = (uint16_t)((colour >> 10) & 0x1Fu);
        /* msb comes from the source, it is not forced on. */
        colour = (uint16_t)((colour & 0x8000u)
               | (r >> 1) | ((g >> 1) << 5) | ((b >> 1) << 10));
        break;
    }
    default: {                               /* Half-transparency           */
        uint16_t un = (uint16_t)((c->fb[o] << 8) | c->fb[o + 1]);
        if (un & 0x8000u) {
            uint16_t r = (uint16_t)((( colour        & 0x1Fu) + ( un        & 0x1Fu)) >> 1);
            uint16_t g = (uint16_t)((((colour >>  5) & 0x1Fu) + ((un >>  5) & 0x1Fu)) >> 1);
            uint16_t b = (uint16_t)((((colour >> 10) & 0x1Fu) + ((un >> 10) & 0x1Fu)) >> 1);
            colour = (uint16_t)(0x8000u | r | (g << 5) | (b << 10));
        }
        break;
    }
    }

    pixprobe(c, x, y, colour);
#ifdef __3DS__
    {
        uint16_t be = __builtin_bswap16(colour);
        memcpy(c->fb + o, &be, 2u);
    }
#else
    if (mesh && mesh_blend) {
        /* Ymir's enhancement renders mesh commands to a second colour
         * framebuffer.  Keeping the normal framebuffer untouched is crucial:
         * it contains the VDP1 pixel that must be visible through a shield,
         * smoke cloud, etc.  The compositor merges the two later. */
        c->meshfb[o]     = (uint8_t)(colour >> 8);
        c->meshfb[o + 1] = (uint8_t)colour;
    } else {
        c->fb[o]     = (uint8_t)(colour >> 8);
        c->fb[o + 1] = (uint8_t)colour;
        /* A later ordinary sprite erases an earlier mesh at this pixel. */
        c->meshfb[o] = c->meshfb[o + 1] = 0;
    }
#endif
    c->pixels++;
}

/* The overwhelmingly common game path is an ordinary replace-mode pixel:
 * no user clipping, mesh, shadow, half-luminance or transparency blend. Keep
 * the exact bounds/system-clip checks and framebuffer effects, but select this
 * path once per command instead of re-decoding CMDPMOD for every pixel. */
static inline void put_replace(vctx *c, int32_t x, int32_t y, uint16_t colour)
{
    uint32_t o;

    if ((uint32_t)x >= FB_W || y < 0) return;
    if (x > c->sys_x1 || y > c->sys_y1) return;

    if (c->draw_flags & SATURN_VDP1_DIE) {
        if ((c->draw_flags & SATURN_VDP1_FIELD_SELECT) &&
            (y & 1) != ((c->draw_flags & SATURN_VDP1_DIL) != 0)) return;
        y >>= 1;
    }
    if (y >= FB_H) return;

    o = ((uint32_t)y * FB_W + (uint32_t)x) * 2u;
    pixprobe(c, x, y, colour);
#ifdef __3DS__
    {
        uint16_t be = __builtin_bswap16(colour);
        memcpy(c->fb + o, &be, 2u);
    }
#else
    c->fb[o]     = (uint8_t)(colour >> 8);
    c->fb[o + 1] = (uint8_t)colour;
    c->meshfb[o] = c->meshfb[o + 1] = 0;
#endif
    c->pixels++;
}

/* Resolve one texel to an RGB555 value. Returns 0 if the texel is transparent. */
static uint16_t texel(vctx *c, uint32_t chr, uint32_t texpos, uint32_t tx,
                      uint16_t colr, uint16_t pmod, int *transparent)
{
    const uint8_t *vram = c->vram;
    /* CMDPMOD: colour mode is bits 5-3; bits 2-0 are the colour-calculation
     * field (gouraud etc.) and bit 6 is SPD ("draw index 0"). Reading the
     * mode from bits 2-0 misdecoded every sprite whose colour-calc bits were
     * set -- the gouraud-shaded boot-logo sphere and half the CD player's
     * icons rendered through the wrong texel decoder. */
    unsigned mode = (pmod >> 3) & 7u;
    unsigned spd  = (pmod >> 6) & 1u;
    unsigned ecd  = (pmod >> 7) & 1u;   /* End Code Disable */
    uint32_t idx = 0;
    uint16_t v = 0;

    *transparent = 0;

    switch (mode) {
    case 0:   /* 16 colour, colour BANK (mode 0 is bank, 1 is LUT -- these
               * were swapped, and bank pixels also had bit 15 forced on.
               * Bit 15 is the mixed-mode RGB flag on the way back OUT of the
               * framebuffer, so every palette sprite was read back as RGB555
               * with its palette index in the red channel: the CD player's
               * icons and starfield rendered as red noise. The framebuffer
               * holds the PALETTE CODE (CMDCOLR + index) untouched; VDP2's
               * sprite-type decode does the rest. */
    case 1: { /* 16 colour, lookup table */
        uint32_t byte = chr + texpos / 2u;
        uint8_t  b    = vram[byte & (VDP1_VRAM_SZ - 1)];
        idx = (tx & 1) ? (b & 0x0F) : (b >> 4);
        /* END CODE. Per colour mode the all-ones value terminates the texture
         * line, and the pixel itself is skipped exactly like a transparent one
         * (Ymir `processEndCode`, then `if (hasEndCode || transparent) skip`).
         * CMDPMOD bit 7 (ECD) disables it. We drew end codes as real colours --
         * palette entry 15/255, usually black -- which is what put black blocks
         * around sprites that use them, NiGHTS' sparkles among them. */
        if (idx == 0x0Fu && !ecd) { *transparent = 1; return 0; }
        if (idx == 0 && !spd) { *transparent = 1; return 0; }
        if (mode == 1) {
            /* CLUT: 16 entries at CMDCOLR*8; entries pass through verbatim
             * (they may be RGB values or palette codes). */
            v = vram16_p(vram, ((uint32_t)colr << 3) + idx * 2u);
        } else {
            /* Bank mode ORs the index into a bank whose low bits the hardware
             * MASKS OFF -- it does not ADD (Ymir VDP1PlotTexturedQuad
             * precomputes colorBank &= 0xFFF0/0xFFC0/0xFF80/0xFF00, then
             * VDP1PlotTexturedLine does `color |= colorBank`). Adding lets a
             * CMDCOLR with dirty low bits carry into the palette-code,
             * colour-calculation and PRIORITY fields of the framebuffer word. */
            v = (uint16_t)((colr & 0xFFF0u) | idx);
        }
        break;
    }
    case 2:   /* 64 colour  */
    case 3:   /* 128 colour */
    case 4: { /* 256 colour */
        static const uint16_t bankmask[3] = { 0xFFC0u, 0xFF80u, 0xFF00u };
        static const uint16_t idxmask[3]  = { 0x003Fu, 0x007Fu, 0x00FFu };
        uint32_t byte = chr + texpos;
        idx = vram[byte & (VDP1_VRAM_SZ - 1)];
        if (idx == 0xFFu && !ecd) { *transparent = 1; return 0; }   /* end code */
        if (idx == 0 && !spd) { *transparent = 1; return 0; }
        v = (uint16_t)((colr & bankmask[mode - 2]) | (idx & idxmask[mode - 2]));
        break;
    }
    default: { /* 5: RGB555 direct */
        uint32_t byte = chr + texpos * 2u;
        v = vram16_p(vram, byte);
        if (v == 0x7FFFu && !ecd) { *transparent = 1; return 0; }   /* end code */
        if (!(v & 0x8000u) && !spd) { *transparent = 1; return 0; }
        break;
    }
    }
    return v;
}

/* Interpolate a gouraud colour across the quad, if enabled. */
static uint16_t shade(vctx *c, uint16_t base, uint32_t grda, int use_g,
                      int32_t u, int32_t v, int32_t umax, int32_t vmax)
{
    uint16_t g0, g1, g2, g3;
    int32_t r, g, b;
    int32_t ru, rv;

    if (!use_g || !grda) return base;
    if (umax <= 0) umax = 1;
    if (vmax <= 0) vmax = 1;

    g0 = vram16_p(c->vram, grda * 8u + 0);   /* A */
    g1 = vram16_p(c->vram, grda * 8u + 2);   /* B */
    g2 = vram16_p(c->vram, grda * 8u + 4);   /* C */
    g3 = vram16_p(c->vram, grda * 8u + 6);   /* D */

    ru = (u * 32) / umax;
    rv = (v * 32) / vmax;

#define CH(x, sh) (int32_t)(((x) >> (sh)) & 0x1F)
    /* Bilinear across the four vertex colours. */
    r = ((CH(g0,0)*(32-ru) + CH(g1,0)*ru) * (32-rv) +
         (CH(g3,0)*(32-ru) + CH(g2,0)*ru) * rv) / 1024;
    g = ((CH(g0,5)*(32-ru) + CH(g1,5)*ru) * (32-rv) +
         (CH(g3,5)*(32-ru) + CH(g2,5)*ru) * rv) / 1024;
    b = ((CH(g0,10)*(32-ru) + CH(g1,10)*ru) * (32-rv) +
         (CH(g3,10)*(32-ru) + CH(g2,10)*ru) * rv) / 1024;
#undef CH

    /* Gouraud on the Saturn offsets the base colour around mid-grey. */
    {
        int32_t br = (int32_t)( base        & 0x1F) + r - 16;
        int32_t bg = (int32_t)((base >>  5) & 0x1F) + g - 16;
        int32_t bb = (int32_t)((base >> 10) & 0x1F) + b - 16;
        if (br < 0)  br = 0;
        if (br > 31) br = 31;
        if (bg < 0)  bg = 0;
        if (bg > 31) bg = 31;
        if (bb < 0)  bb = 0;
        if (bb > 31) bb = 31;
        /* Gouraud changes RGB component bits, preserving the input MSB.
         * Forcing it on converts palette-coded dots into direct RGB. */
        return (uint16_t)((base & 0x8000u) | br | (bg << 5) | (bb << 10));
    }
}

/* Exact fast uint32 divmod for den <= 512 (eliminates ARM11 __aeabi_uidivmod
 * per scanline in VDP1 distorted/scaled quads). Mathematically 100% identical
 * to (num / den, num % den): since R = floor(2^32 / den), q = (num * R) >> 32
 * is always floor(num/den) or floor(num/den) - 1, corrected in one compare. */
static uint32_t g_vdp1_recip[513];
static int      g_vdp1_recip_ready;
static void vdp1_recip_init(void)
{
    g_vdp1_recip[0] = 0u;
    g_vdp1_recip[1] = 0xFFFFFFFFu;
    for (uint32_t d = 2u; d <= 512u; d++)
        g_vdp1_recip[d] = (uint32_t)((1ULL << 32) / d);
    g_vdp1_recip_ready = 1;
}
static inline void vdp1_divmod(uint32_t num, uint32_t den, uint32_t *q, uint32_t *r)
{
    if (den == num) { *q = 1u; *r = 0u; return; }
    if (den == 1u)  { *q = num; *r = 0u; return; }
    if (__builtin_expect(den <= 512u, 1)) {
        uint32_t qq = (uint32_t)(((uint64_t)num * g_vdp1_recip[den]) >> 32);
        uint32_t rr = num - qq * den;
        if (rr >= den) { qq++; rr -= den; }
        *q = qq;
        *r = rr;
    } else {
        *q = num / den;
        *r = num % den;
    }
}

/* Rasterise a quad, optionally textured. A/B/C/D are in draw-space. */
static void quad(vctx *c, int32_t xa, int32_t ya, int32_t xb, int32_t yb,
                 int32_t xc, int32_t yc, int32_t xd, int32_t yd,
                 uint32_t chr, uint32_t tw, uint32_t th,
                 uint16_t colr, uint16_t pmod, uint32_t grda,
                 uint16_t flat, int textured, unsigned flip)
{
    /* Step count over the longer of the two "vertical" edges.
     *
     * Per Ymir vdp1_steppers.hpp QuadStepper: each delta is SIGN-EXTENDED TO
     * 13 BITS before abs(), and the maximum is masked to 12 bits. Both matter.
     * The coordinates are already 13-bit signed (-4096..4095), so a difference
     * can reach +-8190, which does NOT fit in 13 bits -- the hardware wraps it.
     * A delta of 8000 is really -192. Computing the delta in full precision
     * instead drew a quad stretched across the whole screen where the hardware
     * draws a short one, which is how long-span geometry (a road running to the
     * horizon) came out wrong. Masking to 0xFFF also WRAPS where we used to
     * saturate at 4096. */
    int32_t d1 = abs(se13(xd - xa)), d2 = abs(se13(yd - ya));
    int32_t d3 = abs(se13(xc - xb)), d4 = abs(se13(yc - yb));
    int32_t steps = d1;
    edgestep eL, eR;
    /* Gouraud is CMDPMOD BIT 2, not the value 4: bits 1-0 carry half-luminance
     * and half-transparency alongside it, so 5, 6 and 7 are gouraud too and
     * were all falling through unshaded. */
    int use_g = (pmod & 4u) != 0;
    int fast_replace = (pmod & 0x0503u) == 0;

    if (d2 > steps) steps = d2;
    if (d3 > steps) steps = d3;
    if (d4 > steps) steps = d4;
    /* No texture-height bump: forcing steps up to th made the top screen row
     * rasterise twice (i=0 and i=1 both landing on it), so every sprite's
     * first row showed the SECOND texel row. Minification falls out of the
     * ty mapping by itself. */
    /* Ymir masks the major delta to 12 bits (`m_dmaj = max(...) & 0xFFF`). */
    steps &= 0xFFF;
    if (steps <= 0) steps = 1;

    /* In Vulkan mode the command walker still resolves coordinates and
     * register state at the hardware-visible instant, but the CPU never
     * enters the pixel loops below. The compute renderer consumes these in
     * exact submission order and keeps both Saturn framebuffers persistent. */
#ifndef __3DS__
    if (vdp1_gpu_is_bound(c->s)) {
        saturn_vk_vdp1_op op;
        memset(&op, 0, sizeof op);
        op.kind = SATURN_VK_VDP1_QUAD;
        op.target = (uint32_t)c->s->fb_draw;
        op.xy[0] = xa; op.xy[1] = ya; op.xy[2] = xb; op.xy[3] = yb;
        op.xy[4] = xc; op.xy[5] = yc; op.xy[6] = xd; op.xy[7] = yd;
        op.chr = chr; op.tw = tw; op.th = th;
        op.colr = colr; op.pmod = pmod; op.grda = grda;
        op.flat = flat; op.textured = (uint32_t)textured;
        op.flip = flip | ((c->cur_ctrl & 15u) << 8) | c->draw_flags;
        op.sys_x1 = c->sys_x1; op.sys_y1 = c->sys_y1;
        op.usr_x0 = c->usr_x0; op.usr_y0 = c->usr_y0;
        op.usr_x1 = c->usr_x1; op.usr_y1 = c->usr_y1;
        if (gpu_emit(c, &op)) {
            int32_t top = abs(xb - xa), bottom = abs(xc - xd);
            int32_t side = abs(yb - ya);
            if (abs(yc - yd) > side) side = abs(yc - yd);
            if (bottom > top) top = bottom;
            c->pixels += (uint32_t)((top + 1) * (side + 1));
            return;
        }
    }
#endif

    if (__builtin_expect(!g_vdp1_recip_ready, 0)) vdp1_recip_init();

    /* Fast path for axis-aligned textured replace-mode sprites (covers normal,
     * scaled, and axis-aligned distorted sprites — 99% of 2D Saturn titles!).
     * Exact same texel mapping, clipping, and pixel accounting as quad(). */
    if (textured && fast_replace && !use_g && !(c->draw_flags & SATURN_VDP1_DIE) &&
        tw > 0 && th > 0 && xa == xd && xb == xc && ya == yb && yc == yd) {
        int32_t dx = xb - xa, dy = yd - ya;
        int32_t adx = abs(dx), ady = abs(dy);
        if (adx > 0 && ady > 0 && adx == abs(se13(dx)) && ady == abs(se13(dy)) &&
            adx <= 0xFFF && ady <= 0xFFF) {
            const uint8_t *vram = c->vram;
            uint8_t *fb = c->fb;
#ifndef __3DS__
            uint8_t *mesh = c->meshfb;
#endif
            unsigned mode = (pmod >> 3) & 7u;
            unsigned spd  = (pmod >> 6) & 1u;
            unsigned ecd  = (pmod >> 7) & 1u;
            /* Unified big-endian 16-entry LUT for BOTH mode 0 (bank) and mode 1
             * (CLUT): eliminates per-pixel mode branch & byte-swap on writes! */
            uint16_t lut_be[16];
            if (mode == 1u) {
                uint32_t lb = (uint32_t)colr << 3;
                for (unsigned k = 0; k < 16u; k++)
                    memcpy(&lut_be[k], vram + ((lb + k * 2u) & (VDP1_VRAM_SZ - 2u)), 2u);
            } else if (mode == 0u) {
                uint16_t bank0 = (uint16_t)(colr & 0xFFF0u);
                for (unsigned k = 0; k < 16u; k++) {
                    uint16_t v = (uint16_t)(bank0 | k);
                    lut_be[k] = __builtin_bswap16(v);
                }
            }
            int32_t max_x = c->sys_x1 < (FB_W - 1) ? c->sys_x1 : (FB_W - 1);
            int32_t max_y = c->sys_y1 < (FB_H - 1) ? c->sys_y1 : (FB_H - 1);
            int32_t xstep = (dx > 0) ? 1 : -1;
            int32_t ystep = (dy > 0) ? 1 : -1;
            int32_t n = adx;
            uint32_t tx_den = (uint32_t)n + 1u;
            int one_to_one_x = (tx_den == tw);
            uint32_t tx_q = 1u, tx_r = 0u;
            if (!one_to_one_x) vdp1_divmod(tw, tx_den, &tx_q, &tx_r);
            uint32_t ty_den = (uint32_t)ady + 1u;
            uint32_t ty_q = 1u, ty_r = 0u;
            if (ty_den != th) vdp1_divmod(th, ty_den, &ty_q, &ty_r);
            uint32_t ty_base = 0, ty_acc = 0;
            int32_t j_start = 0, j_end = n;
            /* Pre-clip horizontal span [j_start .. j_end] to [0 .. max_x]. */
            if (xstep > 0) {
                if (xa > max_x || xb < 0) return;
                if (xa < 0) j_start = -xa;
                if (xb > max_x) j_end = max_x - xa;
            } else {
                if (xb > max_x || xa < 0) return;
                if (xa > max_x) j_start = xa - max_x;
                if (xb < 0) j_end = xa;
            }
            if (j_start > j_end) return;

            /* Advance initial tx_base/tx_acc to j_start once (fits in 32-bit!). */
            uint32_t tx_init_base = 0, tx_init_acc = 0;
            if (!one_to_one_x && j_start > 0) {
                uint32_t num = (uint32_t)j_start * tw;
                tx_init_base = num / tx_den;
                tx_init_acc  = num % tx_den;
            }
            uint32_t drawn = 0;
            static const uint16_t bmask8[3] = { 0xFFC0u, 0xFF80u, 0xFF00u };
            static const uint16_t imask8[3] = { 0x003Fu, 0x007Fu, 0x00FFu };
            uint16_t bank8 = (mode >= 2u && mode <= 4u) ? (uint16_t)(colr & bmask8[mode - 2u]) : 0u;
            uint16_t idxm8 = (mode >= 2u && mode <= 4u) ? imask8[mode - 2u] : 0u;

            for (int32_t i = 0; i <= ady; i++) {
                int32_t py = ya + i * ystep;
                uint32_t ty = ty_base;
                ty_base += ty_q; ty_acc += ty_r;
                if (ty_acc >= ty_den) { ty_base++; ty_acc -= ty_den; }
                if (py < 0 || py > max_y) continue;
                if (flip & 2u) ty = th - 1u - ty;
                if (ty >= th) ty = th - 1u;
                uint32_t row_texel = ty * tw;
                uint32_t row_fb = (uint32_t)py * FB_W;

                if (one_to_one_x && mode <= 1u) {
                    /* Ultra-fast 1:1 4bpp bank/CLUT path (unflipped & h-flipped,
                     * supporting BOTH ecd=1 [100% of Princess Crown!] and ecd=0). */
                    uint32_t row_byte = chr + (row_texel >> 1);
                    int32_t px = xa + j_start * xstep;
                    int32_t px_step_b = xstep * 2;
                    uint8_t *dst = fb + (row_fb + (uint32_t)px) * 2u;
#ifndef __3DS__
                    uint8_t *mdst = mesh + (row_fb + (uint32_t)px) * 2u;
#endif
                    if (ecd && !spd && !(flip & 1u) && row_byte + ((uint32_t)j_end >> 1) < VDP1_VRAM_SZ) {
                        /* ecd=1, spd=0 unflipped: 4-byte (8-pixel) zero-skip +
                         * single 32-bit dual-pixel store when both nibbles opaque! */
                        int32_t j = j_start;
                        if (j & 1) {
                            uint8_t b = vram[row_byte + ((uint32_t)j >> 1)];
                            uint32_t idx = b & 0x0Fu;
                            if (idx != 0u) {
                                memcpy(dst, &lut_be[idx], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
                            dst += px_step_b;
#ifndef __3DS__
                            mdst += px_step_b;
#endif
                            j++;
                        }
                        const uint8_t *src = vram + row_byte + ((uint32_t)j >> 1);
                        int32_t px_step_2 = px_step_b * 2;
                        int32_t px_step_8 = px_step_b * 8;
                        for (; j + 7 <= j_end; j += 8) {
                            uint32_t w4;
                            memcpy(&w4, src, 4u);
                            if (w4 == 0u) {
                                src += 4;
                                dst += px_step_8;
#ifndef __3DS__
                                mdst += px_step_8;
#endif
                                continue;
                            }
                            for (int k = 0; k < 4; k++, dst += px_step_2) {
                                uint8_t b = *src++;
                                if (b == 0u) {
#ifndef __3DS__
                                    mdst += px_step_2;
#endif
                                    continue;
                                }
                                uint32_t hi = (uint32_t)(b >> 4);
                                uint32_t lo = b & 0x0Fu;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                                if (hi && lo) {
                                    if (xstep > 0) {
                                        uint32_t pair = (uint32_t)lut_be[hi] | ((uint32_t)lut_be[lo] << 16);
                                        memcpy(dst, &pair, 4u);
#ifndef __3DS__
                                        memset(mdst, 0, 4u);
#endif
                                    } else {
                                        uint32_t pair = (uint32_t)lut_be[lo] | ((uint32_t)lut_be[hi] << 16);
                                        memcpy(dst - 2, &pair, 4u);
#ifndef __3DS__
                                        memset(mdst - 2, 0, 4u);
#endif
                                    }
                                    drawn += 2u;
#ifndef __3DS__
                                    mdst += px_step_2;
#endif
                                    continue;
                                }
#endif
                                if (hi) {
                                    memcpy(dst, &lut_be[hi], 2u);
#ifndef __3DS__
                                    mdst[0] = mdst[1] = 0;
#endif
                                    drawn++;
                                }
                                if (lo) {
                                    memcpy(dst + px_step_b, &lut_be[lo], 2u);
#ifndef __3DS__
                                    mdst[px_step_b] = mdst[px_step_b + 1] = 0;
#endif
                                    drawn++;
                                }
#ifndef __3DS__
                                mdst += px_step_2;
#endif
                            }
                        }
                        for (; j + 1 <= j_end; j += 2, dst += px_step_2) {
                            uint8_t b = *src++;
                            if (b == 0u) {
#ifndef __3DS__
                                mdst += px_step_2;
#endif
                                continue;
                            }
                            uint32_t hi = (uint32_t)(b >> 4);
                            uint32_t lo = b & 0x0Fu;
                            if (hi) {
                                memcpy(dst, &lut_be[hi], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
                            if (lo) {
                                memcpy(dst + px_step_b, &lut_be[lo], 2u);
#ifndef __3DS__
                                mdst[px_step_b] = mdst[px_step_b + 1] = 0;
#endif
                                drawn++;
                            }
#ifndef __3DS__
                            mdst += px_step_2;
#endif
                        }
                        if (j == j_end) {
                            uint8_t b = *src;
                            uint32_t hi = (uint32_t)(b >> 4);
                            if (hi != 0u) {
                                memcpy(dst, &lut_be[hi], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
                        }
                    } else if (ecd && !spd && (flip & 1u) && row_byte + ((tw - 1u) >> 1) < VDP1_VRAM_SZ) {
                        /* ecd=1, spd=0 h-flipped: 4-byte zero-skip + dual-pixel store. */
                        int32_t j = j_start;
                        uint32_t tx = tw - 1u - (uint32_t)j;
                        if ((tx & 1u) == 0u) {
                            uint8_t b = vram[row_byte + (tx >> 1)];
                            uint32_t hi = (uint32_t)(b >> 4);
                            if (hi != 0u) {
                                memcpy(dst, &lut_be[hi], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
                            dst += px_step_b;
#ifndef __3DS__
                            mdst += px_step_b;
#endif
                            j++;
                            tx--;
                        }
                        const uint8_t *src = vram + row_byte + (tx >> 1);
                        int32_t px_step_2 = px_step_b * 2;
                        int32_t px_step_8 = px_step_b * 8;
                        for (; j + 7 <= j_end; j += 8) {
                            uint32_t w4;
                            memcpy(&w4, src - 3, 4u);
                            if (w4 == 0u) {
                                src -= 4;
                                dst += px_step_8;
#ifndef __3DS__
                                mdst += px_step_8;
#endif
                                continue;
                            }
                            for (int k = 0; k < 4; k++, dst += px_step_2) {
                                uint8_t b = *src--;
                                if (b == 0u) {
#ifndef __3DS__
                                    mdst += px_step_2;
#endif
                                    continue;
                                }
                                uint32_t lo = b & 0x0Fu;
                                uint32_t hi = (uint32_t)(b >> 4);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                                if (lo && hi) {
                                    if (xstep > 0) {
                                        uint32_t pair = (uint32_t)lut_be[lo] | ((uint32_t)lut_be[hi] << 16);
                                        memcpy(dst, &pair, 4u);
#ifndef __3DS__
                                        memset(mdst, 0, 4u);
#endif
                                    } else {
                                        uint32_t pair = (uint32_t)lut_be[hi] | ((uint32_t)lut_be[lo] << 16);
                                        memcpy(dst - 2, &pair, 4u);
#ifndef __3DS__
                                        memset(mdst - 2, 0, 4u);
#endif
                                    }
                                    drawn += 2u;
#ifndef __3DS__
                                    mdst += px_step_2;
#endif
                                    continue;
                                }
#endif
                                if (lo) {
                                    memcpy(dst, &lut_be[lo], 2u);
#ifndef __3DS__
                                    mdst[0] = mdst[1] = 0;
#endif
                                    drawn++;
                                }
                                if (hi) {
                                    memcpy(dst + px_step_b, &lut_be[hi], 2u);
#ifndef __3DS__
                                    mdst[px_step_b] = mdst[px_step_b + 1] = 0;
#endif
                                    drawn++;
                                }
#ifndef __3DS__
                                mdst += px_step_2;
#endif
                            }
                        }
                        for (; j + 1 <= j_end; j += 2, dst += px_step_2) {
                            uint8_t b = *src--;
                            if (b == 0u) {
#ifndef __3DS__
                                mdst += px_step_2;
#endif
                                continue;
                            }
                            uint32_t lo = b & 0x0Fu;
                            uint32_t hi = (uint32_t)(b >> 4);
                            if (lo) {
                                memcpy(dst, &lut_be[lo], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
                            if (hi) {
                                memcpy(dst + px_step_b, &lut_be[hi], 2u);
#ifndef __3DS__
                                mdst[px_step_b] = mdst[px_step_b + 1] = 0;
#endif
                                drawn++;
                            }
#ifndef __3DS__
                            mdst += px_step_2;
#endif
                        }
                        if (j == j_end) {
                            uint8_t b = *src;
                            uint32_t lo = b & 0x0Fu;
                            if (lo != 0u) {
                                memcpy(dst, &lut_be[lo], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
                        }
                    } else if (!ecd && !spd && !(flip & 1u) && row_byte + ((uint32_t)j_end >> 1) < VDP1_VRAM_SZ) {
                        /* Unflipped pair-wise 4bpp decode: 1 byte load per 2 pixels! */
                        int32_t j = j_start;
                        if (j & 1) {
                            uint8_t b = vram[row_byte + ((uint32_t)j >> 1)];
                            uint32_t idx = b & 0x0Fu;
                            if (idx != 0u && idx != 0x0Fu) {
                                memcpy(dst, &lut_be[idx], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
                            dst += px_step_b;
#ifndef __3DS__
                            mdst += px_step_b;
#endif
                            j++;
                        }
                        const uint8_t *src = vram + row_byte + ((uint32_t)j >> 1);
                        int32_t px_step_2 = px_step_b * 2;
                        for (; j + 1 <= j_end; j += 2, dst += px_step_2) {
                            uint8_t b = *src++;
                            if (b == 0u) {
#ifndef __3DS__
                                mdst += px_step_2;
#endif
                                continue;
                            }
                            uint32_t hi = (uint32_t)(b >> 4);
                            if (hi != 0u && hi != 0x0Fu) {
                                memcpy(dst, &lut_be[hi], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
                            uint32_t lo = b & 0x0Fu;
                            if (lo != 0u && lo != 0x0Fu) {
                                memcpy(dst + px_step_b, &lut_be[lo], 2u);
#ifndef __3DS__
                                mdst[px_step_b] = mdst[px_step_b + 1] = 0;
#endif
                                drawn++;
                            }
#ifndef __3DS__
                            mdst += px_step_2;
#endif
                        }
                        if (j == j_end) {
                            uint8_t b = *src;
                            uint32_t hi = (uint32_t)(b >> 4);
                            if (hi != 0u && hi != 0x0Fu) {
                                memcpy(dst, &lut_be[hi], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
                        }
                    } else if (!ecd && !spd && (flip & 1u) && row_byte + ((tw - 1u) >> 1) < VDP1_VRAM_SZ) {
                        /* H-flipped pair-wise 4bpp decode (every left-facing sprite!). */
                        int32_t j = j_start;
                        uint32_t tx = tw - 1u - (uint32_t)j;
                        if ((tx & 1u) == 0u) {
                            uint8_t b = vram[row_byte + (tx >> 1)];
                            uint32_t hi = (uint32_t)(b >> 4);
                            if (hi != 0u && hi != 0x0Fu) {
                                memcpy(dst, &lut_be[hi], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
                            dst += px_step_b;
#ifndef __3DS__
                            mdst += px_step_b;
#endif
                            j++;
                            tx--;
                        }
                        const uint8_t *src = vram + row_byte + (tx >> 1);
                        int32_t px_step_2 = px_step_b * 2;
                        for (; j + 1 <= j_end; j += 2, dst += px_step_2) {
                            uint8_t b = *src--;
                            if (b == 0u) {
#ifndef __3DS__
                                mdst += px_step_2;
#endif
                                continue;
                            }
                            uint32_t lo = b & 0x0Fu;
                            if (lo != 0u && lo != 0x0Fu) {
                                memcpy(dst, &lut_be[lo], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
                            uint32_t hi = (uint32_t)(b >> 4);
                            if (hi != 0u && hi != 0x0Fu) {
                                memcpy(dst + px_step_b, &lut_be[hi], 2u);
#ifndef __3DS__
                                mdst[px_step_b] = mdst[px_step_b + 1] = 0;
#endif
                                drawn++;
                            }
#ifndef __3DS__
                            mdst += px_step_2;
#endif
                        }
                        if (j == j_end) {
                            uint8_t b = *src;
                            uint32_t lo = b & 0x0Fu;
                            if (lo != 0u && lo != 0x0Fu) {
                                memcpy(dst, &lut_be[lo], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
                        }
                    } else {
                        for (int32_t j = j_start; j <= j_end; j++, dst += px_step_b) {
                            uint32_t tx = (flip & 1u) ? (tw - 1u - (uint32_t)j) : (uint32_t)j;
                            uint8_t b = vram[(row_byte + (tx >> 1)) & (VDP1_VRAM_SZ - 1u)];
                            uint32_t idx = (tx & 1u) ? (b & 0x0Fu) : (uint32_t)(b >> 4);
                            if ((!ecd && idx == 0x0Fu) || (!spd && idx == 0u)) {
#ifndef __3DS__
                                mdst += px_step_b;
#endif
                                continue;
                            }
                            memcpy(dst, &lut_be[idx], 2u);
#ifndef __3DS__
                            mdst[0] = mdst[1] = 0;
                            mdst += px_step_b;
#endif
                            drawn++;
                        }
                    }
                } else if (mode <= 1u && !spd && (chr + ((row_texel + tw - 1u) >> 1)) < VDP1_VRAM_SZ) {
                    /* Fast scaled 4bpp path (zoomed sprites in combat/towns, ecd=1 & ecd=0!). */
                    const uint8_t *src_row = vram + chr + (row_texel >> 1);
                    uint32_t txb = tx_init_base, txa = tx_init_acc;
                    int32_t px = xa + j_start * xstep;
                    int32_t px_step_b = xstep * 2;
                    uint8_t *dst = fb + (row_fb + (uint32_t)px) * 2u;
#ifndef __3DS__
                    uint8_t *mdst = mesh + (row_fb + (uint32_t)px) * 2u;
#endif
                    int hflip = (flip & 1u) != 0;
                    if (ecd) {
                        for (int32_t j = j_start; j <= j_end; j++, dst += px_step_b) {
                            uint32_t tx = txb;
                            txb += tx_q; txa += tx_r;
                            if (txa >= tx_den) { txb++; txa -= tx_den; }
                            if (hflip) tx = tw - 1u - tx;
                            if (tx >= tw) tx = tw - 1u;
                            uint8_t b = src_row[tx >> 1];
                            uint32_t idx = (tx & 1u) ? (b & 0x0Fu) : (uint32_t)(b >> 4);
                            if (idx != 0u) {
                                memcpy(dst, &lut_be[idx], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
#ifndef __3DS__
                            mdst += px_step_b;
#endif
                        }
                    } else {
                        for (int32_t j = j_start; j <= j_end; j++, dst += px_step_b) {
                            uint32_t tx = txb;
                            txb += tx_q; txa += tx_r;
                            if (txa >= tx_den) { txb++; txa -= tx_den; }
                            if (hflip) tx = tw - 1u - tx;
                            if (tx >= tw) tx = tw - 1u;
                            uint8_t b = src_row[tx >> 1];
                            uint32_t idx = (tx & 1u) ? (b & 0x0Fu) : (uint32_t)(b >> 4);
                            if (idx != 0u && idx != 0x0Fu) {
                                memcpy(dst, &lut_be[idx], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
#ifndef __3DS__
                            mdst += px_step_b;
#endif
                        }
                    }
                } else if (one_to_one_x && mode >= 5u && !(flip & 1u) && xstep == 1 &&
                           (chr + (row_texel + (uint32_t)j_end + 1u) * 2u) <= VDP1_VRAM_SZ) {
                    /* Ultra-fast 1:1 unflipped RGB555 path (FMV movies & full-color sprites). */
                    const uint8_t *src = vram + chr + (row_texel + (uint32_t)j_start) * 2u;
                    int32_t px = xa + j_start;
                    uint8_t *dst = fb + (row_fb + (uint32_t)px) * 2u;
                    uint32_t cnt = (uint32_t)(j_end - j_start + 1);
#ifndef __3DS__
                    uint8_t *mdst = mesh + (row_fb + (uint32_t)px) * 2u;
#endif
                    if (spd && ecd) {
                        memcpy(dst, src, (size_t)cnt * 2u);
#ifndef __3DS__
                        memset(mdst, 0, (size_t)cnt * 2u);
#endif
                        drawn += cnt;
                    } else {
                        for (uint32_t k = 0; k < cnt; k++, src += 2, dst += 2) {
                            uint16_t raw;
                            memcpy(&raw, src, 2u);
                            uint16_t v = __builtin_bswap16(raw);
                            if ((!ecd && v == 0x7FFFu) || (!spd && !(v & 0x8000u))) {
#ifndef __3DS__
                                mdst += 2;
#endif
                                continue;
                            }
                            memcpy(dst, &raw, 2u);
#ifndef __3DS__
                            mdst[0] = mdst[1] = 0;
                            mdst += 2;
#endif
                            drawn++;
                        }
                    }
                } else {
                    uint32_t txb = tx_init_base, txa = tx_init_acc;
                    int32_t px = xa + j_start * xstep;
                    int32_t px_step_b = xstep * 2;
                    uint8_t *dst = fb + (row_fb + (uint32_t)px) * 2u;
#ifndef __3DS__
                    uint8_t *mdst = mesh + (row_fb + (uint32_t)px) * 2u;
#endif
                    for (int32_t j = j_start; j <= j_end; j++, dst += px_step_b) {
                        uint32_t tx;
                        if (one_to_one_x) {
                            tx = (uint32_t)j;
                        } else {
                            tx = txb;
                            txb += tx_q; txa += tx_r;
                            if (txa >= tx_den) { txb++; txa -= tx_den; }
                        }
                        if (flip & 1u) tx = tw - 1u - tx;
                        if (tx >= tw) tx = tw - 1u;
                        if (mode <= 1u) {
                            uint8_t b = vram[(chr + ((row_texel + tx) >> 1)) & (VDP1_VRAM_SZ - 1u)];
                            uint32_t idx = (tx & 1u) ? (b & 0x0Fu) : (uint32_t)(b >> 4);
                            if ((!ecd && idx == 0x0Fu) || (!spd && idx == 0u)) goto skip_px;
                            memcpy(dst, &lut_be[idx], 2u);
                        } else if (mode <= 4u) {
                            uint32_t idx = vram[(chr + row_texel + tx) & (VDP1_VRAM_SZ - 1u)];
                            if ((!ecd && idx == 0xFFu) || (!spd && idx == 0u)) goto skip_px;
                            uint16_t v = (uint16_t)(bank8 | (idx & idxm8));
                            uint16_t be = __builtin_bswap16(v);
                            memcpy(dst, &be, 2u);
                        } else {
                            uint32_t bo = (chr + (row_texel + tx) * 2u) & (VDP1_VRAM_SZ - 2u);
                            uint16_t v = (uint16_t)((vram[bo] << 8) | vram[bo + 1u]);
                            if ((!ecd && v == 0x7FFFu) || (!spd && !(v & 0x8000u))) goto skip_px;
                            dst[0] = vram[bo];
                            dst[1] = vram[bo + 1u];
                        }
#ifndef __3DS__
                        mdst[0] = mdst[1] = 0;
#endif
                        drawn++;
skip_px:
#ifndef __3DS__
                        mdst += px_step_b;
#endif
                        ;
                    }
                }
            }
            c->pixels += drawn;
            return;
        }
    }

    /* Left edge A->D, right edge B->C, both walked over `steps` increments. */
    edge_setup(&eL, xa, ya, xd, yd, steps);
    edge_setup(&eR, xb, yb, xc, yc, steps);

    uint32_t ty_den = (uint32_t)steps + 1u;
    uint32_t ty_q = 0u, ty_r = 0u;
    if (textured) vdp1_divmod(th, ty_den, &ty_q, &ty_r);
    uint32_t ty_base = 0u, ty_acc = 0u;

    /* Fast path for non-rectangular distorted 4bpp replace-mode quads
     * (mode 0 bank / mode 1 CLUT, spd=0, ecd=0 or 1 — Princess Crown's
     * animated skeletal characters, limbs, swords, capes, and rotated quads!).
     * Zero per-row divides, pre-swapped lut_be[16], inline line_step, and
     * zero per-pixel bounds checks when the span is inside the clip rect. */
    if (textured && fast_replace && !use_g && !(c->draw_flags & SATURN_VDP1_DIE) &&
        tw > 0 && th > 0 && ((pmod >> 3) & 7u) <= 1u && !((pmod >> 6) & 1u) &&
        (chr + ((th * tw) >> 1)) <= VDP1_VRAM_SZ) {
        const uint8_t *vram = c->vram;
        uint8_t *fb = c->fb;
#ifndef __3DS__
        uint8_t *mesh = c->meshfb;
#endif
        unsigned mode = (pmod >> 3) & 7u;
        unsigned ecd  = (pmod >> 7) & 1u;
        int hflip     = (flip & 1u) != 0;
        uint16_t lut_be[16];
        if (mode == 1u) {
            uint32_t lb = (uint32_t)colr << 3;
            for (unsigned k = 0; k < 16u; k++)
                memcpy(&lut_be[k], vram + ((lb + k * 2u) & (VDP1_VRAM_SZ - 2u)), 2u);
        } else {
            uint16_t bank0 = (uint16_t)(colr & 0xFFF0u);
            for (unsigned k = 0; k < 16u; k++) {
                uint16_t v = (uint16_t)(bank0 | k);
                lut_be[k] = __builtin_bswap16(v);
            }
        }
        const int32_t max_x = c->sys_x1 < (FB_W - 1) ? c->sys_x1 : (FB_W - 1);
        const int32_t max_y = c->sys_y1 < (FB_H - 1) ? c->sys_y1 : (FB_H - 1);
        uint32_t drawn = 0u;
        uint32_t prev_tx_den = 0u, prev_tx_q = 0u, prev_tx_r = 0u;

        for (int32_t i = 0; i <= steps; i++) {
            int32_t lx = eL.x, ly = eL.y;
            int32_t rx = eR.x, ry = eR.y;
            edge_step(&eL);
            edge_step(&eR);

            uint32_t ty = ty_base;
            ty_base += ty_q; ty_acc += ty_r;
            if (ty_acc >= ty_den) { ty_base++; ty_acc -= ty_den; }
            if (flip & 2u) ty = th - 1u - ty;
            if (ty >= th) ty = th - 1u;
            const uint8_t *trow = vram + chr + ((ty * tw) >> 1);

            int32_t sd = abs(rx - lx);
            int32_t sv = abs(ry - ly);
            int32_t n  = sd > sv ? sd : sv;
            if (n < 0) n = 0;
            if (n > 4096) n = 4096;
            uint32_t tx_den = (uint32_t)n + 1u;
            uint32_t tx_q, tx_r, tx_base = 0u, tx_acc = 0u;
            if (tx_den == prev_tx_den) {
                tx_q = prev_tx_q; tx_r = prev_tx_r;
            } else {
                vdp1_divmod(tw, tx_den, &tx_q, &tx_r);
                prev_tx_den = tx_den; prev_tx_q = tx_q; prev_tx_r = tx_r;
            }

            /* Fast horizontal span (sheared/trapezoid quads): zero aa, linear dst! */
            if (sv == 0 && sd < 2048) {
                int32_t py = ly & 0x7FF;
                if (py > max_y) continue;
                int32_t xstep = (rx >= lx) ? 1 : -1;
                if (lx >= 0 && lx <= max_x && rx >= 0 && rx <= max_x) {
                    int32_t px_step_b = xstep * 2;
                    uint8_t *dst = fb + ((uint32_t)py * FB_W + (uint32_t)lx) * 2u;
#ifndef __3DS__
                    uint8_t *mdst = mesh + ((uint32_t)py * FB_W + (uint32_t)lx) * 2u;
#endif
                    if (ecd) {
                        for (int32_t j = 0; j <= n; j++, dst += px_step_b) {
                            uint32_t tx = tx_base;
                            tx_base += tx_q; tx_acc += tx_r;
                            if (tx_acc >= tx_den) { tx_base++; tx_acc -= tx_den; }
                            if (hflip) tx = tw - 1u - tx;
                            if (tx >= tw) tx = tw - 1u;
                            uint8_t b = trow[tx >> 1];
                            uint32_t idx = (tx & 1u) ? (b & 0x0Fu) : (uint32_t)(b >> 4);
                            if (idx != 0u) {
                                memcpy(dst, &lut_be[idx], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
#ifndef __3DS__
                            mdst += px_step_b;
#endif
                        }
                    } else {
                        for (int32_t j = 0; j <= n; j++, dst += px_step_b) {
                            uint32_t tx = tx_base;
                            tx_base += tx_q; tx_acc += tx_r;
                            if (tx_acc >= tx_den) { tx_base++; tx_acc -= tx_den; }
                            if (hflip) tx = tw - 1u - tx;
                            if (tx >= tw) tx = tw - 1u;
                            uint8_t b = trow[tx >> 1];
                            uint32_t idx = (tx & 1u) ? (b & 0x0Fu) : (uint32_t)(b >> 4);
                            if (idx != 0u && idx != 0x0Fu) {
                                memcpy(dst, &lut_be[idx], 2u);
#ifndef __3DS__
                                mdst[0] = mdst[1] = 0;
#endif
                                drawn++;
                            }
#ifndef __3DS__
                            mdst += px_step_b;
#endif
                        }
                    }
                } else {
                    int32_t cur_x = lx;
                    uint32_t row_fb = (uint32_t)py * FB_W;
                    for (int32_t j = 0; j <= n; j++, cur_x += xstep) {
                        uint32_t tx = tx_base;
                        tx_base += tx_q; tx_acc += tx_r;
                        if (tx_acc >= tx_den) { tx_base++; tx_acc -= tx_den; }
                        int32_t px = cur_x & 0x7FF;
                        if (px > max_x) continue;
                        if (hflip) tx = tw - 1u - tx;
                        if (tx >= tw) tx = tw - 1u;
                        uint8_t b = trow[tx >> 1];
                        uint32_t idx = (tx & 1u) ? (b & 0x0Fu) : (uint32_t)(b >> 4);
                        if (idx == 0u || (!ecd && idx == 0x0Fu)) continue;
                        uint32_t o = (row_fb + (uint32_t)px) * 2u;
                        memcpy(fb + o, &lut_be[idx], 2u);
#ifndef __3DS__
                        mesh[o] = mesh[o + 1] = 0;
#endif
                        drawn++;
                    }
                }
                continue;
            }

            /* General rotated/diagonal span with inline Bresenham + AA corner pixel. */
            int32_t min_rx = lx < rx ? lx : rx, max_rx = lx > rx ? lx : rx;
            int32_t min_ry = ly < ry ? ly : ry, max_ry = ly > ry ? ly : ry;
            int span_in = (min_rx >= 1 && max_rx < max_x && min_ry >= 1 && max_ry < max_y);
            linestep ln;
            line_setup(&ln, lx, ly, rx, ry);
            int aa = line_step(&ln);
            int32_t cur_x = ln.x, cur_y = ln.y;
            uint32_t l_acc = ln.accum;
            const int32_t xm = ln.xMajInc, ym = ln.yMajInc, xn = ln.xMinInc, yn = ln.yMinInc;
            const int32_t aax = ln.aaXInc, aay = ln.aaYInc;
            const uint32_t l_num = ln.num, l_den = ln.den;
            const int32_t l_tgt = (int32_t)ln.accumTarget;

            if (span_in && ecd) {
                const int32_t step_maj = (ym * FB_W + xm) * 2;
                const int32_t step_min = (yn * FB_W + xn) * 2;
                const int32_t step_aa  = (aay * FB_W + aax) * 2;
                uint8_t *dst = fb + ((uint32_t)cur_y * FB_W + (uint32_t)cur_x) * 2u;
#ifndef __3DS__
                uint8_t *mdst = mesh + ((uint32_t)cur_y * FB_W + (uint32_t)cur_x) * 2u;
#endif
                for (int32_t j = 0; j <= n; j++) {
                    uint8_t *pdst = dst;
#ifndef __3DS__
                    uint8_t *pmdst = mdst;
#endif
                    int aa_now = aa;
                    dst += step_maj;
#ifndef __3DS__
                    mdst += step_maj;
#endif
                    l_acc -= l_num;
                    if ((int32_t)l_acc <= l_tgt) {
                        l_acc += l_den; dst += step_min;
#ifndef __3DS__
                        mdst += step_min;
#endif
                        aa = 1;
                    } else {
                        aa = 0;
                    }
                    uint32_t tx = tx_base;
                    tx_base += tx_q; tx_acc += tx_r;
                    if (tx_acc >= tx_den) { tx_base++; tx_acc -= tx_den; }
                    if (hflip) tx = tw - 1u - tx;
                    if (tx >= tw) tx = tw - 1u;
                    uint8_t b = trow[tx >> 1];
                    uint32_t idx = (tx & 1u) ? (b & 0x0Fu) : (uint32_t)(b >> 4);
                    if (idx == 0u) continue;
                    uint16_t be = lut_be[idx];
                    memcpy(pdst, &be, 2u);
#ifndef __3DS__
                    pmdst[0] = pmdst[1] = 0;
#endif
                    drawn++;
                    if (aa_now) {
                        memcpy(pdst + step_aa, &be, 2u);
#ifndef __3DS__
                        pmdst[step_aa] = pmdst[step_aa + 1] = 0;
#endif
                        drawn++;
                    }
                }
            } else if (span_in) {
                const int32_t step_maj = (ym * FB_W + xm) * 2;
                const int32_t step_min = (yn * FB_W + xn) * 2;
                const int32_t step_aa  = (aay * FB_W + aax) * 2;
                uint8_t *dst = fb + ((uint32_t)cur_y * FB_W + (uint32_t)cur_x) * 2u;
#ifndef __3DS__
                uint8_t *mdst = mesh + ((uint32_t)cur_y * FB_W + (uint32_t)cur_x) * 2u;
#endif
                for (int32_t j = 0; j <= n; j++) {
                    uint8_t *pdst = dst;
#ifndef __3DS__
                    uint8_t *pmdst = mdst;
#endif
                    int aa_now = aa;
                    dst += step_maj;
#ifndef __3DS__
                    mdst += step_maj;
#endif
                    l_acc -= l_num;
                    if ((int32_t)l_acc <= l_tgt) {
                        l_acc += l_den; dst += step_min;
#ifndef __3DS__
                        mdst += step_min;
#endif
                        aa = 1;
                    } else {
                        aa = 0;
                    }
                    uint32_t tx = tx_base;
                    tx_base += tx_q; tx_acc += tx_r;
                    if (tx_acc >= tx_den) { tx_base++; tx_acc -= tx_den; }
                    if (hflip) tx = tw - 1u - tx;
                    if (tx >= tw) tx = tw - 1u;
                    uint8_t b = trow[tx >> 1];
                    uint32_t idx = (tx & 1u) ? (b & 0x0Fu) : (uint32_t)(b >> 4);
                    if (idx == 0u || idx == 0x0Fu) continue;
                    uint16_t be = lut_be[idx];
                    memcpy(pdst, &be, 2u);
#ifndef __3DS__
                    pmdst[0] = pmdst[1] = 0;
#endif
                    drawn++;
                    if (aa_now) {
                        memcpy(pdst + step_aa, &be, 2u);
#ifndef __3DS__
                        pmdst[step_aa] = pmdst[step_aa + 1] = 0;
#endif
                        drawn++;
                    }
                }
            } else {
                for (int32_t j = 0; j <= n; j++) {
                    int32_t px = cur_x & 0x7FF, py = cur_y & 0x7FF;
                    int32_t apx = (cur_x + aax) & 0x7FF, apy = (cur_y + aay) & 0x7FF;
                    int aa_now = aa;
                    cur_x += xm; cur_y += ym;
                    l_acc -= l_num;
                    if ((int32_t)l_acc <= l_tgt) { l_acc += l_den; cur_x += xn; cur_y += yn; aa = 1; }
                    else                         { aa = 0; }
                    uint32_t tx = tx_base;
                    tx_base += tx_q; tx_acc += tx_r;
                    if (tx_acc >= tx_den) { tx_base++; tx_acc -= tx_den; }
                    if (hflip) tx = tw - 1u - tx;
                    if (tx >= tw) tx = tw - 1u;
                    uint8_t b = trow[tx >> 1];
                    uint32_t idx = (tx & 1u) ? (b & 0x0Fu) : (uint32_t)(b >> 4);
                    if (idx == 0u || (!ecd && idx == 0x0Fu)) continue;
                    uint16_t be = lut_be[idx];
                    if (px <= max_x && py <= max_y) {
                        uint32_t o = ((uint32_t)py * FB_W + (uint32_t)px) * 2u;
                        memcpy(fb + o, &be, 2u);
#ifndef __3DS__
                        mesh[o] = mesh[o + 1] = 0;
#endif
                        drawn++;
                    }
                    if (aa_now && apx <= max_x && apy <= max_y) {
                        uint32_t ao = ((uint32_t)apy * FB_W + (uint32_t)apx) * 2u;
                        memcpy(fb + ao, &be, 2u);
#ifndef __3DS__
                        mesh[ao] = mesh[ao + 1] = 0;
#endif
                        drawn++;
                    }
                }
            }
        }
        c->pixels += drawn;
        return;
    }

    /* Preload Gouraud vertex colors ONCE per quad (eliminates 4x vram16 +
     * 2x software __divsi3 per pixel on ARM11!). */
    int g_active = (use_g && grda != 0u);
    int32_t g0r = 0, g0g = 0, g0b = 0, g1r = 0, g1g = 0, g1b = 0;
    int32_t g2r = 0, g2g = 0, g2b = 0, g3r = 0, g3g = 0, g3b = 0;
    uint32_t rv_q = 0u, rv_r = 0u, rv_base = 0u, rv_acc = 0u;
    uint32_t rv_den = (uint32_t)(steps > 0 ? steps : 1);
    if (g_active) {
        uint16_t g0 = vram16_p(c->vram, grda * 8u + 0);
        uint16_t g1 = vram16_p(c->vram, grda * 8u + 2);
        uint16_t g2 = vram16_p(c->vram, grda * 8u + 4);
        uint16_t g3 = vram16_p(c->vram, grda * 8u + 6);
        g0r = g0 & 0x1F; g0g = (g0 >> 5) & 0x1F; g0b = (g0 >> 10) & 0x1F;
        g1r = g1 & 0x1F; g1g = (g1 >> 5) & 0x1F; g1b = (g1 >> 10) & 0x1F;
        g2r = g2 & 0x1F; g2g = (g2 >> 5) & 0x1F; g2b = (g2 >> 10) & 0x1F;
        g3r = g3 & 0x1F; g3g = (g3 >> 5) & 0x1F; g3b = (g3 >> 10) & 0x1F;
        rv_q = 32u / rv_den;
        rv_r = 32u % rv_den;
    }

    for (int32_t i = 0; i <= steps; i++) {
        int32_t lx, ly, rx, ry;
        lx = eL.x; ly = eL.y;
        rx = eR.x; ry = eR.y;
        edge_step(&eL);
        edge_step(&eR);
        int32_t sd = abs(rx - lx);
        int32_t sv = abs(ry - ly);
        int32_t n  = sd > sv ? sd : sv;
        linestep ln;
        if (n < 0) n = 0;
        if (n > 4096) n = 4096;
        /* A zero-length span is ONE pixel, not two -- `n = 1` here used to
         * double-plot every degenerate span. */
        line_setup(&ln, lx, ly, rx, ry);
        /* This first step undoes the setup's pre-backup and lands on the start
         * pixel; its return value is the anti-alias flag for THAT pixel. */
        int aa = line_step(&ln);

        uint32_t ty = 0, row_texel = 0;
        uint32_t tx_base = 0, tx_q = 0, tx_r = 0, tx_acc = 0;
        uint32_t tx_den = (uint32_t)n + 1u;
        if (textured) {
            ty = ty_base;
            ty_base += ty_q; ty_acc += ty_r;
            if (ty_acc >= ty_den) { ty_base++; ty_acc -= ty_den; }
            if (flip & 2u) ty = th - 1u - ty;
            if (ty >= th) ty = th - 1u;
            row_texel = ty * tw;
            vdp1_divmod(tw, tx_den, &tx_q, &tx_r);
        }

        int32_t gr_l = 0, gg_l = 0, gb_l = 0, gr_r = 0, gg_r = 0, gb_r = 0;
        uint32_t ru_den = (uint32_t)(n > 0 ? n : 1);
        uint32_t ru_q = 0u, ru_r = 0u, ru_base = 0u, ru_acc = 0u;
        if (g_active) {
            int32_t rv = (int32_t)rv_base;
            rv_base += rv_q; rv_acc += rv_r;
            if (rv_acc >= rv_den) { rv_base++; rv_acc -= rv_den; }
            int32_t irv = 32 - rv;
            gr_l = g0r * irv + g3r * rv;
            gg_l = g0g * irv + g3g * rv;
            gb_l = g0b * irv + g3b * rv;
            gr_r = g1r * irv + g2r * rv;
            gg_r = g1g * irv + g2g * rv;
            gb_r = g1b * irv + g2b * rv;
            vdp1_divmod(32u, ru_den, &ru_q, &ru_r);
        }

        for (int32_t j = 0; j <= n; j++) {
            /* Ymir masks the plotted coordinate to 11 bits (LineStepper::X/Y). */
            int32_t px = ln.x & 0x7FF;
            int32_t py = ln.y & 0x7FF;
            /* Ymir AACoord(): the corner pixel, taken from the position being
             * plotted now -- so it must be read BEFORE stepping on. */
            int32_t apx = (ln.x + ln.aaXInc) & 0x7FF;
            int32_t apy = (ln.y + ln.aaYInc) & 0x7FF;
            int aa_now = aa;
            uint16_t col = flat;
            aa = line_step(&ln);        /* flag belongs to the NEXT pixel */
            int transparent = 0;
            uint32_t tx = 0;
            int32_t ru = 0;
            if (g_active) {
                ru = (int32_t)ru_base;
                ru_base += ru_q; ru_acc += ru_r;
                if (ru_acc >= ru_den) { ru_base++; ru_acc -= ru_den; }
            }

            if (textured) {
                tx = tx_base;
                tx_base += tx_q;
                tx_acc += tx_r;
                if (tx_acc >= tx_den) {
                    tx_base++;
                    tx_acc -= tx_den;
                }
                if (flip & 1u) tx = tw - 1 - tx;
                if (tx >= tw) tx = tw - 1;
                col = texel(c, chr, row_texel + tx, tx,
                            colr, pmod, &transparent);
                if (transparent) continue;
            }
            if (g_active) {
                int32_t iru = 32 - ru;
                int32_t r = (gr_l * iru + gr_r * ru) >> 10;
                int32_t g = (gg_l * iru + gg_r * ru) >> 10;
                int32_t b = (gb_l * iru + gb_r * ru) >> 10;
                int32_t br = (int32_t)( col        & 0x1F) + r - 16;
                int32_t bg = (int32_t)((col >>  5) & 0x1F) + g - 16;
                int32_t bb = (int32_t)((col >> 10) & 0x1F) + b - 16;
                if (br < 0) br = 0; else if (br > 31) br = 31;
                if (bg < 0) bg = 0; else if (bg > 31) bg = 31;
                if (bb < 0) bb = 0; else if (bb > 31) bb = 31;
                col = (uint16_t)((col & 0x8000u) | br | (bg << 5) | (bb << 10));
            }
            if (fast_replace) put_replace(c, px, py, col);
            else              put(c, px, py, col, pmod);
            if (aa_now) {
                if (fast_replace) put_replace(c, apx, apy, col);
                else              put(c, apx, apy, col, pmod);
            }
        }
    }
}


/* ---------------------------------------------------------- frame interp --
 * MEASUREMENT for 30 Hz -> 60 Hz presentation. A title like NiGHTS builds a
 * VDP1 list every OTHER field, so the missing frames could be synthesised by
 * lerping each quad between the list that built frame N and the one that
 * builds frame N+1. Whether that is viable at all comes down to one number:
 * how reliably a command in this frame can be identified as "the same object"
 * as a command in the last one. VDP1 gets SCREEN-SPACE quads -- SGL already
 * did the transform on the SH-2 -- so there is no matrix to interpolate and no
 * object id to key on; the identity has to be inferred.
 *
 * SATURN_INTERP=1 captures both lists and reports the match rate. It changes
 * nothing on screen. */
typedef struct {
    uint32_t srca;                 /* texture address: the strongest key */
    uint32_t addr;                 /* where the command lives in VRAM */
    uint16_t size, pmod;
    uint8_t  cmd;
    int16_t  v[8];                 /* xa,ya,xb,yb,xc,yc,xd,yd */
} icmd;

#ifndef __3DS__
#define ICMD_MAX 4096
static icmd  icap[2][ICMD_MAX];
static int   icap_n[2];
static int   icap_cur;             /* which buffer this frame is filling */
static int   interp_on = -1;

static int icmd_same(const icmd *a, const icmd *b)
{
    return a->srca == b->srca && a->size == b->size &&
           a->cmd == b->cmd && a->pmod == b->pmod;
}

/* Manhattan distance between two quads' corners: the tiebreak that decides
 * WHICH of several identical-looking quads is "the same object". Particles and
 * repeated tiles share texture, size and mode, so the key alone pairs them
 * arbitrarily -- and a wrong pairing renders as an object teleporting across
 * the screen, which is far worse to look at than simply not interpolating. */
static int32_t icmd_dist(const icmd *a, const icmd *b)
{
    int32_t d = 0; int k;
    for (k = 0; k < 8; k++) {
        int32_t e = (int32_t)a->v[k] - (int32_t)b->v[k];
        d += e < 0 ? -e : e;
    }
    return d;
}

/* Find the previous-frame command that best corresponds to `cur`: same key,
 * nearest position, and only if it has not already been claimed. Returns -1
 * when nothing matches -- the caller must then HOLD that quad rather than
 * invent a position for it. */
static int icmd_match(const icmd *cur, const icmd *prv, int pn,
                      const uint8_t *taken, int hint)
{
    int best = -1; int32_t bestd = 0x7FFFFFFF; int j;

    /* The list is usually stable, so the same slot is nearly always right and
     * costs one comparison instead of a scan. */
    if (hint >= 0 && hint < pn && !taken[hint] && icmd_same(cur, &prv[hint]))
        return hint;

    for (j = 0; j < pn; j++) {
        int32_t d;
        if (taken[j] || !icmd_same(cur, &prv[j])) continue;
        d = icmd_dist(cur, &prv[j]);
        if (d < bestd) { bestd = d; best = j; }
    }
    /* A "match" that moved half the screen is not the same object. 96 px is
     * about 8x the mean per-frame motion measured in NiGHTS (8.9 px). */
    if (best >= 0 && bestd > 96 * 8) return -1;
    return best;
}

/* Compare the just-built list against the previous one and report. */
static void icap_report(saturn *s)
{
    const icmd *cur = icap[icap_cur], *prv = icap[icap_cur ^ 1];
    int n = icap_n[icap_cur], pn = icap_n[icap_cur ^ 1];
    static uint8_t taken[ICMD_MAX];
    int inplace = 0, near = 0, miss = 0, i;
    long long motion = 0; int moved = 0;

    if (pn == 0) return;                       /* nothing to compare against */
    memset(taken, 0, (size_t)pn);
    for (i = 0; i < n; i++) {
        int j = icmd_match(&cur[i], prv, pn, taken, i);
        if (j < 0) { miss++; continue; }
        taken[j] = 1;
        if (j == i) inplace++; else near++;
        motion += icmd_dist(&cur[i], &prv[j]);
        moved++;
    }
    printf("[interp] frame %llu: %d cmds (prev %d) | same-slot %d (%.1f%%) "
           "nearest %d | UNMATCHED %d (%.1f%%) | mean |dv| %.1f px\n",
           (unsigned long long)s->frames, n, pn,
           inplace, 100.0 * inplace / (n ? n : 1), near,
           miss, 100.0 * miss / (n ? n : 1),
           moved ? (double)motion / (moved * 8.0) : 0.0);
}


/* Build the midpoint frame between the previous command list and the one just
 * drawn, at t = num/den, into the scratch framebuffer.
 *
 * Rather than re-implement the 200-line command decoder with substituted
 * vertices, this PATCHES the eight vertex words of each matched command in
 * VRAM, re-runs the ordinary walker with the framebuffer redirected, and puts
 * the originals back. The patch is live only for the duration of this call and
 * nothing else runs in between, so no other reader can observe it.
 *
 * A quad with no match in the previous list is left exactly where it is: an
 * object that pops is far less objectionable than one that teleports because
 * the matcher paired it with the wrong instance. */
void vdp1_build_interp(saturn *s, int num, int den)
{
    const icmd *cur = icap[icap_cur], *prv = icap[icap_cur ^ 1];
    int n = icap_n[icap_cur], pn = icap_n[icap_cur ^ 1];
    static uint8_t taken[ICMD_MAX];
    static int16_t saved[ICMD_MAX][8];
    static int     patched[ICMD_MAX];
    int i, np = 0;

    s->vdp1_interp_ready = 0;
    if (!interp_on || n == 0 || pn == 0) return;

    memset(taken, 0, (size_t)pn);
    for (i = 0; i < n; i++) {
        int j = icmd_match(&cur[i], prv, pn, taken, i);
        int k;
        patched[i] = 0;
        if (j < 0) continue;                    /* unmatched: hold in place */
        taken[j] = 1;
        for (k = 0; k < 8; k++) {
            int32_t a = prv[j].v[k], b = cur[i].v[k];
            int32_t mid = a + ((b - a) * num) / den;
            saved[i][k] = (int16_t)vram16(s, cur[i].addr + CMDXA + (uint32_t)k * 2u);
            vram_w16(s, cur[i].addr + CMDXA + (uint32_t)k * 2u, (uint16_t)mid);
        }
        patched[i] = 1;
        np++;
    }
    if (np == 0) return;                        /* nothing moved: no midpoint */

    memset(s->vdp1_interp_fb, 0, VDP1_FB_SZ);
    memset(s->vdp1_interp_mesh, 0, VDP1_FB_SZ);
    s->vdp1_fb_override   = s->vdp1_interp_fb;
    s->vdp1_mesh_override = s->vdp1_interp_mesh;
    s->vdp1_interp_pass   = 1;
    vdp1_execute(s);
    s->vdp1_interp_pass   = 0;
    s->vdp1_fb_override   = NULL;
    s->vdp1_mesh_override = NULL;

    for (i = 0; i < n; i++) {
        int k;
        if (!patched[i]) continue;
        for (k = 0; k < 8; k++)
            vram_w16(s, cur[i].addr + CMDXA + (uint32_t)k * 2u,
                     (uint16_t)saved[i][k]);
    }
    s->vdp1_interp_ready = 1;
}
#else
void vdp1_build_interp(saturn *s, int num, int den)
{
    (void)num; (void)den;
    if (s) s->vdp1_interp_ready = 0;
}
#endif

/* Execute the command list. Called when the game writes PTMR. */
void vdp1_execute(saturn *s)
{
    vctx c;
    int async = async_v1.active && async_v1.s == s;
    uint32_t addr = async ? async_v1.addr : 0;
    int guard = 0;
    uint32_t ret_addr = async ? async_v1.ret_addr : 0xFFFFFFFFu;

    /* SATURN_VDP1DUMP=frame: print every command of the list executed on
     * that frame (and the next one), with resolved fields. */
    int dumping = 0;
    {
        static long long dump_at = -2;
        if (dump_at == -2) {
            const char *e = getenv("SATURN_VDP1DUMP");
            dump_at = e ? atoll(e) : -1;
        }
        dumping = dump_at >= 0 && (long long)s->frames >= dump_at &&
                  (long long)s->frames <= dump_at + 1;
    }

#ifndef __3DS__
    if (interp_on < 0) interp_on = getenv("SATURN_INTERP") != NULL;
    if (interp_on && !s->vdp1_interp_pass) { icap_cur ^= 1; icap_n[icap_cur] = 0; }
#endif

    if (async) {
        c = async_v1.c;
        guard = async_v1.guard;
    } else {
        vctx_init(&c, s);
    }

    for (; guard < 8192; guard++) {
        uint16_t ctrl = vram16(s, addr + CMDCTRL);
        uint16_t pmod, colr, size, link;
        uint32_t srca, grda;
        uint32_t px_before = c.pixels;
        c.cur_addr = addr; c.cur_ctrl = ctrl;
        c.draw_flags = draw_flags(s);
        int32_t xa, ya, xb, yb, xc_, yc_, xd, yd;
        unsigned cmd, jump;
        int skip;

        /* COPR reports the command the VDP1 is working on right now. Ymir
         * latches it before the end-bit test (vdp.cpp VDP1ProcessCommand), so
         * a list that ends immediately still leaves COPR on the END command
         * rather than on the one before it. */
        s->vdp1_copr = addr;

        if (ctrl & 0x8000) {                      /* END */
            /* EDSR.CEF -- "end bit fetched". Ymir sets it in VDP1EndFrame and
             * clears it in VDP1BeginFrame; a runaway list that never reaches
             * an END leaves it clear, exactly as the hardware does. */
            s->vdp1_cef = 1;
            if (async) async_v1.active = 0;
            break;
        }
        /* Bit 0x4000 is SKIP: the command is present but must not be drawn.
         * We were rasterising these unconditionally. Yabause gates the whole
         * dispatch on !(command & 0x4000). */
        skip = (ctrl & 0x4000) != 0;

        cmd  = ctrl & 0x000F;
        jump = (ctrl >> 12) & 7u;
        pmod = vram16(s, addr + CMDPMOD);
        colr = vram16(s, addr + CMDCOLR);
        srca = (uint32_t)vram16(s, addr + CMDSRCA) * 8u;
        size = vram16(s, addr + CMDSIZE);
        grda = vram16(s, addr + CMDGRDA);
        link = vram16(s, addr + CMDLINK);
        /* Latch the diagnostic fields only once the command words are loaded --
         * assigning them above the reads left SATURN_V1PIX naming garbage. */
        c.cur_pmod = pmod; c.cur_colr = colr; c.cur_srca = srca;

        xa = coord(vram16(s, addr + CMDXA)); ya = coord(vram16(s, addr + CMDYA));
        xb = coord(vram16(s, addr + CMDXB)); yb = coord(vram16(s, addr + CMDYB));
        xc_= coord(vram16(s, addr + CMDXC)); yc_= coord(vram16(s, addr + CMDYC));
        xd = coord(vram16(s, addr + CMDXD)); yd = coord(vram16(s, addr + CMDYD));

        if (dumping)
            printf("[v1 f%llu %04X] ctrl=%04X pmod=%04X colr=%04X srca=%05X "
                   "size=%04X grda=%05X A(%d,%d) B(%d,%d) C(%d,%d) D(%d,%d) loc(%d,%d)%s\n",
                   (unsigned long long)s->frames, addr, ctrl, pmod, colr,
                   srca, size, grda, xa, ya, xb, yb, xc_, yc_, xd, yd,
                   c.local_x, c.local_y, skip ? " SKIP" : "");
        if (dumping && grda)
            printf("[v1g %04X] G %04X %04X %04X %04X%s", addr,
                   vram16(s, grda * 8u), vram16(s, grda * 8u + 2),
                   vram16(s, grda * 8u + 4), vram16(s, grda * 8u + 6),
                   "\n");

        {
            uint32_t tw = (uint32_t)((size >> 8) & 0x3F) * 8u;
            uint32_t th = (uint32_t)(size & 0xFF);
            int32_t lx = c.local_x, ly = c.local_y;

            if (skip) { /* fall through to the link step */ }
            else switch (cmd) {
            case 0x0: { /* normal sprite: A is the top-left corner */
                int32_t x0 = lx + xa, y0 = ly + ya;
                int32_t x1 = x0 + (int32_t)tw - 1, y1 = y0 + (int32_t)th - 1;
                if (tw && th)
                    quad(&c, x0, y0, x1, y0, x1, y1, x0, y1,
                         srca, tw, th, colr, pmod, grda, 0, 1,
                         (ctrl >> 4) & 3u);
                break;
            }
            case 0x1: { /* scaled sprite. CMDCTRL bits 8-11 pick a zoom point:
                         * 0 = A and C are opposite corners; otherwise A pins
                         * the edge/centre the code names and B is the display
                         * size (Ymir VDP1Cmd_DrawScaledSprite). Reading C
                         * unconditionally collapsed every anchored sprite to
                         * its anchor -- the CD player icons in a heap. */
                uint32_t zph = (ctrl >> 8) & 3u, zpv = (ctrl >> 10) & 3u;
                int32_t qxa = xa, qya = ya, qxb = xa, qyb = ya;
                int32_t qxc = xa, qyc = ya, qxd = xa, qyd = ya;
                if      (zph == 0) { qxb = xc_; qxc = xc_; }
                else if (zph == 1) { qxb += xb; qxc += xb; }
                else if (zph == 2) { qxa -= xb >> 1; qxb += (xb + 1) >> 1;
                                     qxc += (xb + 1) >> 1; qxd -= xb >> 1; }
                else               { qxa -= xb; qxd -= xb; }
                if      (zpv == 0) { qyc = yc_; qyd = yc_; }
                else if (zpv == 1) { qyc += yb; qyd += yb; }
                else if (zpv == 2) { qya -= yb >> 1; qyb -= yb >> 1;
                                     qyc += (yb + 1) >> 1; qyd += (yb + 1) >> 1; }
                else               { qya -= yb; qyb -= yb; }
                if (tw && th)
                    quad(&c, lx + qxa, ly + qya, lx + qxb, ly + qyb,
                         lx + qxc, ly + qyc, lx + qxd, ly + qyd,
                         srca, tw, th, colr, pmod, grda, 0, 1,
                         (ctrl >> 4) & 3u);
                break;
            }
            case 0x2:
            case 0x3:   /* distorted sprite: four free corners */
                if (tw && th)
                    quad(&c, lx + xa, ly + ya, lx + xb, ly + yb,
                         lx + xc_, ly + yc_, lx + xd, ly + yd,
                         srca, tw, th, colr, pmod, grda, 0, 1,
                         (ctrl >> 4) & 3u);
                break;

            case 0x4:   /* polygon: flat-filled quad */
                /* SATURN_V1NOPOLY=1 -- drop every polygon, to answer whether
                 * the polygons are what differs from the reference. */
                { static int nop=-1;
                  if (nop<0) nop = getenv("SATURN_V1NOPOLY") != NULL;
                  if (nop) break; }
                quad(&c, lx + xa, ly + ya, lx + xb, ly + yb,
                     lx + xc_, ly + yc_, lx + xd, ly + yd,
                     0, 0, 0, colr, pmod, grda,
                     colr, 0, 0);   /* CMDCOLR verbatim: the sprite layer decides
                                  * transparency, not the rasteriser. The BIOS
                                  * player erases with 0x0000 polygons. */
                break;

            case 0x5:
            case 0x7:   /* polyline: four edges */
            case 0x6: { /* line: A->B only */
                int32_t px[4] = { lx + xa, lx + xb, lx + xc_, lx + xd };
                int32_t py[4] = { ly + ya, ly + yb, ly + yc_, ly + yd };
                int edges = (cmd == 0x6) ? 1 : 4;
                for (int e = 0; e < edges; e++) {
                    int32_t x0 = px[e], y0 = py[e];
                    int32_t x1 = px[(e + 1) & 3], y1 = py[(e + 1) & 3];
                    int32_t dx = abs(x1 - x0), dy = abs(y1 - y0);
                    int32_t n = dx > dy ? dx : dy;
                    if (n <= 0) n = 1;
                    if (n > 4096) n = 4096;
                    {
                        saturn_vk_vdp1_op op;
                        memset(&op, 0, sizeof op);
                        op.kind = SATURN_VK_VDP1_LINE;
                        op.target = (uint32_t)s->fb_draw;
                        op.xy[0] = x0; op.xy[1] = y0;
                        op.xy[2] = x1; op.xy[3] = y1;
                        op.colr = colr; op.pmod = pmod;
                        op.flip = c.draw_flags;
                        op.sys_x1 = c.sys_x1; op.sys_y1 = c.sys_y1;
                        op.usr_x0 = c.usr_x0; op.usr_y0 = c.usr_y0;
                        op.usr_x1 = c.usr_x1; op.usr_y1 = c.usr_y1;
                        if (gpu_emit(&c, &op)) {
                            c.pixels += (uint32_t)n + 1u;
                            continue;
                        }
                    }
                    for (int32_t t = 0; t <= n; t++)
                        put(&c, x0 + (x1 - x0) * t / n, y0 + (y1 - y0) * t / n,
                            colr, pmod);
                }
                break;
            }

            case 0xB:   /* user clipping (alternate encoding) */
            case 0x8:   /* user clipping -- per list, NOT persistent */
                c.usr_x0 = xa;
                c.usr_y0 = ya;
                c.usr_x1 = xc_;
                c.usr_y1 = yc_;
                /* User and system clipping are separate VDP1 commands.  The
                 * missing break here also replaced the system clip with the
                 * user rectangle, so later foreground commands could be
                 * clipped even after their user-clipping test passed. */
                break;

            case 0x9:   /* system clipping -- per list, NOT persistent */
                c.sys_x1 = xc_ ? xc_ : FB_W - 1;
                c.sys_y1 = yc_ ? yc_ : FB_H - 1;

                break;
            case 0xA:   /* local coordinates -- persists across command lists */
                c.local_x = s->vdp1_local_x = xa;
                c.local_y = s->vdp1_local_y = ya;
                break;
            default:
                break;
            }
        }

#ifndef __3DS__
        if (interp_on && !s->vdp1_interp_pass && !skip &&
            icap_n[icap_cur] < ICMD_MAX && cmd <= 7u) {
            icmd *e = &icap[icap_cur][icap_n[icap_cur]++];
            e->srca = srca; e->size = size; e->pmod = pmod; e->addr = addr;
            e->cmd  = (uint8_t)cmd;
            e->v[0] = (int16_t)xa;  e->v[1] = (int16_t)ya;
            e->v[2] = (int16_t)xb;  e->v[3] = (int16_t)yb;
            e->v[4] = (int16_t)xc_; e->v[5] = (int16_t)yc_;
            e->v[6] = (int16_t)xd;  e->v[7] = (int16_t)yd;
        }
#endif

        c.commands++;
        c.typecnt[cmd]++;
        c.typepix[cmd] += c.pixels - px_before;
        if (skip) c.skipcnt++;

        /* Jump mode, per the VDP1 manual and Yabause's Vdp1DrawCommands:
         *   0 NEXT   -> following table
         *   1 ASSIGN -> CMDLINK
         *   2 CALL   -> CMDLINK, remembering where to come back to
         *   3 RETURN -> back to the saved address, else fall through
         * We previously treated CALL as a plain jump and RETURN as end-of-list,
         * which truncates any list a game builds with subroutines. */
        switch (jump & 3u) {
        case 0: addr += 0x20; break;
        case 1: addr = (uint32_t)link * 8u; break;
        case 2:
            if (ret_addr == 0xFFFFFFFFu) ret_addr = addr + 0x20;
            addr = (uint32_t)link * 8u;
            break;
        default:
            if (ret_addr != 0xFFFFFFFFu) { addr = ret_addr; ret_addr = 0xFFFFFFFFu; }
            else                          addr += 0x20;
            break;
        }

        addr &= (VDP1_VRAM_SZ - 1);

        if (async) {
            uint32_t command_pixels = c.pixels - px_before;
            async_v1.c = c;
            async_v1.addr = addr;
            async_v1.ret_addr = ret_addr;
            async_v1.guard = guard + 1;
            /* Ymir charges a 16-cycle fetch plus raster work, with VDP1
             * running at four internal cycles per SH-2 cycle.  Keep at least
             * one scheduler slice between commands so CPU VRAM edits can
             * interleave with the list walk. */
            async_v1.wait = 16u + ((uint64_t)command_pixels >> 2);
            if (async_v1.wait < 128u) async_v1.wait = 128u;
            return;
        }
    }

    if (guard >= 8192) {
        if (getenv("SATURN_VDP1WARN"))
            printf("[vdp1] command walk hit the 8192 guard at %05X -- no END bit, runaway list\n", addr);
        /* This is an artificial host-side safety limit, not VDP1 draw end.
         * The old fallthrough below raised Sprite Draw End every scheduler
         * slice while async_v1.guard remained 8192. A game with an unfinished
         * table therefore received hundreds of thousands of fake interrupts
         * and we re-accounted the same runaway list forever. Hardware keeps
         * CEF clear and never signals draw end until it actually fetches END. */
        if (async) async_v1.active = 0;
        s->vdp1_commands += c.commands;
        s->vdp1_pixels   += c.pixels;
        s->vdp1_lists++;
        return;
    }
    s->vdp1_commands += c.commands;
    s->vdp1_pixels   += c.pixels;
    s->vdp1_lists++;
#ifndef __3DS__
    if (interp_on && !s->vdp1_interp_pass) {
        icap_report(s);
        /* Build the midpoint between the list just drawn and the one before
         * it. Guarded by vdp1_interp_pass, which the nested call sets, so this
         * cannot recurse. */
        vdp1_build_interp(s, 1, 2);
    }

    /* SATURN_V1FB=frame: write both VDP1 framebuffers out as PNG on that
     * frame. This is the one thing the command dump and the pixel histogram
     * cannot tell apart -- "the rasteriser never drew it" versus "it was
     * drawn and the VDP2 sprite layer then discarded it". */
    {
        static long long fb_at = -2;
        if (fb_at == -2) {
            const char *e = getenv("SATURN_V1FB");
            fb_at = e ? atoll(e) : -1;
        }
        if (fb_at >= 0 && (long long)s->frames == fb_at) {
            static uint32_t img[FB_W * FB_H];
            const char *base = getenv("SATURN_V1FB_OUT");
            int b;
            for (b = 0; b < 2; b++) {
                const uint8_t *f = s->vdp1_fb[b];
                char path[256];
                unsigned nz = 0;
                int i;
                for (i = 0; i < FB_W * FB_H; i++) {
                    uint16_t px = (uint16_t)((f[i * 2] << 8) | f[i * 2 + 1]);
                    uint32_t r = px & 0x1F, g = (px >> 5) & 0x1F, bl = (px >> 10) & 0x1F;
                    if (px) nz++;
                    img[i] = 0xFF000000u | (((r << 3) | (r >> 2)) << 16)
                                         | (((g << 3) | (g >> 2)) << 8)
                                         |  ((bl << 3) | (bl >> 2));
                }
                snprintf(path, sizeof path, "%s.fb%d.png",
                         base ? base : "v1fb", b);
                png_write(path, img, FB_W, FB_H);
                printf("[v1fb] fb%d %s nonzero=%u -> %s\n", b,
                       b == s->fb_draw ? "draw" : "disp", nz, path);
            }
            fflush(stdout);
        }
    }
#endif

    /* SATURN_V1HIST=N: once every N command lists, print how many commands of
     * each type the list contained and how many pixels they produced. One long
     * run then answers "does this game ever issue polygons?" without a second
     * pass. */
    {
        static long long hist_every = -2;
        static unsigned long long nlist = 0;
        if (hist_every == -2) {
            const char *e = getenv("SATURN_V1HIST");
            hist_every = e ? atoll(e) : -1;
            if (hist_every == 0) hist_every = 1;
        }
        if (hist_every > 0 && (nlist % (unsigned long long)hist_every) == 0) {
            printf("[v1h f%llu cy%llu] cmds=%u skip=%u px=%u  sprN=%u sprS=%u sprD=%u "
                   "poly=%u plines=%u line=%u uclip=%u sclip=%u loc=%u  sys=(%d,%d) usr=(%d,%d %d,%d)\n",
                   (unsigned long long)s->frames,
                   (unsigned long long)s->master.cycles,
                   c.commands, c.skipcnt, c.pixels,
                   c.typecnt[0], c.typecnt[1], c.typecnt[2] + c.typecnt[3],
                   c.typecnt[4], c.typecnt[5] + c.typecnt[7], c.typecnt[6],
                   c.typecnt[8] + c.typecnt[0xB], c.typecnt[9], c.typecnt[0xA],
                   c.sys_x1, c.sys_y1, c.usr_x0, c.usr_y0, c.usr_x1, c.usr_y1);
            printf("[v1p f%llu] pixels by type: sprN=%u sprS=%u sprD=%u poly=%u pline=%u line=%u\n",
                   (unsigned long long)s->frames,
                   c.typepix[0], c.typepix[1], c.typepix[2] + c.typepix[3],
                   c.typepix[4], c.typepix[5] + c.typepix[7], c.typepix[6]);
            fflush(stdout);
        }
        nlist++;
    }

    /* Sprite draw end, the interrupt games use for frame pacing. EDSR.CEF is
     * set by the END command in the walk above, not unconditionally here. */
    scu_raise(s, 13);
    /* Sprite Draw End is also SCU DMA trigger factor 6. */
    scu_dma_trigger(s, 6);
}

/* Ymir vdp.cpp VDP1BeginFrame: reset the command pointer and the end-bit
 * status, then walk the list. Reached from a PTMR=1 write and from a
 * framebuffer swap when PTMR=2. */
void vdp1_begin_frame(saturn *s)
{
#ifdef __3DS__
    if (g_vdp1_3ds_async_busy) vdp1_3ds_async_wait(s);
#endif
    /* SATURN_FBLOG: when the list is DRAWN, on the same clock as [fbdec] and
     * [fbswap]. Erase, draw and swap only produce a picture in that order --
     * an erase that lands after the draw wipes the frame before it is ever
     * presented, which looks exactly like "the sprite layer is empty". */
    { static int lg = -1; static unsigned long long n;
      if (lg < 0) lg = getenv("SATURN_FBLOG") ? 1 : 0;
      if (lg && ++n <= 100000u)
          printf("[fbdraw] into fb%d clk=%llu%s", s->fb_draw,
                 (unsigned long long)s->clk, "\n"); }
    s->vdp1_copr = 0;
    s->vdp1_cef  = 0;
    async_v1.s = s;
    vctx_init(&async_v1.c, s);
    async_v1.addr = 0;
    async_v1.ret_addr = 0xFFFFFFFFu;
    async_v1.guard = 0;
    async_v1.wait = 0;
    async_v1.active = 1;
}

void vdp1_tick(saturn *s, uint32_t cycles)
{
    if (!async_v1.active || async_v1.s != s) return;
    if (async_v1.wait > cycles) {
        async_v1.wait -= cycles;
        return;
    }
    async_v1.wait = 0;
    vdp1_execute(s);              /* resumes exactly one command */
}

/* VDP::Reset(false): reset VDP1 registers and internal drawing state without
 * clearing VRAM or either framebuffer. */
void vdp1_soft_reset(saturn *s)
{
#ifdef __3DS__
    if (g_vdp1_3ds_async_busy) vdp1_3ds_async_wait(s);
#endif
    memset(s->vdp1_reg, 0, sizeof s->vdp1_reg);
    s->vdp1_copr = s->vdp1_lopr = 0;
    s->vdp1_cef = s->vdp1_bef = 0;
    s->vdp1_fbparams = 0;
    s->vdp1_ew_val = 0;
    s->vdp1_ew_x1 = s->vdp1_ew_y1 = 0;
    s->vdp1_ew_x3 = s->vdp1_ew_y3 = 0;
    s->vdp1_local_x = s->vdp1_local_y = 0;
    s->vdp1_usr_x0 = s->vdp1_usr_y0 = 0;
    s->vdp1_usr_x1 = s->vdp1_usr_y1 = -1;
    s->vdp1_sys_x1 = 512;
    s->vdp1_sys_y1 = 256;
    s->vdp1_clip_set = 0;
    s->vdp1_erase_pending = 0;
    s->vdp1_vblank_erase = 0;
    s->vdp1_show_interp = 0;
    s->vdp1_interp_ready = 0;
    if (async_v1.s == s) async_v1.active = 0;
    if (gpu_v1.s == s && gpu_v1.sink.reset)
        gpu_v1.sink.reset(gpu_v1.sink.userdata);
    vdp1_bump_disp_epoch();
}

/* Ymir vdp.cpp VDP1SwapFramebuffer. LOPR/BEF are the previous frame's COPR/CEF
 * latched here; the erase parameters are latched at the same instant, so an
 * EWDR write mid-frame only takes effect from the next swap. */
void vdp1_swap(saturn *s)
{
#ifdef __3DS__
    if (g_vdp1_3ds_async_busy) vdp1_3ds_async_wait(s);
#endif
    s->vdp1_lopr = s->vdp1_copr;
    s->vdp1_bef  = s->vdp1_cef;
    s->vdp1_cef  = 0;

    s->vdp1_ew_val = s->vdp1_reg[3];
    s->vdp1_ew_y1  = (uint16_t)( s->vdp1_reg[4]        & 0x1FFu);
    s->vdp1_ew_x1  = (uint16_t)(((s->vdp1_reg[4] >> 9) & 0x3Fu) << 3);
    s->vdp1_ew_y3  = (uint16_t)( s->vdp1_reg[5]        & 0x1FFu);
    s->vdp1_ew_x3  = (uint16_t)(((s->vdp1_reg[5] >> 9) & 0x7Fu) << 3);

    s->fb_draw ^= 1;
    vdp1_bump_disp_epoch();
    /* SATURN_FBLOG: swaps against draws. A game that renders at 30fps draws a
     * list every OTHER field, so swapping every field displays an erased
     * buffer half the time -- which is exactly what manual swap mode exists to
     * prevent. Counting both is the only way to tell an over-swap from a
     * missing draw. */
    { static int lg = -1; static unsigned long long n;
      if (lg < 0) lg = getenv("SATURN_FBLOG") ? 1 : 0;
      if (lg && ++n <= 100000u)
          printf("[fbswap] #%llu -> draw=%d clk=%llu\n",
                 (unsigned long long)n, s->fb_draw,
                 (unsigned long long)s->clk); }

    /* PTM bit 1 ("draw on framebuffer swap") is kicked by the caller rather
     * than here. Ymir erases late in the display period, after VDP2 has
     * consumed the frame; we erase at the swap instead, because the
     * compositor runs a whole frame at a time -- so the erase has to land
     * between the flip and the draw, or it wipes the list it just drew. */
}

static void vdp1_erase_buf(uint8_t *fb, uint8_t *mesh, uint16_t ew,
                           uint32_t x1, uint32_t y1, uint32_t x3, uint32_t y3)
{
    if (x3 <= x1 || y3 < y1) {
        memset(fb, 0, VDP1_FB_SZ);
#ifndef __3DS__
        if (mesh) memset(mesh, 0, VDP1_FB_SZ);
#else
        (void)mesh;
#endif
        return;
    }
    if (x3 > FB_W) x3 = FB_W;
    if (y3 > FB_H - 1) y3 = FB_H - 1;

    uint32_t span_bytes = (x3 - x1) * 2u;
    for (uint32_t y = y1; y <= y3; y++) {
        uint32_t off = (y * FB_W + x1) * 2u;
        if (ew == 0) {
            memset(fb + off, 0, span_bytes);
        } else {
            uint8_t hi = (uint8_t)(ew >> 8), lo = (uint8_t)ew;
            uint8_t *p = fb + off;
            for (uint32_t x = x1; x < x3; x++, p += 2) { p[0] = hi; p[1] = lo; }
        }
#ifndef __3DS__
        if (mesh) memset(mesh + off, 0, span_bytes);
#endif
    }
}

/* Ymir vdp_renderer_sw.cpp VDP1DoEraseFramebuffer: fill the erase window with
 * the latched EWDR value, rather than the whole buffer with zero. */
void vdp1_erase(saturn *s)
{
#ifdef __3DS__
    if (g_vdp1_3ds_async_busy) vdp1_3ds_async_wait(s);
#endif
    uint32_t x1 = s->vdp1_ew_x1, x3 = s->vdp1_ew_x3;
    uint32_t y1 = s->vdp1_ew_y1, y3 = s->vdp1_ew_y3;
#ifdef __3DS__
    /* Zero-copy detach when erasing the full visible screen; copy-on-write only
     * for partial sub-rect erases so pixels outside the window stay intact. */
    if ((x3 <= x1 || y3 < y1) || (x1 == 0u && y1 == 0u && x3 >= 320u && y3 >= 223u))
        vdp1_3ds_detach_for_erase(s->fb_draw ^ 1);
    else
        vdp1_3ds_ensure_writable(s->fb_draw ^ 1);
#endif
    uint8_t *fb = VDP1_FB_PTR(s, s->fb_draw ^ 1);
    vdp1_bump_disp_epoch();

    { static int lg = -1; static unsigned long long n;
      if (lg < 0) lg = getenv("SATURN_FBLOG") ? 1 : 0;
      if (lg && ++n <= 100000u)
          printf("[fberase] #%llu fb%d val=%04X window=%u,%u-%u,%u clk=%llu\n",
                 n, s->fb_draw ^ 1, s->vdp1_ew_val, x1, y1, x3, y3,
                 (unsigned long long)s->clk); }

#ifndef __3DS__
    if (vdp1_gpu_is_bound(s)) {
        saturn_vk_vdp1_op op;
        memset(&op, 0, sizeof op);
        op.kind = SATURN_VK_VDP1_ERASE;
        op.target = (uint32_t)(s->fb_draw ^ 1);
        op.flat = s->vdp1_ew_val;
        if (x3 <= x1 || y3 < y1) {
            op.xy[0] = 0; op.xy[1] = 0;
            op.xy[2] = FB_W; op.xy[3] = FB_H - 1;
        } else {
            if (x3 > FB_W) x3 = FB_W;
            if (y3 > FB_H - 1) y3 = FB_H - 1;
            op.xy[0] = (int32_t)x1; op.xy[1] = (int32_t)y1;
            op.xy[2] = (int32_t)x3; op.xy[3] = (int32_t)y3;
        }
        if (gpu_v1.sink.enqueue(gpu_v1.sink.userdata, &op)) return;
    }
#endif

    vdp1_erase_buf(fb, s->vdp1_meshfb[s->fb_draw ^ 1], s->vdp1_ew_val, x1, y1, x3, y3);
}

#ifdef __3DS__
void vdp1_3ds_set_async_worker(void *ctx, vdp1_3ds_cb_fn kick, vdp1_3ds_cb_fn wait,
                               uint8_t *vram_snap_512k)
{
    g_vdp1_3ds_ctx       = ctx;
    g_vdp1_3ds_kick      = kick;
    g_vdp1_3ds_wait      = wait;
    g_vdp1_vram_snap_3ds = vram_snap_512k;
    g_vdp1_3ds_async_done = 0;
    g_vdp1_3ds_async_busy = 0;
    vdp1_mark_vram_dirty_all();
}

void vdp1_3ds_async_set_enabled(int en)
{
    g_vdp1_3ds_async_en = (en && g_vdp1_3ds_kick && g_vdp1_3ds_wait && g_vdp1_vram_snap_3ds) ? 1 : 0;
    if (g_vdp1_3ds_async_en) vdp1_mark_vram_dirty_all();
}

int vdp1_3ds_try_kick_field_change(saturn *s, int do_erase, int do_swap, int do_draw)
{
    if (!g_vdp1_3ds_async_en || (!do_erase && !do_draw))
        return 0;
    if (g_vdp1_3ds_async_busy)
        vdp1_3ds_async_wait(s);
    if (async_v1.active && async_v1.s == s)
        async_v1.active = 0;

    memset(&g_vdp1_job, 0, sizeof(g_vdp1_job));
    g_vdp1_job.do_erase = do_erase;
    if (do_erase) {
        g_vdp1_job.ew_val = s->vdp1_ew_val;
        g_vdp1_job.ew_x1  = s->vdp1_ew_x1;
        g_vdp1_job.ew_y1  = s->vdp1_ew_y1;
        g_vdp1_job.ew_x3  = s->vdp1_ew_x3;
        g_vdp1_job.ew_y3  = s->vdp1_ew_y3;
        if ((g_vdp1_job.ew_x3 <= g_vdp1_job.ew_x1 || g_vdp1_job.ew_y3 < g_vdp1_job.ew_y1) ||
            (g_vdp1_job.ew_x1 == 0u && g_vdp1_job.ew_y1 == 0u &&
             g_vdp1_job.ew_x3 >= 320u && g_vdp1_job.ew_y3 >= 223u))
            vdp1_3ds_detach_for_erase(s->fb_draw ^ 1);
        else
            vdp1_3ds_ensure_writable(s->fb_draw ^ 1);
        g_vdp1_job.erase_fb = VDP1_FB_PTR(s, s->fb_draw ^ 1);
        vdp1_bump_disp_epoch();
    }

    if (do_swap)
        vdp1_swap(s);

    g_vdp1_job.do_draw = do_draw;
    if (do_draw) {
        vdp1_3ds_ensure_writable(s->fb_draw & 1);
        g_vdp1_job.draw_fb    = VDP1_FB_PTR(s, s->fb_draw & 1);
        g_vdp1_job.local_x    = s->vdp1_local_x;
        g_vdp1_job.local_y    = s->vdp1_local_y;
        g_vdp1_job.draw_flags = draw_flags(s);

        /* Copy only dirty 4 KB VDP1 VRAM pages (typically 1 page = 4 KB!) into
         * snap->vdp1_vram so Core 2 can immediately update s->vdp1_vram without
         * ever waiting on Core 3! */
        uint64_t d0 = g_vdp1_vram_dirty_4k[0];
        uint64_t d1 = g_vdp1_vram_dirty_4k[1];
        g_vdp1_vram_dirty_4k[0] = 0ULL;
        g_vdp1_vram_dirty_4k[1] = 0ULL;
        if (d0 == ~0ULL && d1 == ~0ULL) {
            memcpy(g_vdp1_vram_snap_3ds, s->vdp1_vram, VDP1_VRAM_SZ);
        } else {
            while (d0) {
                unsigned pg = (unsigned)__builtin_ctzll(d0);
                d0 &= d0 - 1ULL;
                size_t off = (size_t)pg << 12;
                memcpy(g_vdp1_vram_snap_3ds + off, s->vdp1_vram + off, 4096u);
            }
            while (d1) {
                unsigned pg = 64u + (unsigned)__builtin_ctzll(d1);
                d1 &= d1 - 1ULL;
                size_t off = (size_t)pg << 12;
                memcpy(g_vdp1_vram_snap_3ds + off, s->vdp1_vram + off, 4096u);
            }
        }
        s->vdp1_copr = 0;
        s->vdp1_cef  = 0;
    }

    g_vdp1_3ds_async_done = 0;
    g_vdp1_3ds_async_busy = 1;
    __sync_synchronize();
    g_vdp1_3ds_kick(g_vdp1_3ds_ctx);
    return 1;
}

void vdp1_3ds_async_run_job(void)
{
    vdp1_3ds_job *j = &g_vdp1_job;
    if (j->do_erase) {
        vdp1_erase_buf(j->erase_fb, NULL, j->ew_val, j->ew_x1, j->ew_y1, j->ew_x3, j->ew_y3);
    }
    if (j->do_draw) {
        vctx c;
        memset(&c, 0, sizeof(c));
        c.s          = NULL;
        c.vram       = g_vdp1_vram_snap_3ds;
        c.fb         = j->draw_fb;
        c.meshfb     = NULL;
        c.sys_x1     = FB_W - 1;
        c.sys_y1     = FB_H - 1;
        c.local_x    = j->local_x;
        c.local_y    = j->local_y;
        c.usr_x1     = FB_W - 1;
        c.usr_y1     = FB_H - 1;
        c.draw_flags = j->draw_flags;

        const uint8_t *vram = c.vram;
        uint32_t addr = 0u, ret_addr = 0xFFFFFFFFu;
        int guard = 0, hit_end = 0;
        for (; guard < 8192; guard++) {
            uint16_t ctrl = vram16_p(vram, addr + CMDCTRL);
            j->res_copr = addr;
            if (ctrl & 0x8000u) {
                j->res_cef = 1u;
                hit_end = 1;
                break;
            }
            int skip = (ctrl & 0x4000u) != 0;
            unsigned cmd  = ctrl & 0x000Fu;
            unsigned jump = (ctrl >> 12) & 7u;
            uint16_t pmod = vram16_p(vram, addr + CMDPMOD);
            uint16_t colr = vram16_p(vram, addr + CMDCOLR);
            uint32_t srca = (uint32_t)vram16_p(vram, addr + CMDSRCA) * 8u;
            uint16_t size = vram16_p(vram, addr + CMDSIZE);
            uint32_t grda = vram16_p(vram, addr + CMDGRDA);
            uint16_t link = vram16_p(vram, addr + CMDLINK);
            int32_t xa = coord(vram16_p(vram, addr + CMDXA)), ya = coord(vram16_p(vram, addr + CMDYA));
            int32_t xb = coord(vram16_p(vram, addr + CMDXB)), yb = coord(vram16_p(vram, addr + CMDYB));
            int32_t xc_= coord(vram16_p(vram, addr + CMDXC)), yc_= coord(vram16_p(vram, addr + CMDYC));
            int32_t xd = coord(vram16_p(vram, addr + CMDXD)), yd = coord(vram16_p(vram, addr + CMDYD));
            uint32_t tw = (uint32_t)((size >> 8) & 0x3Fu) * 8u;
            uint32_t th = (uint32_t)(size & 0xFFu);
            int32_t lx = c.local_x, ly = c.local_y;

            if (!skip) {
                switch (cmd) {
                case 0x0: {
                    int32_t x0 = lx + xa, y0 = ly + ya;
                    int32_t x1 = x0 + (int32_t)tw - 1, y1 = y0 + (int32_t)th - 1;
                    if (tw && th)
                        quad(&c, x0, y0, x1, y0, x1, y1, x0, y1,
                             srca, tw, th, colr, pmod, grda, 0, 1, (ctrl >> 4) & 3u);
                    break;
                }
                case 0x1: {
                    uint32_t zph = (ctrl >> 8) & 3u, zpv = (ctrl >> 10) & 3u;
                    int32_t qxa = xa, qya = ya, qxb = xa, qyb = ya;
                    int32_t qxc = xa, qyc = ya, qxd = xa, qyd = ya;
                    if      (zph == 0) { qxb = xc_; qxc = xc_; }
                    else if (zph == 1) { qxb += xb; qxc += xb; }
                    else if (zph == 2) { qxa -= xb >> 1; qxb += (xb + 1) >> 1;
                                         qxc += (xb + 1) >> 1; qxd -= xb >> 1; }
                    else               { qxa -= xb; qxd -= xb; }
                    if      (zpv == 0) { qyc = yc_; qyd = yc_; }
                    else if (zpv == 1) { qyc += yb; qyd += yb; }
                    else if (zpv == 2) { qya -= yb >> 1; qyb -= yb >> 1;
                                         qyc += (yb + 1) >> 1; qyd += (yb + 1) >> 1; }
                    else               { qya -= yb; qyb -= yb; }
                    if (tw && th)
                        quad(&c, lx + qxa, ly + qya, lx + qxb, ly + qyb,
                             lx + qxc, ly + qyc, lx + qxd, ly + qyd,
                             srca, tw, th, colr, pmod, grda, 0, 1, (ctrl >> 4) & 3u);
                    break;
                }
                case 0x2:
                case 0x3:
                    if (tw && th)
                        quad(&c, lx + xa, ly + ya, lx + xb, ly + yb,
                             lx + xc_, ly + yc_, lx + xd, ly + yd,
                             srca, tw, th, colr, pmod, grda, 0, 1, (ctrl >> 4) & 3u);
                    break;
                case 0x4:
                    quad(&c, lx + xa, ly + ya, lx + xb, ly + yb,
                         lx + xc_, ly + yc_, lx + xd, ly + yd,
                         0, 0, 0, colr, pmod, grda, colr, 0, 0);
                    break;
                case 0x5:
                case 0x7:
                case 0x6: {
                    int32_t px[4] = { lx + xa, lx + xb, lx + xc_, lx + xd };
                    int32_t py[4] = { ly + ya, ly + yb, ly + yc_, ly + yd };
                    int edges = (cmd == 0x6) ? 1 : 4;
                    for (int e = 0; e < edges; e++) {
                        int32_t x0 = px[e], y0 = py[e];
                        int32_t x1 = px[(e + 1) & 3], y1 = py[(e + 1) & 3];
                        int32_t dx = abs(x1 - x0), dy = abs(y1 - y0);
                        int32_t n = dx > dy ? dx : dy;
                        if (n <= 0) n = 1;
                        if (n > 4096) n = 4096;
                        for (int32_t t = 0; t <= n; t++)
                            put(&c, x0 + (x1 - x0) * t / n, y0 + (y1 - y0) * t / n, colr, pmod);
                    }
                    break;
                }
                case 0xB:
                case 0x8:
                    c.usr_x0 = xa; c.usr_y0 = ya; c.usr_x1 = xc_; c.usr_y1 = yc_;
                    break;
                case 0x9:
                    c.sys_x1 = xc_ ? xc_ : FB_W - 1;
                    c.sys_y1 = yc_ ? yc_ : FB_H - 1;
                    break;
                case 0xA:
                    c.local_x = xa; c.local_y = ya;
                    break;
                default:
                    break;
                }
            }
            c.commands++;
            switch (jump & 3u) {
            case 0: addr += 0x20u; break;
            case 1: addr = (uint32_t)link * 8u; break;
            case 2:
                if (ret_addr == 0xFFFFFFFFu) ret_addr = addr + 0x20u;
                addr = (uint32_t)link * 8u;
                break;
            default:
                if (ret_addr != 0xFFFFFFFFu) { addr = ret_addr; ret_addr = 0xFFFFFFFFu; }
                else                          addr += 0x20u;
                break;
            }
            addr &= (VDP1_VRAM_SZ - 1u);
        }
        j->res_commands = c.commands;
        j->res_pixels   = c.pixels;
        j->res_hit_end  = (uint8_t)hit_end;
        j->res_local_x  = c.local_x;
        j->res_local_y  = c.local_y;
    }
    __sync_synchronize();
    g_vdp1_3ds_async_done = 1;
}

void vdp1_3ds_async_wait(saturn *s)
{
    if (!g_vdp1_3ds_async_busy) return;
    g_vdp1_3ds_wait(g_vdp1_3ds_ctx);
    __sync_synchronize();
    g_vdp1_3ds_async_busy = 0;
    g_vdp1_3ds_async_done = 0;
    if (g_vdp1_job.do_draw && s) {
        s->vdp1_copr     = g_vdp1_job.res_copr;
        s->vdp1_cef      = g_vdp1_job.res_cef;
        s->vdp1_local_x  = g_vdp1_job.res_local_x;
        s->vdp1_local_y  = g_vdp1_job.res_local_y;
        s->vdp1_commands += g_vdp1_job.res_commands;
        s->vdp1_pixels   += g_vdp1_job.res_pixels;
        s->vdp1_lists++;
        if (g_vdp1_job.res_hit_end) {
            scu_raise(s, 13);
            scu_dma_trigger(s, 6);
        }
    }
}

void vdp1_3ds_async_poll(saturn *s)
{
    if (g_vdp1_3ds_async_busy && g_vdp1_3ds_async_done)
        vdp1_3ds_async_wait(s);
}
#endif

/* The VDP1 register window, per Ymir vdp1_regs.hpp VDP1Regs::Read/Write.
 * Offsets are masked with 0x7FFFF -- the block does NOT mirror every 32 bytes
 * the way ours used to -- and only EDSR/LOPR/COPR/MODR are readable. */
uint16_t vdp1_read_reg(saturn *s, uint32_t off)
{
#ifdef __3DS__
    if (__builtin_expect(g_vdp1_3ds_async_done, 0)) vdp1_3ds_async_poll(s);
#endif
    switch (off & 0x7FFFEu) {
    case 0x10:      /* EDSR: bit 0 BEF, bit 1 CEF */
        return (uint16_t)((s->vdp1_bef ? 1u : 0u) | (s->vdp1_cef ? 2u : 0u));
    case 0x12:      /* LOPR: last operation command address / 8 */
        return (uint16_t)(s->vdp1_lopr >> 3);
    case 0x14:      /* COPR: current operation command address / 8 */
        return (uint16_t)(s->vdp1_copr >> 3);
    case 0x16: {    /* MODR: version 1 plus a read-only view of the mode bits */
        uint16_t tvmr = s->vdp1_reg[0], fbcr = s->vdp1_reg[1];
        uint16_t v = 0x1000u;                       /* VER = 0b0001 */
        v |= (uint16_t)(tvmr & 0x000Fu);            /* TVM 2-0, VBE 3 */
        v |= (uint16_t)((fbcr & 0x0002u) << 3);     /* FCM -> bit 4 */
        v |= (uint16_t)((fbcr & 0x0004u) << 3);     /* DIL -> bit 5 */
        v |= (uint16_t)((fbcr & 0x0008u) << 3);     /* DIE -> bit 6 */
        v |= (uint16_t)((fbcr & 0x0010u) << 3);     /* EOS -> bit 7 */
        return v;
    }
    default:
        return 0;   /* TVMR..ENDR are write-only; everything else reads 0 */
    }
}

void vdp1_write_reg(saturn *s, uint32_t off, uint16_t v)
{
    off &= 0x7FFFEu;
    if (off > 0x0Cu) return;            /* the status registers are read-only */
#ifndef __3DS__
    if (getenv("SATURN_V1REGLOG"))
        printf("[v1reg] f%llu clk=%llu off=%02X val=%04X pc=%08X\n",
               (unsigned long long)s->frames, (unsigned long long)s->clk,
               (unsigned)off, v, s->cur ? s->cur->pc : s->master.pc);
#endif
    s->vdp1_reg[off >> 1] = v;

    switch (off) {
    case 0x00:      /* TVMR.VBE.  The VDP1 begins V-Blank erase when VBE is
                     * enabled at the V-Blank-IN boundary.  Our field runner
                     * raises that boundary before allowing the SH-2 to service
                     * the simultaneous blanking interrupt, so software which
                     * writes VBE from that handler lands a few instructions
                     * after the edge.  Treat an enable while TVSTAT.VBLANK is
                     * already high as part of the same erase interval. */
        if ((v & 0x0008u) && (s->vdp2_reg[0x04 >> 1] & 0x0008u))
            s->vdp1_vblank_erase = 1;
        break;
    case 0x02:      /* FBCR. The erase/swap decision is deferred to the field
                     * boundary; the hardware only latches "FBCR was written"
                     * (Ymir vdp1_regs.hpp fbParamsChanged). */
        s->vdp1_fbparams = 1;
        break;
    case 0x04:      /* PTMR. Only PTM=1 draws now; PTM=2 draws at the swap. */
        if ((v & 3u) == 1u) vdp1_begin_frame(s);
        break;
    default:
        break;
    }
}
