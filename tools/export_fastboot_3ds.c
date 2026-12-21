/* export_fastboot_3ds.c — Export a portable architecture-independent post-BIOS
 * fastboot snapshot (x86-64 -> 3DS ARM32) and run a short in-game verification
 * & VDP2/CPU telemetry check.
 */
#include "saturn.h"
#include "savestate.h"
#include "sh2_aot.h"
#include "disc.h"
#include "game_config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int  bios_rom_load(saturn *s, const char *path, char *err, size_t errsz);
void bios_reset_vector(saturn *s, uint32_t *pc, uint32_t *sp);

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: export_fastboot_3ds <game.toml> <out_fastboot_3ds.bin> [verify_fields]\n");
        return 2;
    }
    const char *toml = argv[1];
    const char *out_path = argv[2];
    int verify_fields = (argc >= 4) ? atoi(argv[3]) : 180;

    game_config *g = (game_config *)calloc(1, sizeof(*g));
    disc *d = (disc *)calloc(1, sizeof(*d));
    iso_fs *fs = (iso_fs *)calloc(1, sizeof(*fs));
    saturn *s = (saturn *)calloc(1, sizeof(*s));
    if (!g || !d || !fs || !s) return 1;

    if (gc_load(g, toml) != 0) { fprintf(stderr, "gc_load: %s\n", g->err); return 1; }
    if (disc_open(d, g->disc) != 0) { fprintf(stderr, "disc_open: %s\n", d->err); return 1; }
    saturn_ip ip;
    if (ip_read(d, &ip) != 0) { fprintf(stderr, "ip_read failed\n"); return 1; }
    if (iso_read(d, fs) != 0) { fprintf(stderr, "iso_read: %s\n", d->err); return 1; }

    const iso_entry *first_read = NULL;
    uint32_t load_addr = 0, entry = 0, sp = 0;
    for (int i = 0; i < g->nmodules && !first_read; i++) {
        if (!g->modules[i].is_first_read) continue;
        for (int j = 0; j < fs->nentries; j++) {
            if (!fs->entries[j].is_dir && strcmp(fs->entries[j].path, g->modules[i].file) == 0) {
                first_read = &fs->entries[j];
                load_addr = g->modules[i].load_addr ? g->modules[i].load_addr : ip.first_read_addr;
                entry = g->modules[i].entry ? g->modules[i].entry : load_addr;
                break;
            }
        }
    }
    if (!first_read) { fprintf(stderr, "no first_read\n"); return 1; }

    size_t image_size = 0;
    void *image = iso_extract(d, first_read, &image_size);
    if (!image) { fprintf(stderr, "iso_extract failed\n"); return 1; }

    saturn_init(s);
    s->area_code = saturn_area_from_ip(ip.area);
    cdb_init(s, d, fs);

    char state_dir[512] = {0};
    {
        const char *sl = strrchr(toml, '/');
        const char *bs = strrchr(toml, '\\');
        const char *cut = sl > bs ? sl : bs;
        if (cut) {
            size_t n = (size_t)(cut - toml) + 1;
            if (n < sizeof(state_dir) - 32) { memcpy(state_dir, toml, n); state_dir[n] = 0; }
        }
        snprintf(s->smpc_state_path, sizeof(s->smpc_state_path), "%ssmpc.bin", state_dir);
    }
    s->smem[3] = 1;
    s->smpc_ste = 1;
    smpc_persist_load(s);

    char err[256] = {0};
    if (!g->bios[0] || bios_rom_load(s, g->bios, err, sizeof(err)) != 0) {
        fprintf(stderr, "bios_rom_load: %s\n", err);
        return 1;
    }
    bios_reset_vector(s, &entry, &sp);
    sh2_reset(&s->master, s, 0, entry, sp);

    uint8_t first_read_sig[256] = {0};
    size_t sig_len = image_size < sizeof(first_read_sig) ? image_size : sizeof(first_read_sig);
    memcpy(first_read_sig, image, sig_len);
    uint32_t game_hash = savestate_game_hash(g->name[0] ? g->name : ip.product_no);
    uint32_t fb_hash = game_hash ^ 0x46425431u; /* "FBT1" */
    for (size_t i = 0; i < BIOS_SIZE; i += 64) { fb_hash ^= s->bios[i]; fb_hash *= 16777619u; }
    for (size_t i = 0; i < sig_len; i++) { fb_hash ^= first_read_sig[i]; fb_hash *= 16777619u; }
    fb_hash ^= load_addr; fb_hash *= 16777619u;
    fb_hash ^= (uint32_t)image_size; fb_hash *= 16777619u;
    free(image);

    char native_fb[560];
    snprintf(native_fb, sizeof(native_fb), "%sfastboot.sav", state_dir);
    int loaded = savestate_load(s, native_fb, fb_hash, err, sizeof(err));
    if (loaded) {
        printf("Loaded existing %s (PC=%08X, field=%llu)\n",
               native_fb, s->master.pc, (unsigned long long)s->frames);
    } else {
        printf("Could not load %s (%s); running BIOS IPL to 1st-read...\n", native_fb, err);
        int reached = 0;
        for (unsigned f = 0; f < 1200 && !s->master.halted; f++) {
            saturn_run_field(s);
            if (s->master.pc >= load_addr && s->master.pc < load_addr + (uint32_t)image_size) {
                size_t m = 0;
                while (m < sig_len && bus_r8(s, load_addr + (uint32_t)m) == first_read_sig[m]) m++;
                if (m == sig_len) { reached = 1; break; }
            }
        }
        if (!reached) { fprintf(stderr, "BIOS never reached 1st-read (PC=%08X)\n", s->master.pc); return 1; }
        printf("BIOS reached 1st-read at field %llu (PC=%08X)\n", (unsigned long long)s->frames, s->master.pc);
    }

    if (!savestate_save_portable(s, out_path, fb_hash, err, sizeof(err))) {
        fprintf(stderr, "savestate_save_portable failed: %s\n", err);
        return 1;
    }
    printf("Exported portable snapshot -> %s (hash=0x%08X)\n", out_path, fb_hash);

    /* Round-trip verify on a fresh saturn instance */
    saturn *s2 = (saturn *)calloc(1, sizeof(*s2));
    saturn_init(s2);
    cdb_init(s2, d, fs);
    if (!savestate_load_portable(s2, out_path, fb_hash, err, sizeof(err))) {
        fprintf(stderr, "round-trip load failed: %s\n", err);
        return 1;
    }
    printf("Round-trip load OK! Master PC=%08X Slave PC=%08X started=%d\n",
           s2->master.pc, s2->slave.pc, s2->slave_started);

    uint32_t *fb = (uint32_t *)calloc(704 * 512, sizeof(uint32_t));
    s2->prof_master = s2->prof_slave = s2->prof_vdp1 = s2->prof_other = 0;
    s2->aot_retired = s2->fastpath_hits = s2->slowpath_hits = 0;
    s2->vdp1_lists = s2->vdp1_commands = s2->vdp1_pixels = 0;
    for (int f = 0; f < verify_fields && !s2->master.halted; f++) {
        saturn_run_field(s2);
        if (f == 30 || f == 90 || f == verify_fields - 1) {
            int w = 320, h = 224;
            vdp2_display_size(s2, &w, &h);
            vdp2_render(s2, fb, w, h, 1);
            uint32_t nonblack = 0, crc = 2166136261u;
            for (int k = 0; k < w * h; k++) {
                if ((fb[k] & 0xFFFFFFu) != 0) nonblack++;
                crc ^= fb[k]; crc *= 16777619u;
            }
            printf("[f+%3d] %dx%d nonblack=%u/%u hash=%08X mpc=%08X spc=%08X TVMD=%04X BGON=%04X "
                   "CHCTLA=%04X CHCTLB=%04X CCCTL=%04X WCTLA=%04X WCTLB=%04X WCTLC=%04X "
                   "PRINA=%04X PRINB=%04X PRIR=%04X SPCTL=%04X SFPRMD=%04X CLOFEN=%04X "
                   "MZCTL=%04X SCRCTL=%04X RPMODE=%04X KTCTL=%04X\n",
                   f, w, h, nonblack, (unsigned)(w * h), crc,
                   s2->master.pc, s2->slave.pc,
                   s2->vdp2_reg[0x00>>1], s2->vdp2_reg[0x20>>1],
                   s2->vdp2_reg[0x28>>1], s2->vdp2_reg[0x2A>>1],
                   s2->vdp2_reg[0xEC>>1],
                   s2->vdp2_reg[0xD0>>1], s2->vdp2_reg[0xD2>>1], s2->vdp2_reg[0xD4>>1],
                   s2->vdp2_reg[0xF8>>1], s2->vdp2_reg[0xFA>>1], s2->vdp2_reg[0xFC>>1],
                   s2->vdp2_reg[0xE0>>1], s2->vdp2_reg[0xEA>>1], s2->vdp2_reg[0x110>>1],
                   s2->vdp2_reg[0x22>>1], s2->vdp2_reg[0x9A>>1],
                   s2->vdp2_reg[0xB0>>1], s2->vdp2_reg[0xB4>>1]);
            if (f == verify_fields - 1) {
                for (int r = 0; r < 200; r++) {
                    s2->vdp2_vram_epoch++;
                    vdp2_render(s2, fb, w, h, 1);
                }
            }
        }
    }
    uint64_t tot = s2->prof_master + s2->prof_slave + s2->prof_vdp1 + s2->prof_other;
    printf("In-game %d fields: halted=%d VDP1 lists=%llu cmds=%llu pix=%llu\n",
           verify_fields, s2->master.halted,
           (unsigned long long)s2->vdp1_lists,
           (unsigned long long)s2->vdp1_commands,
           (unsigned long long)s2->vdp1_pixels);
    sh2_aot_report(s2, stdout);
    if (tot) {
        printf("In-game prof: master %.1f%% | slave %.1f%% | vdp1 %.1f%% | snd/cd %.1f%%\n",
               100.0 * s2->prof_master / tot,
               100.0 * s2->prof_slave / tot,
               100.0 * s2->prof_vdp1 / tot,
               100.0 * s2->prof_other / tot);
    }
    free(fb);
    free(s2);
    disc_close(d);
    iso_free(fs);
    free(s); free(fs); free(d); free(g);
    return 0;
}
