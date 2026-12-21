/* savestate.c unit test: full round-trip, pointer rebinding, AOT/CD/VDP1
 * preservation, CRC32 corruption rejection, and game-hash mismatch rejection. */
#include "saturn.h"
#include "savestate.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

static unsigned checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

int main(void)
{
    char path[160], err[256] = {0};
#ifdef _WIN32
    unsigned long pid = GetCurrentProcessId();
#else
    unsigned long pid = 12345;
#endif
    snprintf(path, sizeof(path), "out/savestate-test-%lu.sav", pid);
    remove(path);

    saturn *s = (saturn *)calloc(1, sizeof(*s));
    CHECK(s != NULL);
    if (!s) return 1;

    saturn_init(s);
    cdb_init(s, (void *)(uintptr_t)0x1111, (void *)(uintptr_t)0x2222);

    /* Populate representative guest state across CPU, WRAM, VRAM, BUP, CD, AOT. */
    s->master.pc = 0x06012344u;
    s->master.r[0] = 0xDEADBEEFu;
    s->master.r[15] = 0x060FFFC0u;
    s->master.cycles = 987654321ULL;
    s->slave.pc = 0x0600E0BEu;
    s->slave_enabled = 1;
    s->cur = &s->slave;
    s->frames = 2048;
    s->clk = 1234567890ULL;
    s->wram_h[0x4000] = 0x5Au;
    s->wram_l[0xF4000] = 0xA5u;
    s->vdp1_fb[0][100] = 0x80u;
    s->vdp1_fb[0][101] = 0x1Fu;
    s->vdp1_meshfb[1][200] = 0x99u;
    s->bup[129] = 0x42u;
    s->bup_dirty = 1;
    s->sound_cpu.pc = 0x00001234u;
    s->sound_cpu.d[3] = 0xCAFEBABEu;
    s->aot_wram_h_state[64] = 1;
    s->aot_wram_l_state[3840] = 2;
    strcpy(s->smpc_state_path, "games/test/smpc.bin");
    s->npadseq = 1;
    s->padseq[0].cy = 500; s->padseq[0].lo = 0x08;

    /* Populate active CD partition + xfer buffers. */
    s->cd.part_sectors[2] = 2;
    s->cd.part_bytes[2] = 4096;
    s->cd.part[2][0] = 0x12u;
    s->cd.part[2][4095] = 0x34u;
    s->cd.part_fad[2][0] = 1500;
    s->cd.part_fad[2][1] = 1501;
    s->cd.xfer_size = 512;
    s->cd.xfer_pos = 128;
    s->cd.xfer[0] = 0x77u;
    s->cd.xfer[511] = 0x88u;

    /* Populate VDP1 async snapshot state. */
    vdp1_async_snap snap_in;
    memset(&snap_in, 0, sizeof(snap_in));
    snap_in.active = 1;
    snap_in.addr = 0x1240;
    snap_in.ret_addr = 0x1260;
    snap_in.guard = 17;
    snap_in.wait = 256;
    snap_in.local_x = -12;
    snap_in.local_y = 34;
    snap_in.sys_x1 = 319;
    snap_in.sys_y1 = 223;
    vdp1_state_load(s, &snap_in);

    uint32_t ghash = savestate_game_hash("Princess Crown");
    CHECK(savestate_save(s, path, ghash, err, sizeof(err)));

    /* Clobber guest state and change host pointers to verify preservation & restore. */
    s->master.pc = 0x00000000u;
    s->master.r[0] = 0u;
    s->slave.pc = 0u;
    s->cur = &s->master;
    s->frames = 99999;
    s->wram_h[0x4000] = 0x00u;
    s->wram_l[0xF4000] = 0x00u;
    s->vdp1_fb[0][100] = 0u;
    s->sound_cpu.d[3] = 0u;
    s->aot_wram_h_state[64] = 9;
    s->aot_wram_l_state[3840] = 9;
    s->snd_wp = 4096; s->snd_rp = 100;
    s->pad1_lo = 0xFF;
    s->cd.part[2][0] = 0; s->cd.part[2][4095] = 0;
    s->cd.part_fad[2][1] = 0;
    s->cd.xfer[0] = 0; s->cd.xfer[511] = 0;
    vdp1_async_snap zero_snap;
    memset(&zero_snap, 0, sizeof(zero_snap));
    vdp1_state_load(s, &zero_snap);

    /* Wrong game hash must be rejected without mutating live state. */
    CHECK(!savestate_load(s, path, savestate_game_hash("Other Game"), err, sizeof(err)));
    CHECK(s->frames == 99999);

    /* Valid load must restore every guest field, rebind pointers, and clear AOT/audio. */
    void *orig_part = s->cd.part;
    void *orig_fad  = s->cd.part_fad;
    void *orig_xfer = s->cd.xfer;
    CHECK(savestate_load(s, path, ghash, err, sizeof(err)));
    CHECK(s->master.pc == 0x06012344u && s->master.r[0] == 0xDEADBEEFu);
    CHECK(s->slave.pc == 0x0600E0BEu && s->cur == &s->slave);
    CHECK(s->master.sys == s && s->slave.sys == s && s->sound_cpu.sys == s);
    CHECK(s->master.if_page == NULL && s->master.if_tag == 1u);
    CHECK(s->slave.if_page == NULL && s->slave.if_tag == 1u);
    CHECK(s->frames == 2048 && s->clk == 1234567890ULL);
    CHECK(s->wram_h[0x4000] == 0x5Au && s->wram_l[0xF4000] == 0xA5u);
    CHECK(s->vdp1_fb[0][100] == 0x80u && s->vdp1_fb[0][101] == 0x1Fu && s->vdp1_meshfb[1][200] == 0x99u);
    CHECK(s->bup[129] == 0x42u && s->bup_dirty == 0);
    CHECK(s->sound_cpu.pc == 0x00001234u && s->sound_cpu.d[3] == 0xCAFEBABEu);
    CHECK(s->aot_wram_h_state[64] == 0 && s->aot_wram_l_state[3840] == 0);
    CHECK(s->snd_wp == 0 && s->snd_rp == 0 && s->pad1_lo == 0);
    CHECK(s->cd.disc == (void *)(uintptr_t)0x1111 && s->cd.iso == (void *)(uintptr_t)0x2222);
    CHECK(s->cd.part == orig_part && s->cd.part_fad == orig_fad && s->cd.xfer == orig_xfer);
    CHECK(s->cd.part_bytes[2] == 4096 && s->cd.part[2][0] == 0x12u && s->cd.part[2][4095] == 0x34u);
    CHECK(s->cd.part_sectors[2] == 2 && s->cd.part_fad[2][0] == 1500 && s->cd.part_fad[2][1] == 1501);
    CHECK(s->cd.xfer_size == 512 && s->cd.xfer_pos == 128 && s->cd.xfer[0] == 0x77u && s->cd.xfer[511] == 0x88u);
    CHECK(strcmp(s->smpc_state_path, "games/test/smpc.bin") == 0);
    CHECK(s->npadseq == 1 && s->padseq[0].cy == 500 && s->padseq[0].lo == 0x08);

    vdp1_async_snap snap_out;
    vdp1_state_save(s, &snap_out);
    CHECK(snap_out.active == 1 && snap_out.addr == 0x1240 && snap_out.ret_addr == 0x1260);
    CHECK(snap_out.guard == 17 && snap_out.wait == 256 && snap_out.local_x == -12 && snap_out.local_y == 34);

    /* Corrupt 1 byte inside payload and confirm CRC32 rejects cleanly without mutating state. */
    FILE *cf = fopen(path, "r+b");
    CHECK(cf != NULL);
    if (cf) {
        CHECK(fseek(cf, 256, SEEK_SET) == 0);
        int ch = fgetc(cf);
        CHECK(ch != EOF);
        CHECK(fseek(cf, 256, SEEK_SET) == 0);
        CHECK(fputc((ch ^ 0xFF) & 0xFF, cf) != EOF);
        fclose(cf);
    }
    s->frames = 7777;
    CHECK(!savestate_load(s, path, ghash, err, sizeof(err)));
    CHECK(s->frames == 7777);

    /* Missing file rejected cleanly. */
    CHECK(!savestate_load(s, "out/no-such-state-file.sav", ghash, err, sizeof(err)));

    remove(path);
    free(s->cd.part);
    free(s->cd.part_fad);
    free(s->cd.xfer);
    free(s);
    printf("savestate: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
