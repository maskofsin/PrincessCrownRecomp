/* savestate.c — Atomic, CRC32-validated full-machine Saturn save/load states. */
#include "savestate.h"
#include "saturn.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#define SAVESTATE_MAGIC   0x53545353u /* "SSST" */
#define SAVESTATE_VERSION 1u

typedef struct savestate_header {
    uint32_t magic;
    uint32_t version;
    uint32_t saturn_size;
    uint32_t vdp1_snap_size;
    uint32_t game_hash;
    uint32_t payload_crc32;
    uint32_t cd_part_bytes_total;
    uint32_t cd_part_fads_total;
    uint32_t cd_xfer_bytes;
    uint8_t  cur_is_slave;
    uint8_t  pad[3];
} savestate_header;

static void set_err(char *out, size_t sz, const char *msg)
{
    if (out && sz) snprintf(out, sz, "%s", msg);
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

uint32_t savestate_game_hash(const char *game_id)
{
    uint32_t h = 2166136261u;
    if (!game_id) return h;
    for (const unsigned char *p = (const unsigned char *)game_id; *p; ++p) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

int savestate_save(const saturn *s, const char *path, uint32_t game_hash,
                   char *error, size_t error_size)
{
    if (!s || !path || !path[0]) {
        set_err(error, error_size, "invalid save state arguments");
        return 0;
    }

    saturn *copy = (saturn *)malloc(sizeof(*copy));
    if (!copy) {
        set_err(error, error_size, "out of memory");
        return 0;
    }
    memcpy(copy, s, sizeof(*copy));

    /* Strip raw host pointers before serializing so snapshots stay clean. */
    copy->master.sys = NULL;
    copy->master.fault = NULL;
    copy->master.if_page = NULL;
    copy->master.if_tag = 1u;
    copy->slave.sys = NULL;
    copy->slave.fault = NULL;
    copy->slave.if_page = NULL;
    copy->slave.if_tag = 1u;
    copy->sound_cpu.sys = NULL;
    copy->cur = NULL;
    copy->vdp1_fb_override = NULL;
    copy->vdp1_mesh_override = NULL;
    copy->vdp1_interp_pass = 0;
    copy->vdp1_interp_ready = 0;
    copy->vdp1_show_interp = 0;
#ifdef __3DS__
    memcpy(copy->vdp1_fb[0], VDP1_FB_PTR(s, 0), VDP1_FB_SZ);
    memcpy(copy->vdp1_fb[1], VDP1_FB_PTR(s, 1), VDP1_FB_SZ);
#endif
    copy->cd.disc = NULL;
    copy->cd.iso = NULL;
    copy->cd.part = NULL;
    copy->cd.part_fad = NULL;
    copy->cd.xfer = NULL;
    copy->snd_rp = copy->snd_wp = 0;
    memset(copy->snd_buf, 0, sizeof(copy->snd_buf));
    memset(copy->aot_wram_h_state, 0, sizeof(copy->aot_wram_h_state));
    memset(copy->aot_wram_l_state, 0, sizeof(copy->aot_wram_l_state));

    vdp1_async_snap v1snap;
    vdp1_state_save(s, &v1snap);

    uint32_t part_bytes_total = 0;
    uint32_t part_fads_total = 0;
    const uint32_t max_part_bytes = CD_PART_SECTORS * 2048u;
    for (unsigned p = 0; p < CD_NUM_PARTS; ++p) {
        uint32_t pb = s->cd.part ? s->cd.part_bytes[p] : 0u;
        uint32_t ps = s->cd.part_fad ? s->cd.part_sectors[p] : 0u;
        if (pb > max_part_bytes) pb = max_part_bytes;
        if (ps > CD_PART_SECTORS) ps = CD_PART_SECTORS;
        copy->cd.part_bytes[p] = pb;
        copy->cd.part_sectors[p] = ps;
        part_bytes_total += pb;
        part_fads_total += ps;
    }
    uint32_t xfer_bytes = s->cd.xfer ? s->cd.xfer_size : 0u;
    if (xfer_bytes > max_part_bytes) xfer_bytes = max_part_bytes;
    copy->cd.xfer_size = xfer_bytes;
    if (copy->cd.xfer_pos > xfer_bytes) copy->cd.xfer_pos = xfer_bytes;

    uint32_t crc = 0;
    crc = crc32_update(crc, (const uint8_t *)copy, sizeof(*copy));
    crc = crc32_update(crc, (const uint8_t *)&v1snap, sizeof(v1snap));
    for (unsigned p = 0; p < CD_NUM_PARTS; ++p) {
        if (copy->cd.part_bytes[p])
            crc = crc32_update(crc, s->cd.part[p], copy->cd.part_bytes[p]);
    }
    for (unsigned p = 0; p < CD_NUM_PARTS; ++p) {
        if (copy->cd.part_sectors[p])
            crc = crc32_update(crc, (const uint8_t *)s->cd.part_fad[p],
                               copy->cd.part_sectors[p] * sizeof(uint32_t));
    }
    if (xfer_bytes)
        crc = crc32_update(crc, s->cd.xfer, xfer_bytes);

    savestate_header hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = SAVESTATE_MAGIC;
    hdr.version = SAVESTATE_VERSION;
    hdr.saturn_size = (uint32_t)sizeof(*copy);
    hdr.vdp1_snap_size = (uint32_t)sizeof(v1snap);
    hdr.game_hash = game_hash;
    hdr.payload_crc32 = crc;
    hdr.cd_part_bytes_total = part_bytes_total;
    hdr.cd_part_fads_total = part_fads_total;
    hdr.cd_xfer_bytes = xfer_bytes;
    hdr.cur_is_slave = (s->cur == &s->slave) ? 1u : 0u;

    char tmp[560];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        free(copy);
        set_err(error, error_size, "could not create temporary save state file");
        return 0;
    }

    int ok = 1;
    ok = ok && fwrite(&hdr, sizeof(hdr), 1, f) == 1;
    ok = ok && fwrite(copy, sizeof(*copy), 1, f) == 1;
    ok = ok && fwrite(&v1snap, sizeof(v1snap), 1, f) == 1;
    for (unsigned p = 0; ok && p < CD_NUM_PARTS; ++p) {
        if (copy->cd.part_bytes[p])
            ok = fwrite(s->cd.part[p], 1, copy->cd.part_bytes[p], f) == copy->cd.part_bytes[p];
    }
    for (unsigned p = 0; ok && p < CD_NUM_PARTS; ++p) {
        if (copy->cd.part_sectors[p])
            ok = fwrite(s->cd.part_fad[p], sizeof(uint32_t), copy->cd.part_sectors[p], f) == copy->cd.part_sectors[p];
    }
    if (ok && xfer_bytes)
        ok = fwrite(s->cd.xfer, 1, xfer_bytes, f) == xfer_bytes;
    if (ok && fflush(f) != 0) ok = 0;
    if (fclose(f) != 0) ok = 0;
    free(copy);

    if (!ok) {
        remove(tmp);
        set_err(error, error_size, "write failed while saving state");
        return 0;
    }
#ifdef _WIN32
    if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        remove(tmp);
        set_err(error, error_size, "could not replace save state file");
        return 0;
    }
#else
#ifdef __3DS__
    remove(path);
#endif
    if (rename(tmp, path) != 0) {
        remove(tmp);
        set_err(error, error_size, "could not replace save state file");
        return 0;
    }
#endif
    return 1;
}

int savestate_load(saturn *s, const char *path, uint32_t game_hash,
                   char *error, size_t error_size)
{
    if (!s || !path || !path[0]) {
        set_err(error, error_size, "invalid load state arguments");
        return 0;
    }

    FILE *f = fopen(path, "rb");
    if (!f) {
        set_err(error, error_size, "save state file not found");
        return 0;
    }

    savestate_header hdr;
    if (fread(&hdr, sizeof(hdr), 1, f) != 1) {
        fclose(f);
        set_err(error, error_size, "save state header truncated");
        return 0;
    }
    if (hdr.magic != SAVESTATE_MAGIC || hdr.version != SAVESTATE_VERSION) {
        fclose(f);
        set_err(error, error_size, "unrecognized or incompatible save state format");
        return 0;
    }
    if (hdr.saturn_size != (uint32_t)sizeof(*s) ||
        hdr.vdp1_snap_size != (uint32_t)sizeof(vdp1_async_snap)) {
        fclose(f);
        set_err(error, error_size, "save state build layout mismatch");
        return 0;
    }
    if (hdr.game_hash != game_hash) {
        fclose(f);
        set_err(error, error_size, "save state belongs to a different game");
        return 0;
    }

    const uint64_t max_part_total = (uint64_t)CD_NUM_PARTS * CD_PART_SECTORS * 2048u;
    const uint64_t max_fads_total = (uint64_t)CD_NUM_PARTS * CD_PART_SECTORS;
    const uint64_t max_xfer = (uint64_t)CD_PART_SECTORS * 2048u;
    if (hdr.cd_part_bytes_total > max_part_total ||
        hdr.cd_part_fads_total > max_fads_total ||
        hdr.cd_xfer_bytes > max_xfer) {
        fclose(f);
        set_err(error, error_size, "save state CD buffer sizes out of bounds");
        return 0;
    }

    size_t payload_size = sizeof(*s) + sizeof(vdp1_async_snap)
                        + (size_t)hdr.cd_part_bytes_total
                        + (size_t)hdr.cd_part_fads_total * sizeof(uint32_t)
                        + (size_t)hdr.cd_xfer_bytes;
    uint8_t *buf = (uint8_t *)malloc(payload_size);
    if (!buf) {
        fclose(f);
        set_err(error, error_size, "out of memory loading save state");
        return 0;
    }
    if (fread(buf, 1, payload_size, f) != payload_size || fgetc(f) != EOF) {
        free(buf);
        fclose(f);
        set_err(error, error_size, "save state file size mismatch or truncated");
        return 0;
    }
    fclose(f);

    uint32_t actual_crc = crc32_update(0, buf, payload_size);
    if (actual_crc != hdr.payload_crc32) {
        free(buf);
        set_err(error, error_size, "save state checksum failed (corrupt file)");
        return 0;
    }

    const saturn *loaded = (const saturn *)buf;
    const vdp1_async_snap *v1snap = (const vdp1_async_snap *)(buf + sizeof(*s));
    const uint8_t *cd_cursor = buf + sizeof(*s) + sizeof(vdp1_async_snap);

    /* Validate per-partition lengths sum exactly to header totals before mutating `s`. */
    uint64_t sum_pb = 0, sum_ps = 0;
    for (unsigned p = 0; p < CD_NUM_PARTS; ++p) {
        if (loaded->cd.part_bytes[p] > CD_PART_SECTORS * 2048u ||
            loaded->cd.part_sectors[p] > CD_PART_SECTORS) {
            free(buf);
            set_err(error, error_size, "save state partition metadata out of range");
            return 0;
        }
        sum_pb += loaded->cd.part_bytes[p];
        sum_ps += loaded->cd.part_sectors[p];
    }
    if (sum_pb != hdr.cd_part_bytes_total || sum_ps != hdr.cd_part_fads_total ||
        loaded->cd.xfer_size != hdr.cd_xfer_bytes) {
        free(buf);
        set_err(error, error_size, "save state CD metadata inconsistent");
        return 0;
    }

    /* Preserve live host resources and frontend configuration across restore. */
    void    *saved_disc = s->cd.disc;
    void    *saved_iso = s->cd.iso;
    uint8_t (*saved_part)[CD_PART_SECTORS * 2048] = s->cd.part;
    uint32_t (*saved_part_fad)[CD_PART_SECTORS] = s->cd.part_fad;
    uint8_t *saved_xfer = s->cd.xfer;
    char     saved_smpc_path[sizeof(s->smpc_state_path)];
    memcpy(saved_smpc_path, s->smpc_state_path, sizeof(saved_smpc_path));
    uint64_t saved_pad_at = s->pad_at;
    int      saved_npadseq = s->npadseq;
    struct { uint64_t cy; uint8_t lo; uint8_t hi; } saved_padseq[512];
    memcpy(saved_padseq, s->padseq, sizeof(saved_padseq));
    uint8_t  saved_pad1_analog = s->pad1_analog;
    unsigned saved_layer_mask = s->layer_mask;
    int      saved_layer_lock = s->layer_lock;

    /* Copy full machine state and rebind all host pointers cleanly. */
    memcpy(s, loaded, sizeof(*s));
    s->cd.disc = saved_disc;
    s->cd.iso = saved_iso;
    s->cd.part = saved_part;
    s->cd.part_fad = saved_part_fad;
    s->cd.xfer = saved_xfer;
    memcpy(s->smpc_state_path, saved_smpc_path, sizeof(s->smpc_state_path));
    s->pad_at = saved_pad_at;
    s->npadseq = saved_npadseq;
    memcpy(s->padseq, saved_padseq, sizeof(s->padseq));
    s->pad1_analog = saved_pad1_analog;
    s->layer_mask = saved_layer_mask;
    s->layer_lock = saved_layer_lock;

    s->master.sys = s;
    s->master.fault = NULL;
    s->master.if_page = NULL;
    s->master.if_tag = 1u;
    s->slave.sys = s;
    s->slave.fault = NULL;
    s->slave.if_page = NULL;
    s->slave.if_tag = 1u;
    s->sound_cpu.sys = s;
    m68k_notify_ext(&s->sound_cpu);
    s->cur = hdr.cur_is_slave ? &s->slave : &s->master;
    s->vdp1_fb_override = NULL;
    s->vdp1_mesh_override = NULL;
    s->vdp1_interp_pass = 0;
    s->vdp1_interp_ready = 0;
    s->vdp1_show_interp = 0;
    s->pad1_lo = s->pad1_hi = s->pad1_l = s->pad1_r = 0;
    s->pad1_x = s->pad1_y = 128;
    s->snd_rp = s->snd_wp = 0;
    memset(s->snd_buf, 0, sizeof(s->snd_buf));
    s->bup_dirty = 0;
    memset(s->aot_wram_h_state, 0, sizeof(s->aot_wram_h_state));
    memset(s->aot_wram_l_state, 0, sizeof(s->aot_wram_l_state));
    s->vdp2_vram_epoch++;
    vdp2_mark_dirty_all();
    vdp1_mark_vram_dirty_all();
    s->cram_epoch++;
#ifdef __3DS__
    vdp1_3ds_sync_from_struct(s);
#endif

    /* Restore CD block heap buffers cleanly. */
    for (unsigned p = 0; p < CD_NUM_PARTS; ++p) {
        uint32_t pb = s->cd.part_bytes[p];
        if (s->cd.part) {
            if (pb) memcpy(s->cd.part[p], cd_cursor, pb);
            if (pb < CD_PART_SECTORS * 2048u)
                memset(s->cd.part[p] + pb, 0, CD_PART_SECTORS * 2048u - pb);
        }
        cd_cursor += pb;
    }
    for (unsigned p = 0; p < CD_NUM_PARTS; ++p) {
        uint32_t ps = s->cd.part_sectors[p];
        if (s->cd.part_fad) {
            if (ps) memcpy(s->cd.part_fad[p], cd_cursor, ps * sizeof(uint32_t));
            if (ps < CD_PART_SECTORS)
                memset(s->cd.part_fad[p] + ps, 0, (CD_PART_SECTORS - ps) * sizeof(uint32_t));
        }
        cd_cursor += ps * sizeof(uint32_t);
    }
    if (s->cd.xfer) {
        if (hdr.cd_xfer_bytes) memcpy(s->cd.xfer, cd_cursor, hdr.cd_xfer_bytes);
        if (hdr.cd_xfer_bytes < CD_PART_SECTORS * 2048u)
            memset(s->cd.xfer + hdr.cd_xfer_bytes, 0, CD_PART_SECTORS * 2048u - hdr.cd_xfer_bytes);
    }

    vdp1_state_load(s, v1snap);
    free(buf);
    return 1;
}

/* ---- Architecture-independent portable snapshot (x86-64 <-> ARM32) ---- */

#define PORTABLE_MAGIC   0x54505353u /* "SSPT" */
#define PORTABLE_VERSION 1u

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t game_hash;
    uint32_t payload_size;
    uint32_t payload_crc32;
    uint8_t  cur_is_slave;
    uint8_t  pad[3];
} portable_header;

typedef struct {
    uint8_t *data;
    size_t   pos;
    size_t   cap;
    int      err;
} pbuf_w;

typedef struct {
    const uint8_t *data;
    size_t         pos;
    size_t         len;
    int            err;
} pbuf_r;

static void pw_reserve(pbuf_w *w, size_t add)
{
    if (w->err) return;
    if (w->pos + add <= w->cap) return;
    size_t ncap = w->cap ? w->cap * 2u : (8u * 1024u * 1024u);
    while (ncap < w->pos + add) ncap *= 2u;
    uint8_t *nd = (uint8_t *)realloc(w->data, ncap);
    if (!nd) { w->err = 1; return; }
    w->data = nd;
    w->cap = ncap;
}

static void pw_bytes(pbuf_w *w, const void *p, size_t n)
{
    if (!n || w->err) return;
    pw_reserve(w, n);
    if (w->err) return;
    memcpy(w->data + w->pos, p, n);
    w->pos += n;
}
static void pw_u8(pbuf_w *w, uint8_t v)  { pw_bytes(w, &v, 1u); }
static void pw_u16(pbuf_w *w, uint16_t v)
{
    uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
    pw_bytes(w, b, 2u);
}
static void pw_u32(pbuf_w *w, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    pw_bytes(w, b, 4u);
}
static void pw_u64(pbuf_w *w, uint64_t v)
{
    pw_u32(w, (uint32_t)v);
    pw_u32(w, (uint32_t)(v >> 32));
}

static void pr_bytes(pbuf_r *r, void *p, size_t n)
{
    if (!n || r->err) return;
    if (r->pos + n > r->len) { r->err = 1; return; }
    memcpy(p, r->data + r->pos, n);
    r->pos += n;
}
static uint8_t pr_u8(pbuf_r *r)
{
    uint8_t v = 0;
    pr_bytes(r, &v, 1u);
    return v;
}
static uint16_t pr_u16(pbuf_r *r)
{
    uint8_t b[2] = {0, 0};
    pr_bytes(r, b, 2u);
    return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}
static uint32_t pr_u32(pbuf_r *r)
{
    uint8_t b[4] = {0, 0, 0, 0};
    pr_bytes(r, b, 4u);
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}
static uint64_t pr_u64(pbuf_r *r)
{
    uint64_t lo = pr_u32(r);
    uint64_t hi = pr_u32(r);
    return lo | (hi << 32);
}

static void pw_sh2(pbuf_w *w, const sh2 *c)
{
    for (int i = 0; i < 16; i++) pw_u32(w, c->r[i]);
    pw_u32(w, c->sr); pw_u32(w, c->gbr); pw_u32(w, c->vbr);
    pw_u32(w, (uint32_t)c->frt_pend);
    pw_u32(w, c->mach); pw_u32(w, c->macl); pw_u32(w, c->pr); pw_u32(w, c->pc);
    pw_u64(w, c->cycles); pw_u64(w, c->run_target);
    pw_u32(w, (uint32_t)c->sleeping); pw_u32(w, (uint32_t)c->halted);
    pw_u32(w, (uint32_t)c->is_slave); pw_u32(w, c->fault_pc);
    pw_bytes(w, c->onchip, sizeof(c->onchip));
    pw_bytes(w, c->cache_data, sizeof(c->cache_data));
    for (int i = 0; i < 64; i++)
        for (int j = 0; j < 4; j++) pw_u32(w, c->cache_tag[i][j]);
    pw_bytes(w, c->cache_valid, sizeof(c->cache_valid));
    pw_bytes(w, c->cache_lru, sizeof(c->cache_lru));
    pw_u32(w, c->if_cache_base); pw_u8(w, c->if_cache_way);
    pw_u16(w, c->frc); pw_u32(w, c->frt_pre);
}

static void pr_sh2(pbuf_r *r, sh2 *c)
{
    for (int i = 0; i < 16; i++) c->r[i] = pr_u32(r);
    c->sr = pr_u32(r); c->gbr = pr_u32(r); c->vbr = pr_u32(r);
    c->frt_pend = (int)pr_u32(r);
    c->mach = pr_u32(r); c->macl = pr_u32(r); c->pr = pr_u32(r); c->pc = pr_u32(r);
    c->cycles = pr_u64(r); c->run_target = pr_u64(r);
    c->sleeping = (int)pr_u32(r); c->halted = (int)pr_u32(r);
    c->is_slave = (int)pr_u32(r); c->fault_pc = pr_u32(r);
    pr_bytes(r, c->onchip, sizeof(c->onchip));
    pr_bytes(r, c->cache_data, sizeof(c->cache_data));
    for (int i = 0; i < 64; i++)
        for (int j = 0; j < 4; j++) c->cache_tag[i][j] = pr_u32(r);
    pr_bytes(r, c->cache_valid, sizeof(c->cache_valid));
    pr_bytes(r, c->cache_lru, sizeof(c->cache_lru));
    c->if_cache_base = pr_u32(r); c->if_cache_way = pr_u8(r);
    c->frc = pr_u16(r); c->frt_pre = pr_u32(r);
}

int savestate_save_portable(const saturn *s, const char *path, uint32_t game_hash,
                            char *error, size_t error_size)
{
    if (!s || !path || !path[0]) {
        set_err(error, error_size, "invalid portable save arguments");
        return 0;
    }

    pbuf_w w = {0};
    pw_sh2(&w, &s->master);
    pw_sh2(&w, &s->slave);
    pw_u32(&w, (uint32_t)s->slave_enabled);
    pw_u32(&w, s->slave_entry);
    pw_u32(&w, s->slave_sp);
    pw_u32(&w, (uint32_t)s->slave_started);

    /* Main guest RAM / VRAM / BIOS / Sound / Backup RAM */
    pw_bytes(&w, s->wram_l, WRAM_L_SIZE);
    pw_bytes(&w, s->wram_h, WRAM_H_SIZE);
    pw_bytes(&w, s->bios, BIOS_SIZE);
    pw_bytes(&w, s->vdp1_vram, VDP1_VRAM_SZ);
    pw_bytes(&w, VDP1_FB_PTR(s, 0), VDP1_FB_SZ);
    pw_bytes(&w, VDP1_FB_PTR(s, 1), VDP1_FB_SZ);
    pw_bytes(&w, s->vdp1_meshfb[0], VDP1_FB_SZ);
    pw_bytes(&w, s->vdp1_meshfb[1], VDP1_FB_SZ);
    pw_bytes(&w, s->vdp2_vram, VDP2_VRAM_SZ);
    pw_bytes(&w, s->cram, CRAM_SIZE);
    pw_bytes(&w, s->sound_ram, SOUND_RAM_SZ);
    pw_bytes(&w, s->bup, BUP_SIZE);

    /* SCSP + DSP + MC68000 + CDDA */
    for (size_t i = 0; i < (0x1000u / 2u); i++) pw_u16(&w, s->scsp_reg[i]);
    for (int i = 0; i < 128; i++) pw_u64(&w, s->dsp.program[i]);
    for (int i = 0; i < 128; i++) pw_u32(&w, (uint32_t)s->dsp.temp[i]);
    for (int i = 0; i < 32; i++)  pw_u32(&w, (uint32_t)s->dsp.mems[i]);
    for (int i = 0; i < 64; i++)  pw_u16(&w, s->dsp.coef[i]);
    for (int i = 0; i < 32; i++)  pw_u16(&w, s->dsp.madrs[i]);
    for (int i = 0; i < 32; i++)  pw_u32(&w, (uint32_t)s->dsp.mixs[i]);
    for (int i = 0; i < 16; i++)  pw_u16(&w, (uint16_t)s->dsp.efreg[i]);
    for (int i = 0; i < 2; i++)   pw_u16(&w, (uint16_t)s->dsp.exts[i]);
    pw_u32(&w, s->dsp.pc); pw_u32(&w, s->dsp.prog_len);
    pw_u32(&w, s->dsp.sft_reg); pw_u32(&w, s->dsp.frc_reg);
    pw_u32(&w, s->dsp.y_reg); pw_u32(&w, s->dsp.adrs_reg);
    pw_u32(&w, s->dsp.mdec_ct); pw_u32(&w, (uint32_t)s->dsp.inputs);
    pw_u32(&w, s->dsp.rw_addr); pw_u32(&w, s->dsp.read_value);
    pw_u16(&w, s->dsp.write_value);
    pw_u32(&w, s->dsp.rbp); pw_u32(&w, s->dsp.rbl);
    pw_u32(&w, (uint32_t)s->dsp.mixs_gen); pw_u32(&w, (uint32_t)s->dsp.mixs_null);
    pw_u32(&w, (uint32_t)s->dsp.read_pending);
    pw_u32(&w, (uint32_t)s->dsp.write_pending);
    pw_u32(&w, (uint32_t)s->dsp.read_nofl);

    pw_u32(&w, (uint32_t)s->scsp_kyonex);
    for (int i = 0; i < 32; i++) {
        const scsp_slot *sl = &s->scsp_slot[i];
        pw_u32(&w, (uint32_t)sl->active); pw_u32(&w, sl->sa);
        pw_u16(&w, sl->pos); pw_u32(&w, sl->frac);
        pw_u32(&w, sl->env); pw_u32(&w, sl->env_prev);
        pw_u32(&w, (uint32_t)sl->phase); pw_u32(&w, (uint32_t)sl->reverse);
        pw_u32(&w, (uint32_t)sl->crossed); pw_u32(&w, (uint32_t)sl->output);
        pw_u32(&w, sl->lfo_cycles); pw_u8(&w, sl->lfo_phase);
    }
    for (int i = 0; i < 64; i++) pw_u16(&w, (uint16_t)s->scsp_stack[i]);
    pw_u32(&w, (uint32_t)s->scsp_stack_index);
    pw_u32(&w, s->scsp_noise);
    for (int i = 0; i < 8; i++) pw_u32(&w, s->sound_cpu.d[i]);
    for (int i = 0; i < 8; i++) pw_u32(&w, s->sound_cpu.a[i]);
    pw_u32(&w, s->sound_cpu.pc); pw_u32(&w, s->sound_cpu.usp); pw_u32(&w, s->sound_cpu.ssp);
    pw_u16(&w, s->sound_cpu.sr);
    pw_u32(&w, (uint32_t)s->sound_cpu.stopped); pw_u32(&w, (uint32_t)s->sound_cpu.halted);
    pw_u32(&w, (uint32_t)s->sound_cpu.in_exception); pw_u32(&w, (uint32_t)s->sound_cpu.stepping);
    pw_u64(&w, s->sound_cpu.cycles);
    pw_u32(&w, (uint32_t)s->sound_cpu.irq_level);
    pw_u32(&w, (uint32_t)s->sound_cpu.irq_vector);
    pw_u32(&w, (uint32_t)s->sound_on);
    pw_u64(&w, s->m68k_acc); pw_u64(&w, s->m68k_target); pw_u64(&w, s->scsp_acc);
    pw_u32(&w, s->sound_deferred);
    pw_bytes(&w, s->cdda, CDDA_RING);
    pw_u32(&w, s->cdda_wp); pw_u32(&w, s->cdda_rp); pw_u32(&w, (uint32_t)s->cdda_ready);
    pw_bytes(&w, s->scsp_timer, 3u);
    pw_bytes(&w, s->scsp_timer_reload, 3u);
    pw_u64(&w, s->scsp_sample_ctr);

    /* VDP1 / VDP2 / SCU / SMPC / CDB register banks */
    for (int i = 0; i < 16; i++)  pw_u16(&w, s->vdp1_reg[i]);
    for (int i = 0; i < 256; i++) pw_u16(&w, s->vdp2_reg[i]);
    for (int i = 0; i < 64; i++)  pw_u32(&w, s->scu_reg[i]);
    for (int i = 0; i < 256; i++) pw_u32(&w, s->scu_dsp.program[i]);
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 64; j++) pw_u32(&w, s->scu_dsp.data[i][j]);
    pw_u8(&w, s->scu_dsp.executing); pw_u8(&w, s->scu_dsp.paused);
    pw_u8(&w, s->scu_dsp.ended); pw_u8(&w, s->scu_dsp.step);
    pw_u8(&w, s->scu_dsp.pc); pw_u8(&w, s->scu_dsp.data_addr);
    pw_u8(&w, s->scu_dsp.sign); pw_u8(&w, s->scu_dsp.zero);
    pw_u8(&w, s->scu_dsp.carry); pw_u8(&w, s->scu_dsp.overflow);
    pw_bytes(&w, s->scu_dsp.ct, 4u);
    pw_u32(&w, s->scu_dsp.inc_ct);
    pw_u64(&w, s->scu_dsp.alu); pw_u64(&w, s->scu_dsp.ac); pw_u64(&w, s->scu_dsp.p);
    pw_u32(&w, (uint32_t)s->scu_dsp.rx); pw_u32(&w, (uint32_t)s->scu_dsp.ry);
    pw_u8(&w, s->scu_dsp.loop_top); pw_u16(&w, s->scu_dsp.loop_count);
    pw_u8(&w, s->scu_dsp.looping);
    pw_u8(&w, s->scu_dsp.dma_run); pw_u8(&w, s->scu_dsp.dma_to_d0);
    pw_u8(&w, s->scu_dsp.dma_hold); pw_u8(&w, s->scu_dsp.dma_count);
    pw_u8(&w, s->scu_dsp.dma_src); pw_u8(&w, s->scu_dsp.dma_dst);
    pw_u32(&w, s->scu_dsp.dma_read_addr); pw_u32(&w, s->scu_dsp.dma_write_addr);
    pw_u32(&w, s->scu_dsp.dma_addr_inc); pw_u32(&w, s->scu_dsp.dma_addr_d0);
    pw_u32(&w, s->scu_dsp.dma_pc); pw_u32(&w, s->scu_dsp.next_instr);
    pw_u64(&w, s->scu_dsp.cycle_spill);

    pw_bytes(&w, s->smpc_reg, sizeof(s->smpc_reg));
    for (int i = 0; i < 0x20; i++) pw_u16(&w, s->cdb_reg[i]);

    /* VDP1 latches & async command state */
    pw_u32(&w, (uint32_t)s->fb_draw);
    pw_u32(&w, s->vdp1_copr); pw_u32(&w, s->vdp1_lopr);
    pw_u8(&w, s->vdp1_cef); pw_u8(&w, s->vdp1_bef);
    pw_u8(&w, s->vdp1_fbparams); pw_u8(&w, s->vdp1_vblank_erase);
    pw_u16(&w, s->vdp1_ew_val);
    pw_u16(&w, s->vdp1_ew_x1); pw_u16(&w, s->vdp1_ew_y1);
    pw_u16(&w, s->vdp1_ew_x3); pw_u16(&w, s->vdp1_ew_y3);
    pw_u32(&w, (uint32_t)s->vdp1_local_x); pw_u32(&w, (uint32_t)s->vdp1_local_y);
    pw_u32(&w, (uint32_t)s->vdp1_usr_x0); pw_u32(&w, (uint32_t)s->vdp1_usr_y0);
    pw_u32(&w, (uint32_t)s->vdp1_usr_x1); pw_u32(&w, (uint32_t)s->vdp1_usr_y1);
    pw_u32(&w, (uint32_t)s->vdp1_sys_x1); pw_u32(&w, (uint32_t)s->vdp1_sys_y1);
    pw_u32(&w, (uint32_t)s->vdp1_clip_set);
    pw_u32(&w, (uint32_t)s->vdp1_erase_pending);

    vdp1_async_snap v1s;
    vdp1_state_save(s, &v1s);
    pw_u32(&w, (uint32_t)v1s.active);
    pw_u32(&w, v1s.addr); pw_u32(&w, v1s.ret_addr);
    pw_u32(&w, (uint32_t)v1s.guard); pw_u64(&w, v1s.wait);
    pw_u32(&w, (uint32_t)v1s.local_x); pw_u32(&w, (uint32_t)v1s.local_y);
    pw_u32(&w, (uint32_t)v1s.sys_x1); pw_u32(&w, (uint32_t)v1s.sys_y1);
    pw_u32(&w, (uint32_t)v1s.usr_x0); pw_u32(&w, (uint32_t)v1s.usr_y0);
    pw_u32(&w, (uint32_t)v1s.usr_x1); pw_u32(&w, (uint32_t)v1s.usr_y1);
    pw_u32(&w, v1s.commands); pw_u32(&w, v1s.pixels);
    for (int i = 0; i < 16; i++) pw_u32(&w, v1s.typecnt[i]);
    pw_u32(&w, v1s.skipcnt);
    for (int i = 0; i < 16; i++) pw_u32(&w, v1s.typepix[i]);
    pw_u32(&w, v1s.cur_addr);
    pw_u16(&w, v1s.cur_ctrl); pw_u16(&w, v1s.cur_pmod); pw_u16(&w, v1s.cur_colr);
    pw_u32(&w, v1s.cur_srca); pw_u32(&w, v1s.draw_flags);

    /* SMPC + SCU + global machine timing */
    pw_u8(&w, s->smpc_busy);
    pw_bytes(&w, s->smem, 4u);
    pw_u32(&w, (uint32_t)s->smpc_ste); pw_u32(&w, (uint32_t)s->smpc_resd);
    pw_u8(&w, s->area_code); pw_u32(&w, (uint32_t)s->clock_352);
    pw_bytes(&w, s->intback_ireg, sizeof(s->intback_ireg));
    pw_u32(&w, (uint32_t)s->ib_active); pw_u32(&w, (uint32_t)s->ib_first);
    pw_u8(&w, s->ib_p1md); pw_u8(&w, s->ib_p2md);
    pw_u32(&w, (uint32_t)s->pending_smpc_cmd); pw_u8(&w, s->smpc_cmd);
    pw_u64(&w, s->smpc_cmd_due);
    pw_u32(&w, (uint32_t)s->pending_ckchg); pw_u8(&w, s->ckchg_cmd);
    pw_u64(&w, s->ckchg_due);
    pw_u64(&w, s->clk); pw_u32(&w, s->line);
    pw_u8(&w, s->vblank_boundary_done);
    pw_u64(&w, s->frames);
    pw_u32(&w, s->scu_ipend);
    pw_u16(&w, s->scu_t0_compare); pw_u16(&w, s->scu_t0_counter);
    pw_u16(&w, s->scu_t1_reload);
    pw_u8(&w, s->scu_t1_mode); pw_u8(&w, s->scu_timer_enable);
    pw_u32(&w, (uint32_t)s->hle_active);

    /* CD block state + buffers */
    const cdblock *cd = &s->cd;
    pw_u8(&w, cd->status); pw_u8(&w, cd->flag); pw_u8(&w, cd->ctrl);
    pw_u8(&w, cd->track); pw_u8(&w, cd->index);
    pw_u32(&w, cd->fad);
    pw_u32(&w, (uint32_t)cd->authenticated); pw_u32(&w, (uint32_t)cd->ready);
    for (int i = 0; i < 4; i++) pw_u16(&w, cd->cmd_stage[i]);
    pw_u32(&w, cd->dir_first); pw_u16(&w, cd->dir_count);
    pw_u32(&w, (uint32_t)cd->boot_delay); pw_u32(&w, (uint32_t)cd->auth_delay);
    pw_u32(&w, (uint32_t)cd->resp_pending); pw_u32(&w, (uint32_t)cd->resp_fresh);
    pw_u32(&w, (uint32_t)cd->processing_cmd); pw_u8(&w, cd->cur_filter);
    pw_u32(&w, (uint32_t)cd->first_cmd_seen); pw_u32(&w, (uint32_t)cd->init_busy);
    pw_u64(&w, cd->last_peri_cy); pw_u32(&w, cd->peri_seq);
    pw_u16(&w, cd->sec_len_get); pw_u16(&w, cd->sec_len_put);
    pw_u64(&w, cd->periodic_count);
    pw_u32(&w, cd->calc_words);
    for (int i = 0; i < CD_NUM_FILTERS; i++) {
        pw_u32(&w, cd->filter[i].start_fad); pw_u32(&w, cd->filter[i].fad_count);
        pw_u8(&w, cd->filter[i].mode); pw_u8(&w, cd->filter[i].file_num);
        pw_u8(&w, cd->filter[i].chan_num);
        pw_u8(&w, cd->filter[i].submode_mask); pw_u8(&w, cd->filter[i].submode_val);
        pw_u8(&w, cd->filter[i].coding_mask); pw_u8(&w, cd->filter[i].coding_val);
        pw_u8(&w, cd->filter[i].pass_out); pw_u8(&w, cd->filter[i].fail_out);
    }
    pw_u32(&w, cd->cd_conn);
    pw_u32(&w, (uint32_t)cd->playing); pw_u32(&w, (uint32_t)cd->cdda_play);
    pw_u32(&w, cd->play_end_fad); pw_u32(&w, cd->play_want);
    pw_u32(&w, (uint32_t)cd->play_repeat); pw_u32(&w, (uint32_t)cd->read_speed);
    pw_u64(&w, cd->drive_next); pw_u32(&w, (uint32_t)cd->play_rptcnt);
    pw_u32(&w, (uint32_t)cd->efls_at_end);
    const uint32_t max_pb = CD_PART_SECTORS * 2048u;
    for (unsigned p = 0; p < CD_NUM_PARTS; p++) {
        uint32_t pb = cd->part ? cd->part_bytes[p] : 0u;
        uint32_t ps = cd->part_fad ? cd->part_sectors[p] : 0u;
        if (pb > max_pb) pb = max_pb;
        if (ps > CD_PART_SECTORS) ps = CD_PART_SECTORS;
        pw_u32(&w, pb); pw_u32(&w, ps);
        if (pb) pw_bytes(&w, cd->part[p], pb);
        for (uint32_t k = 0; k < ps; k++) pw_u32(&w, cd->part_fad[p][k]);
    }
    uint32_t xb = cd->xfer ? cd->xfer_size : 0u;
    if (xb > max_pb) xb = max_pb;
    uint32_t xp = cd->xfer_pos > xb ? xb : cd->xfer_pos;
    pw_u32(&w, xb); pw_u32(&w, xp); pw_u8(&w, cd->xfer_type);
    if (xb) pw_bytes(&w, cd->xfer, xb);

    if (w.err) {
        free(w.data);
        set_err(error, error_size, "out of memory building portable save");
        return 0;
    }

    portable_header hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = PORTABLE_MAGIC;
    hdr.version = PORTABLE_VERSION;
    hdr.game_hash = game_hash;
    hdr.payload_size = (uint32_t)w.pos;
    hdr.payload_crc32 = crc32_update(0, w.data, w.pos);
    hdr.cur_is_slave = (s->cur == &s->slave) ? 1u : 0u;

    char tmp[560];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        free(w.data);
        set_err(error, error_size, "could not create temporary portable save file");
        return 0;
    }
    int ok = (fwrite(&hdr, sizeof(hdr), 1, f) == 1) &&
             (fwrite(w.data, 1, w.pos, f) == w.pos) &&
             (fflush(f) == 0);
    if (fclose(f) != 0) ok = 0;
    free(w.data);
    if (!ok) {
        remove(tmp);
        set_err(error, error_size, "write failed saving portable snapshot");
        return 0;
    }
#ifdef _WIN32
    if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        remove(tmp);
        set_err(error, error_size, "could not replace portable save file");
        return 0;
    }
#else
#ifdef __3DS__
    remove(path);
#endif
    if (rename(tmp, path) != 0) {
        remove(tmp);
        set_err(error, error_size, "could not replace portable save file");
        return 0;
    }
#endif
    return 1;
}

int savestate_load_portable(saturn *s, const char *path, uint32_t game_hash,
                            char *error, size_t error_size)
{
    if (!s || !path || !path[0]) {
        set_err(error, error_size, "invalid portable load arguments");
        return 0;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        set_err(error, error_size, "portable save file not found");
        return 0;
    }
    portable_header hdr;
    if (fread(&hdr, sizeof(hdr), 1, f) != 1) {
        fclose(f);
        set_err(error, error_size, "portable header truncated");
        return 0;
    }
    if (hdr.magic != PORTABLE_MAGIC || hdr.version != PORTABLE_VERSION) {
        fclose(f);
        set_err(error, error_size, "unrecognized portable save format");
        return 0;
    }
    if (game_hash && hdr.game_hash != game_hash) {
        fclose(f);
        set_err(error, error_size, "portable save belongs to a different game");
        return 0;
    }
    if (hdr.payload_size < 1024u || hdr.payload_size > (64u * 1024u * 1024u)) {
        fclose(f);
        set_err(error, error_size, "portable save size out of bounds");
        return 0;
    }
    uint8_t *buf = (uint8_t *)malloc(hdr.payload_size);
    if (!buf) {
        fclose(f);
        set_err(error, error_size, "out of memory reading portable save");
        return 0;
    }
    if (fread(buf, 1, hdr.payload_size, f) != hdr.payload_size) {
        free(buf);
        fclose(f);
        set_err(error, error_size, "portable save truncated");
        return 0;
    }
    fclose(f);
    if (crc32_update(0, buf, hdr.payload_size) != hdr.payload_crc32) {
        free(buf);
        set_err(error, error_size, "portable save CRC32 mismatch");
        return 0;
    }

    /* Preserve live host resources and frontend configuration across restore. */
    void    *saved_disc = s->cd.disc;
    void    *saved_iso = s->cd.iso;
    uint8_t (*saved_part)[CD_PART_SECTORS * 2048] = s->cd.part;
    uint32_t (*saved_part_fad)[CD_PART_SECTORS] = s->cd.part_fad;
    uint8_t *saved_xfer = s->cd.xfer;
    char     saved_smpc_path[sizeof(s->smpc_state_path)];
    memcpy(saved_smpc_path, s->smpc_state_path, sizeof(saved_smpc_path));
    uint64_t saved_pad_at = s->pad_at;
    int      saved_npadseq = s->npadseq;
    struct { uint64_t cy; uint8_t lo; uint8_t hi; } saved_padseq[512];
    memcpy(saved_padseq, s->padseq, sizeof(saved_padseq));
    uint8_t  saved_pad1_analog = s->pad1_analog;
    unsigned saved_layer_mask = s->layer_mask;
    int      saved_layer_lock = s->layer_lock;

    memset(s, 0, sizeof(*s));
    s->cd.disc = saved_disc;
    s->cd.iso = saved_iso;
    s->cd.part = saved_part;
    s->cd.part_fad = saved_part_fad;
    s->cd.xfer = saved_xfer;
    memcpy(s->smpc_state_path, saved_smpc_path, sizeof(saved_smpc_path));
    s->pad_at = saved_pad_at;
    s->npadseq = saved_npadseq;
    memcpy(s->padseq, saved_padseq, sizeof(saved_padseq));
    s->pad1_analog = saved_pad1_analog;
    s->layer_mask = saved_layer_mask;
    s->layer_lock = saved_layer_lock;

    pbuf_r r = { buf, 0, hdr.payload_size, 0 };
    pr_sh2(&r, &s->master);
    pr_sh2(&r, &s->slave);
    s->slave_enabled = (int)pr_u32(&r);
    s->slave_entry = pr_u32(&r);
    s->slave_sp = pr_u32(&r);
    s->slave_started = (int)pr_u32(&r);

    pr_bytes(&r, s->wram_l, WRAM_L_SIZE);
    pr_bytes(&r, s->wram_h, WRAM_H_SIZE);
    pr_bytes(&r, s->bios, BIOS_SIZE);
    pr_bytes(&r, s->vdp1_vram, VDP1_VRAM_SZ);
    pr_bytes(&r, s->vdp1_fb[0], VDP1_FB_SZ);
    pr_bytes(&r, s->vdp1_fb[1], VDP1_FB_SZ);
    pr_bytes(&r, s->vdp1_meshfb[0], VDP1_FB_SZ);
    pr_bytes(&r, s->vdp1_meshfb[1], VDP1_FB_SZ);
    pr_bytes(&r, s->vdp2_vram, VDP2_VRAM_SZ);
    pr_bytes(&r, s->cram, CRAM_SIZE);
    pr_bytes(&r, s->sound_ram, SOUND_RAM_SZ);
    pr_bytes(&r, s->bup, BUP_SIZE);

    for (size_t i = 0; i < (0x1000u / 2u); i++) s->scsp_reg[i] = pr_u16(&r);
    for (int i = 0; i < 128; i++) s->dsp.program[i] = pr_u64(&r);
    for (int i = 0; i < 128; i++) s->dsp.temp[i] = (int32_t)pr_u32(&r);
    for (int i = 0; i < 32; i++)  s->dsp.mems[i] = (int32_t)pr_u32(&r);
    for (int i = 0; i < 64; i++)  s->dsp.coef[i] = pr_u16(&r);
    for (int i = 0; i < 32; i++)  s->dsp.madrs[i] = pr_u16(&r);
    for (int i = 0; i < 32; i++)  s->dsp.mixs[i] = (int32_t)pr_u32(&r);
    for (int i = 0; i < 16; i++)  s->dsp.efreg[i] = (int16_t)pr_u16(&r);
    for (int i = 0; i < 2; i++)   s->dsp.exts[i] = (int16_t)pr_u16(&r);
    s->dsp.pc = pr_u32(&r); s->dsp.prog_len = pr_u32(&r);
    s->dsp.sft_reg = pr_u32(&r); s->dsp.frc_reg = pr_u32(&r);
    s->dsp.y_reg = pr_u32(&r); s->dsp.adrs_reg = pr_u32(&r);
    s->dsp.mdec_ct = pr_u32(&r); s->dsp.inputs = (int32_t)pr_u32(&r);
    s->dsp.rw_addr = pr_u32(&r); s->dsp.read_value = pr_u32(&r);
    s->dsp.write_value = pr_u16(&r);
    s->dsp.rbp = pr_u32(&r); s->dsp.rbl = pr_u32(&r);
    s->dsp.mixs_gen = (unsigned)pr_u32(&r); s->dsp.mixs_null = (unsigned)pr_u32(&r);
    s->dsp.read_pending = (int)pr_u32(&r);
    s->dsp.write_pending = (int)pr_u32(&r);
    s->dsp.read_nofl = (int)pr_u32(&r);

    s->scsp_kyonex = (int)pr_u32(&r);
    for (int i = 0; i < 32; i++) {
        scsp_slot *sl = &s->scsp_slot[i];
        sl->active = (int)pr_u32(&r); sl->sa = pr_u32(&r);
        sl->pos = pr_u16(&r); sl->frac = pr_u32(&r);
        sl->env = pr_u32(&r); sl->env_prev = pr_u32(&r);
        sl->phase = (int)pr_u32(&r); sl->reverse = (int)pr_u32(&r);
        sl->crossed = (int)pr_u32(&r); sl->output = (int32_t)pr_u32(&r);
        sl->lfo_cycles = pr_u32(&r); sl->lfo_phase = pr_u8(&r);
    }
    for (int i = 0; i < 64; i++) s->scsp_stack[i] = (int16_t)pr_u16(&r);
    s->scsp_stack_index = (unsigned)pr_u32(&r);
    s->scsp_noise = pr_u32(&r);
    for (int i = 0; i < 8; i++) s->sound_cpu.d[i] = pr_u32(&r);
    for (int i = 0; i < 8; i++) s->sound_cpu.a[i] = pr_u32(&r);
    s->sound_cpu.pc = pr_u32(&r); s->sound_cpu.usp = pr_u32(&r); s->sound_cpu.ssp = pr_u32(&r);
    s->sound_cpu.sr = pr_u16(&r);
    s->sound_cpu.stopped = (int)pr_u32(&r); s->sound_cpu.halted = (int)pr_u32(&r);
    s->sound_cpu.in_exception = (int)pr_u32(&r); s->sound_cpu.stepping = (int)pr_u32(&r);
    s->sound_cpu.cycles = pr_u64(&r);
    s->sound_cpu.irq_level = (int)pr_u32(&r);
    s->sound_cpu.irq_vector = (int)pr_u32(&r);
    s->sound_on = (int)pr_u32(&r);
    s->m68k_acc = pr_u64(&r); s->m68k_target = pr_u64(&r); s->scsp_acc = pr_u64(&r);
    s->sound_deferred = pr_u32(&r);
    pr_bytes(&r, s->cdda, CDDA_RING);
    s->cdda_wp = pr_u32(&r); s->cdda_rp = pr_u32(&r); s->cdda_ready = (int)pr_u32(&r);
    pr_bytes(&r, s->scsp_timer, 3u);
    pr_bytes(&r, s->scsp_timer_reload, 3u);
    s->scsp_sample_ctr = pr_u64(&r);

    for (int i = 0; i < 16; i++)  s->vdp1_reg[i] = pr_u16(&r);
    for (int i = 0; i < 256; i++) s->vdp2_reg[i] = pr_u16(&r);
    for (int i = 0; i < 64; i++)  s->scu_reg[i] = pr_u32(&r);
    for (int i = 0; i < 256; i++) s->scu_dsp.program[i] = pr_u32(&r);
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 64; j++) s->scu_dsp.data[i][j] = pr_u32(&r);
    s->scu_dsp.executing = pr_u8(&r); s->scu_dsp.paused = pr_u8(&r);
    s->scu_dsp.ended = pr_u8(&r); s->scu_dsp.step = pr_u8(&r);
    s->scu_dsp.pc = pr_u8(&r); s->scu_dsp.data_addr = pr_u8(&r);
    s->scu_dsp.sign = pr_u8(&r); s->scu_dsp.zero = pr_u8(&r);
    s->scu_dsp.carry = pr_u8(&r); s->scu_dsp.overflow = pr_u8(&r);
    pr_bytes(&r, s->scu_dsp.ct, 4u);
    s->scu_dsp.inc_ct = pr_u32(&r);
    s->scu_dsp.alu = pr_u64(&r); s->scu_dsp.ac = pr_u64(&r); s->scu_dsp.p = pr_u64(&r);
    s->scu_dsp.rx = (int32_t)pr_u32(&r); s->scu_dsp.ry = (int32_t)pr_u32(&r);
    s->scu_dsp.loop_top = pr_u8(&r); s->scu_dsp.loop_count = pr_u16(&r);
    s->scu_dsp.looping = pr_u8(&r);
    s->scu_dsp.dma_run = pr_u8(&r); s->scu_dsp.dma_to_d0 = pr_u8(&r);
    s->scu_dsp.dma_hold = pr_u8(&r); s->scu_dsp.dma_count = pr_u8(&r);
    s->scu_dsp.dma_src = pr_u8(&r); s->scu_dsp.dma_dst = pr_u8(&r);
    s->scu_dsp.dma_read_addr = pr_u32(&r); s->scu_dsp.dma_write_addr = pr_u32(&r);
    s->scu_dsp.dma_addr_inc = pr_u32(&r); s->scu_dsp.dma_addr_d0 = pr_u32(&r);
    s->scu_dsp.dma_pc = pr_u32(&r); s->scu_dsp.next_instr = pr_u32(&r);
    s->scu_dsp.cycle_spill = pr_u64(&r);

    pr_bytes(&r, s->smpc_reg, sizeof(s->smpc_reg));
    for (int i = 0; i < 0x20; i++) s->cdb_reg[i] = pr_u16(&r);

    s->fb_draw = (int)pr_u32(&r);
    s->vdp1_copr = pr_u32(&r); s->vdp1_lopr = pr_u32(&r);
    s->vdp1_cef = pr_u8(&r); s->vdp1_bef = pr_u8(&r);
    s->vdp1_fbparams = pr_u8(&r); s->vdp1_vblank_erase = pr_u8(&r);
    s->vdp1_ew_val = pr_u16(&r);
    s->vdp1_ew_x1 = pr_u16(&r); s->vdp1_ew_y1 = pr_u16(&r);
    s->vdp1_ew_x3 = pr_u16(&r); s->vdp1_ew_y3 = pr_u16(&r);
    s->vdp1_local_x = (int32_t)pr_u32(&r); s->vdp1_local_y = (int32_t)pr_u32(&r);
    s->vdp1_usr_x0 = (int32_t)pr_u32(&r); s->vdp1_usr_y0 = (int32_t)pr_u32(&r);
    s->vdp1_usr_x1 = (int32_t)pr_u32(&r); s->vdp1_usr_y1 = (int32_t)pr_u32(&r);
    s->vdp1_sys_x1 = (int32_t)pr_u32(&r); s->vdp1_sys_y1 = (int32_t)pr_u32(&r);
    s->vdp1_clip_set = (int)pr_u32(&r);
    s->vdp1_erase_pending = (int)pr_u32(&r);

    vdp1_async_snap v1s;
    memset(&v1s, 0, sizeof(v1s));
    v1s.active = (int)pr_u32(&r);
    v1s.addr = pr_u32(&r); v1s.ret_addr = pr_u32(&r);
    v1s.guard = (int)pr_u32(&r); v1s.wait = pr_u64(&r);
    v1s.local_x = (int32_t)pr_u32(&r); v1s.local_y = (int32_t)pr_u32(&r);
    v1s.sys_x1 = (int32_t)pr_u32(&r); v1s.sys_y1 = (int32_t)pr_u32(&r);
    v1s.usr_x0 = (int32_t)pr_u32(&r); v1s.usr_y0 = (int32_t)pr_u32(&r);
    v1s.usr_x1 = (int32_t)pr_u32(&r); v1s.usr_y1 = (int32_t)pr_u32(&r);
    v1s.commands = pr_u32(&r); v1s.pixels = pr_u32(&r);
    for (int i = 0; i < 16; i++) v1s.typecnt[i] = pr_u32(&r);
    v1s.skipcnt = pr_u32(&r);
    for (int i = 0; i < 16; i++) v1s.typepix[i] = pr_u32(&r);
    v1s.cur_addr = pr_u32(&r);
    v1s.cur_ctrl = pr_u16(&r); v1s.cur_pmod = pr_u16(&r); v1s.cur_colr = pr_u16(&r);
    v1s.cur_srca = pr_u32(&r); v1s.draw_flags = pr_u32(&r);

    s->smpc_busy = pr_u8(&r);
    pr_bytes(&r, s->smem, 4u);
    s->smpc_ste = (int)pr_u32(&r); s->smpc_resd = (int)pr_u32(&r);
    s->area_code = pr_u8(&r); s->clock_352 = (int)pr_u32(&r);
    pr_bytes(&r, s->intback_ireg, sizeof(s->intback_ireg));
    s->ib_active = (int)pr_u32(&r); s->ib_first = (int)pr_u32(&r);
    s->ib_p1md = pr_u8(&r); s->ib_p2md = pr_u8(&r);
    s->pending_smpc_cmd = (int)pr_u32(&r); s->smpc_cmd = pr_u8(&r);
    s->smpc_cmd_due = pr_u64(&r);
    s->pending_ckchg = (int)pr_u32(&r); s->ckchg_cmd = pr_u8(&r);
    s->ckchg_due = pr_u64(&r);
    s->clk = pr_u64(&r); s->line = pr_u32(&r);
    s->vblank_boundary_done = pr_u8(&r);
    s->frames = pr_u64(&r);
    s->scu_ipend = pr_u32(&r);
    s->scu_t0_compare = pr_u16(&r); s->scu_t0_counter = pr_u16(&r);
    s->scu_t1_reload = pr_u16(&r);
    s->scu_t1_mode = pr_u8(&r); s->scu_timer_enable = pr_u8(&r);
    s->hle_active = (int)pr_u32(&r);

    cdblock *cd = &s->cd;
    cd->status = pr_u8(&r); cd->flag = pr_u8(&r); cd->ctrl = pr_u8(&r);
    cd->track = pr_u8(&r); cd->index = pr_u8(&r);
    cd->fad = pr_u32(&r);
    cd->authenticated = (int)pr_u32(&r); cd->ready = (int)pr_u32(&r);
    for (int i = 0; i < 4; i++) cd->cmd_stage[i] = pr_u16(&r);
    cd->dir_first = pr_u32(&r); cd->dir_count = pr_u16(&r);
    cd->boot_delay = (int)pr_u32(&r); cd->auth_delay = (int)pr_u32(&r);
    cd->resp_pending = (int)pr_u32(&r); cd->resp_fresh = (int)pr_u32(&r);
    cd->processing_cmd = (int)pr_u32(&r); cd->cur_filter = pr_u8(&r);
    cd->first_cmd_seen = (int)pr_u32(&r); cd->init_busy = (int)pr_u32(&r);
    cd->last_peri_cy = pr_u64(&r); cd->peri_seq = pr_u32(&r);
    cd->sec_len_get = pr_u16(&r); cd->sec_len_put = pr_u16(&r);
    cd->periodic_count = pr_u64(&r);
    cd->calc_words = pr_u32(&r);
    for (int i = 0; i < CD_NUM_FILTERS; i++) {
        cd->filter[i].start_fad = pr_u32(&r); cd->filter[i].fad_count = pr_u32(&r);
        cd->filter[i].mode = pr_u8(&r); cd->filter[i].file_num = pr_u8(&r);
        cd->filter[i].chan_num = pr_u8(&r);
        cd->filter[i].submode_mask = pr_u8(&r); cd->filter[i].submode_val = pr_u8(&r);
        cd->filter[i].coding_mask = pr_u8(&r); cd->filter[i].coding_val = pr_u8(&r);
        cd->filter[i].pass_out = pr_u8(&r); cd->filter[i].fail_out = pr_u8(&r);
    }
    cd->cd_conn = pr_u32(&r);
    cd->playing = (int)pr_u32(&r); cd->cdda_play = (int)pr_u32(&r);
    cd->play_end_fad = pr_u32(&r); cd->play_want = pr_u32(&r);
    cd->play_repeat = (unsigned)pr_u32(&r); cd->read_speed = (unsigned)pr_u32(&r);
    cd->drive_next = pr_u64(&r); cd->play_rptcnt = (unsigned)pr_u32(&r);
    cd->efls_at_end = (int)pr_u32(&r);
    const uint32_t max_pb = CD_PART_SECTORS * 2048u;
    for (unsigned p = 0; p < CD_NUM_PARTS; p++) {
        uint32_t pb = pr_u32(&r);
        uint32_t ps = pr_u32(&r);
        if (pb > max_pb || ps > CD_PART_SECTORS) { r.err = 1; break; }
        cd->part_bytes[p] = pb;
        cd->part_sectors[p] = ps;
        if (cd->part) {
            if (pb) pr_bytes(&r, cd->part[p], pb);
            if (pb < max_pb) memset(cd->part[p] + pb, 0, max_pb - pb);
        } else {
            r.pos += pb;
        }
        if (cd->part_fad) {
            for (uint32_t k = 0; k < ps; k++) cd->part_fad[p][k] = pr_u32(&r);
            if (ps < CD_PART_SECTORS)
                memset(cd->part_fad[p] + ps, 0, (CD_PART_SECTORS - ps) * sizeof(uint32_t));
        } else {
            r.pos += (size_t)ps * 4u;
        }
    }
    uint32_t xb = pr_u32(&r), xp = pr_u32(&r);
    cd->xfer_type = pr_u8(&r);
    if (xb > max_pb || xp > xb) {
        r.err = 1;
    } else {
        cd->xfer_size = xb;
        cd->xfer_pos = xp;
        if (cd->xfer) {
            if (xb) pr_bytes(&r, cd->xfer, xb);
            if (xb < max_pb) memset(cd->xfer + xb, 0, max_pb - xb);
        } else {
            r.pos += xb;
        }
    }

    free(buf);
    if (r.err || r.pos != hdr.payload_size) {
        set_err(error, error_size, "portable save payload parse error");
        return 0;
    }

    s->master.sys = s;
    s->master.fault = NULL;
    s->master.if_page = NULL;
    s->master.if_tag = 1u;
    s->slave.sys = s;
    s->slave.fault = NULL;
    s->slave.if_page = NULL;
    s->slave.if_tag = 1u;
    s->sound_cpu.sys = s;
    m68k_notify_ext(&s->sound_cpu);
    memset(s->aot_wram_h_state, 0, sizeof(s->aot_wram_h_state));
    memset(s->aot_wram_l_state, 0, sizeof(s->aot_wram_l_state));
    s->cur = hdr.cur_is_slave ? &s->slave : &s->master;
    s->pad1_x = s->pad1_y = 128;
    s->vdp2_vram_epoch++;
    vdp2_mark_dirty_all();
    vdp1_mark_vram_dirty_all();
    s->cram_epoch++;
#ifdef __3DS__
    vdp1_3ds_sync_from_struct(s);
#endif
    vdp1_state_load(s, &v1s);
    return 1;
}
