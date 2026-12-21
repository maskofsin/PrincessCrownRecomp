# PrincessCrownRecomp — New Nintendo 3DS / New 2DS LL Port

Target hardware: **New Nintendo 3DS / New 3DS XL / New 2DS LL** (ARM11 MPCore @ 804 MHz + L2 cache, 256 MB FCRAM, PICA200 GPU, `dspfirm.cdc` NDSP audio).

> **Status — Not Completely Tested:** This port is experimental and has only undergone short hardware tests (not a full playthrough). Performance is close to 100% speed in small tests on New 2DS LL, but heavier scenes and untested areas/bosses may still have drops or bugs.

> **No copyrighted files are included.** You must supply your own legally dumped Sega Saturn BIOS and Princess Crown CUE/BIN disc image, and generate the local AOT C shards from your own disc before building `.3dsx`. See [PRINCESS_CROWN.md](PRINCESS_CROWN.md) and [LEGAL.md](LEGAL.md).

## Prerequisites

1. Build the host CLI (`.\build.ps1`) and configure your local `games/princess_crown/game.toml` following [PRINCESS_CROWN.md](PRINCESS_CROWN.md).
2. Install **devkitPro** from the official installer:
   <https://github.com/devkitPro/installer/releases>
   - Select **3DS Development** (installs `devkitARM`, `libctru`, `citro2d`, `citro3d`, `3dstools`, by default under `C:\devkitPro`).
3. Ensure your New 3DS / New 2DS LL has CFW (e.g., Luma3DS), Homebrew Launcher, and a dumped `sdmc:/3ds/dspfirm.cdc` for NDSP audio.

## Building

First emit the 3DS fast-block AOT C shards locally from your own disc into the ignored `games/princess_crown/gen_3ds/` folder:

```powershell
$env:SATURN_AOT_FAST_BLOCKS = '1'
.\recompiler\saturnrecomp.exe emit .\games\princess_crown\game.toml .\games\princess_crown\gen_3ds
Remove-Item Env:\SATURN_AOT_FAST_BLOCKS
```

Then cross-compile and pack `out/3ds/PrincessCrownRecomp.3dsx`:

```powershell
# Recommended: all 38 AOT modules (pcrown:main at -O2 + all 37 enemy/boss overlays at -Os)
.\tools\build_3ds.ps1 -AotMode all -AotOpt -O2 -OverlayOpt -Os -AotJobs 6

# Alternative: main executable AOT only (smaller .3dsx)
.\tools\build_3ds.ps1

# Optional: interpreter-only baseline to benchmark AOT speedup on hardware
.\tools\build_3ds.ps1 -AotMode none
```

Output: `out/3ds/PrincessCrownRecomp.3dsx`.

### Optional: Export portable `fastboot_3ds.bin` (skip Saturn BIOS IPL on 3DS)

You can run the Saturn BIOS IPL once on PC and export an architecture-independent post-BIOS snapshot (`out/3ds/fastboot_3ds.bin`) so the 3DS boots directly to the game in `< 0.5 s`:

```powershell
gcc -O2 -Irunner/include -Irecompiler/include -Iexternal/sh2-recomp-core/common `
  tools/export_fastboot_3ds.c runner/src/bus.c runner/src/scu_dsp.c runner/src/sh2_interp.c `
  runner/src/sh2_aot.c runner/src/bios.c runner/src/cdblock.c runner/src/vdp1.c `
  runner/src/debugview.c runner/src/vdp2.c runner/src/m68k.c runner/src/m68k_bus.c `
  runner/src/scsp.c runner/src/scsp_dsp.c runner/src/sound.c runner/src/png.c `
  runner/src/smpc.c runner/src/savestate.c runner/src/runtime_settings.c `
  recompiler/src/disc.c recompiler/src/game_config.c external/sh2-recomp-core/common/sh2_decoder.c `
  -lm -o out/3ds/export_fastboot_3ds.exe
.\out\3ds\export_fastboot_3ds.exe .\games\princess_crown\game.toml .\out\3ds\fastboot_3ds.bin
```

## Deploying to Your MicroSD

Insert your 3DS / 2DS LL microSD (e.g., `E:`) and run:

```powershell
.\tools\deploy_3ds_sd.ps1 -SdDrive E:
```

`deploy_3ds_sd.ps1` reads your local `bios` and `disc` paths directly from `games/princess_crown/game.toml`, copies the `.3dsx`, BIOS, CUE/BIN tracks, and optional `fastboot_3ds.bin`, and writes a 3DS-relative `game.toml` onto `sdmc:/3ds/PrincessCrownRecomp/`.

On subsequent rebuilds (when the disc is already on the SD card), pass `-SkipDisc`, or push over Wi-Fi via `ftpd`:

```powershell
.\tools\deploy_3ds_sd.ps1 -SdDrive E: -SkipDisc
# or over Wi-Fi with ftpd open on the 3DS / 2DS LL:
.\tools\deploy_3ds_ftp.ps1 -HostIp <3DS_IP> -Port 5000
```

Then launch **Homebrew Launcher** on your console and open **PrincessCrownRecomp**. If `fastboot_3ds.bin` is present beside `game.toml`, the Saturn BIOS IPL is skipped automatically in `< 0.5 s`.

## Controls (New 3DS / New 2DS LL)

| 3DS / 2DS LL | Saturn | Princess Crown Action |
|---|---|---|
| D-Pad / Circle Pad | D-Pad | Move |
| `B` | `C` | Attack / Confirm |
| `A` | `B` | Guard / Cancel |
| `Y` | `A` | Item Wheel |
| `X` | `Y` | Special / Y |
| `L` / `R` | `L` / `R` | Map / Bags / Transform |
| `ZL` / `ZR` | `X` / `Z` | X / Z |
| `START` | `Start` | Pause / Menu |

### Live Hotkeys (Hold `SELECT` + ...)
- **`SELECT` + D-Pad Up:** Cycle Frame Skip (`0` / `1` / `2`)
- **`SELECT` + D-Pad Down:** Cycle Sound Mode (`22k` / `OFF` / `DSP` / `44k`)
- **`SELECT` + `A`:** Toggle Detailed Profiler (`M/S/V1/SND`, default `OFF` for max speed)
- **`SELECT` + `B`:** Cycle SH-2 Slice (`128` / `256` / `512`)
- **`SELECT` + D-Pad Left:** Cycle Aspect (`4:3` / `Wide` / `Full 400×240`)
- **`SELECT` + D-Pad Right:** Cycle Core Mode (`4CORE`/`C2+1` Multi-Core / `C2` Core 2 Emu + Core 0 VDP2 / `1C` Single-Core)
- **`SELECT` + `X`:** Toggle Texture Filter (`Linear` / `Nearest`)
- **`SELECT` + `Y`:** Cycle Frame Pacing (`60Hz` Exact 59.826 Hz Smooth Cap / `VSync` / `Uncapped`)
- **`SELECT` + `R` / `L`:** Quick Save / Load State (`state0.sav`)
- **`SELECT` + `START`:** Save Backup RAM (`bup.bin`) & Exit

### New 3DS / New 2DS LL Hardware Architecture (`v15`)
- **4-Core preemptive dynamic pipeline (`4CORE`):** Core 2 runs SH-2/SCSP/M68K/CDB emulation (`saturn_run_field`). **Core 3 is a preemptive dual-role worker**: it wakes immediately at V-Blank to steal Frame N VDP2 scanlines alongside Core 0 + Core 1, preempts in `< 0.15 ms` when Core 2 kicks Frame N+1 VDP1 (releasing VDP2 state first so Core 0 never blocks on VDP1), executes VDP1 erase + rasterization from a 4 KB dirty-page snapshot in `snap->vdp1_vram` (zero extra RAM), and resumes stealing any leftover VDP2 rows once VDP1 completes. Core 0 + Core 1 + Core 3 render native RGB565 VDP2 directly into double-buffered VRAM textures (`saturnTex[2]`). Falls back gracefully to `C2+1` if Core 3 is unavailable.
- **Zero-copy VDP1 triple-buffering:** Snapshotting Frame N passes an immutable display-bank pointer to Core 0/1/3; Core 2/3 detaches on full-screen erase in O(1) (copy-on-write for partial erases / direct bus writes) with zero extra RAM.
- **VDP2 optimizations:** Multi-frame RGB565 pre-sprite background cache keyed on incremental 4 KB VRAM page hashes + **per-bank CRAM hashing** (only hashing the 64-entry CRAM banks actually referenced by BG layers, so sprite-only palette animations never invalidate static backgrounds), **fused zero-copy single-pass `bg565_use` compositor** (reads `g_bg565` directly to `out565`, eliminating 1.29 MB/frame of stack `memcpy` traffic), per-frame color-offset RGB565 LUTs, vertical pattern-name row cache (`tc[n]`) enabled for line-scroll `NBG0` (`SCRCTL=0002`) and arbitrary vertical zoom, SWAR 4bpp/8bpp opaque-tile fast paths, outlined cold helpers for ARM11 L1 I-cache, and PC-only `.bss` excluded on 3DS.
- **Core 2 emulation, AOT & audio:** **All 38 Princess Crown AOT modules** linked (`pcrown:main` at `-O2` + all 37 enemy/boss WRAM-L overlays at `-Os`), connected-component local scalar register codegen (`SATURN_AOT_FAST_BLOCKS=1`), 8-bit/signed-16-bit Hitachi SHC jump-table discovery (`__ashlsi3`/`__lshrsi3`), per-block MMIO store continuation labels, **L1-resident M68K fast-path loop inside `m68k_run`** (`~3.0 KB`, covering the ~76% hottest SDDRVS opcodes) with shrunk L1-resident `step()` (`15.2 KB < 16 KB` ARM11 L1 I-cache) and false-snapshot suppression on `RTS`/`BSR`/`DBF`, 32-pair batched SCSP with fast paths for 100% of active voices, zero-division CD-DA ring & `memcpy` sector push, O(1) Slave SH-2 `FTCSR` idle-wait skip, phase-locked 59.826 Hz pacing matching Saturn NTSC audio & 3DS 59.83 Hz top LCD, and 2×512-frame NDSP audio pre-buffer cushion.

*(Hold **`L` + `R`** on app launch to bypass `fastboot_3ds.bin` / `fastboot_3ds.sav` and watch the full Saturn BIOS boot.)*
