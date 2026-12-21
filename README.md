# PrincessCrownRecomp (New Nintendo 3DS / New 2DS LL)

An experimental **Sega Saturn ahead-of-time (AOT) static recompilation port of *Princess Crown* for New Nintendo 3DS / New 3DS XL / New 2DS LL** (with a Windows PC AOT build included), built on top of **[SaturnRecomp](https://github.com/sonsegajp/SaturnRecomp)**.

> **Status — Experimental / Not Completely Tested**
> This port is a work in progress and has **not** been tested through a full playthrough. In short hardware tests on a New Nintendo 2DS LL, performance reaches **nearly 100% speed**, though heavier scenes, untested late-game areas, bosses, and audio edge cases may still dip or show bugs.

> **No Copyrighted Files Included**
> This repository distributes **source code and documentation only**. It contains **no** Sega Saturn BIOS, disc image, extracted executable, generated AOT C code, savestate, audio track, or game assets. You must supply your own legally dumped Saturn BIOS and *Princess Crown* multi-track CUE/BIN disc image, and generate the AOT C shards locally from your own disc. See [docs/LEGAL.md](docs/LEGAL.md).

---

## Credits & Upstream Attribution

- **Built on [SaturnRecomp](https://github.com/sonsegajp/SaturnRecomp)** — The core clean-room Sega Saturn runtime (SH-2 decoder/interpreter, VDP1/VDP2 renderers, MC68000, SCSP/DSP, CD-Block, SMPC, disc/ISO9660/TOML tooling, Windows SDL2/Vulkan runner, launcher, and test suite) originates from upstream **SaturnRecomp**. Huge credit to `sonsegajp` and its contributors for making this port possible.
- **3DS Homebrew Toolchain** — Powered by [devkitPro](https://devkitpro.org/) (`devkitARM`, `libctru`, `citro3d`, `citro2d`, `3dstools`).
- *Sega Saturn* is a trademark of SEGA. *Princess Crown* is a trademark of ATLUS / SEGA. Nintendo 3DS / 2DS are trademarks of Nintendo. This project is an independent fan/research effort and is not affiliated with or endorsed by any trademark holder.

---

## What This Port Adds (New 3DS / New 2DS LL — `v15`)

- **SH-2 AOT Static Recompiler (`saturnrecomp emit`)** — Recompiles all **38 *Princess Crown* SH-2 modules** (`/0.BIN` main executable at `-O2` + all 37 enemy/boss Low-WRAM overlays at `-Os`) into C shards with connected-component local scalar register caching (`SATURN_AOT_FAST_BLOCKS=1`), 8-bit/16-bit Hitachi SHC jump-table discovery, and MMIO store continuations.
- **4-Core Preemptive Dynamic Pipeline (`4CORE`)** — Targets New 3DS / New 2DS LL's 804 MHz ARM11 MPCore + 2 MB L2 cache:
  - **Core 2:** Dedicated SH-2 / M68K / SCSP / CD-Block emulation (`saturn_run_field`).
  - **Core 3 (Preemptive Dual-Role):** Wakes at V-Blank to steal Frame N VDP2 scanlines alongside Cores 0+1, preempts in `< 0.15 ms` when Core 2 kicks Frame N+1 async VDP1 (releasing VDP2 state first so Core 0 never stalls on VDP1), executes VDP1 erase + rasterization from a 4 KB dirty-page snapshot in `snap->vdp1_vram` (zero extra RAM), and resumes stealing leftover VDP2 rows once VDP1 finishes.
  - **Core 0 + Core 1:** Lock-free work-stealing native RGB565 VDP2 rendering directly into double-buffered PICA200 VRAM textures (`citro3d`/`citro2d`).
- **Zero-Copy VDP1 Triple-Buffering & VDP2 Optimizations** — Immutable display-bank handoff with O(1) erase detach, per-bank CRAM hashing for the multi-frame RGB565 background cache (sprite-only palette animations don't invalidate static backgrounds), fused zero-copy single-pass BG+sprite compositor, per-frame color-offset LUTs, and line-scroll tile-row caching.
- **Sound & Timing** — L1-resident ARM11 M68K fast-path loop inside `m68k_run` (`~3 KB`) with shrunk L1-resident `step()` (`< 16 KB`), 32-pair batched SCSP mixer with NDSP audio output (`dspfirm.cdc`), zero-division CD-DA ring streaming, O(1) Slave SH-2 `FTCSR` wait folding, and phase-locked 59.826 Hz pacing matching the Saturn NTSC field clock and 3DS top LCD.
- **Portable Fast-Boot Snapshots** — Architecture-independent post-BIOS snapshot export (`fastboot_3ds.bin`) to skip the Saturn BIOS IPL sequence on 3DS in `< 0.5 s` (hold `L + R` at launch to watch the full BIOS boot).

---

## Quick Start (New 3DS / New 2DS LL)

Full step-by-step instructions (including the declarative 38-module `game.toml` template) are in [docs/PRINCESS_CROWN.md](docs/PRINCESS_CROWN.md) and [docs/3DS_PORT.md](docs/3DS_PORT.md).

### Prerequisites
- **Host PC:** 64-bit Windows, PowerShell 5.1+, MSYS2 MinGW-w64 GCC, SDL2, and Vulkan headers (for building `saturnrecomp.exe` and optional PC runner).
- **3DS Toolchain:** [devkitPro](https://github.com/devkitPro/installer/releases) with **3DS Development** (`devkitARM`, `libctru`, `citro3d`, `citro2d`, `3dstools`).
- **Hardware:** New Nintendo 3DS / New 3DS XL / New 2DS LL with CFW (e.g., Luma3DS), Homebrew Launcher, and `sdmc:/3ds/dspfirm.cdc` dumped for audio. *(Old 3DS/2DS hardware is not targeted.)*
- **Your own legal dumps:** A 512 KiB Japanese Saturn BIOS dump (`bios/`) and your multi-track *Princess Crown* CUE/BIN dump (`discs/princess_crown/`).

### Build & Deploy

```powershell
# 1. Build the host CLI & run tests
.\build.ps1
.\tests\run_all.ps1

# 2. Create your local ignored games\princess_crown\game.toml
#    (copy the declarative 38-module template from docs/PRINCESS_CROWN.md)
.\recompiler\saturnrecomp.exe modules .\games\princess_crown\game.toml

# 3. Emit 3DS fast-block AOT C shards locally from your own disc
$env:SATURN_AOT_FAST_BLOCKS = '1'
.\recompiler\saturnrecomp.exe emit .\games\princess_crown\game.toml .\games\princess_crown\gen_3ds
Remove-Item Env:\SATURN_AOT_FAST_BLOCKS

# 4. Cross-compile all 38 AOT modules into out/3ds/PrincessCrownRecomp.3dsx
.\tools\build_3ds.ps1 -AotMode all -AotOpt -O2 -OverlayOpt -Os -AotJobs 6

# 5. Deploy .3dsx + BIOS + disc + 3DS game.toml to your microSD (e.g. E:)
.\tools\deploy_3ds_sd.ps1 -SdDrive E:

# Or push rebuilt .3dsx updates over Wi-Fi via ftpd:
.\tools\deploy_3ds_ftp.ps1 -HostIp <3DS_IP> -Port 5000
```

Launch **Homebrew Launcher → PrincessCrownRecomp** on your New 3DS / New 2DS LL. See [docs/3DS_PORT.md](docs/3DS_PORT.md) to optionally export `fastboot_3ds.bin` to skip the BIOS animation on boot.

---

## Controls & Live Hotkeys (New 3DS / New 2DS LL)

| 3DS / 2DS LL | Saturn | Princess Crown Action |
| --- | --- | --- |
| D-Pad / Circle Pad | D-Pad | Move |
| `B` | `C` | Attack / Confirm |
| `A` | `B` | Guard / Cancel |
| `Y` | `A` | Item Wheel |
| `X` | `Y` | Special / Y |
| `L` / `R` | `L` / `R` | Map / Bags / Transform |
| `ZL` / `ZR` | `X` / `Z` | X / Z |
| `START` | `Start` | Pause / Menu |

**Hold `SELECT` + button** for live runtime toggles:
- **`Up`:** Frame Skip (`0` / `1` / `2`) &nbsp;|&nbsp; **`Down`:** Sound Mode (`22k` / `OFF` / `DSP` / `44k`)
- **`Left`:** Aspect (`4:3` / `Wide` / `Full 400×240`) &nbsp;|&nbsp; **`Right`:** Core Mode (`4CORE` / `C2` / `1C`)
- **`A`:** Detailed Profiler (`M/S/V1/SND`) &nbsp;|&nbsp; **`B`:** SH-2 Slice (`128` / `256` / `512`)
- **`X`:** Texture Filter (`Linear` / `Nearest`) &nbsp;|&nbsp; **`Y`:** Frame Pacing (`60Hz` / `VSync` / `Uncapped`)
- **`R` / `L`:** Quick Save / Load State (`state0.sav`) &nbsp;|&nbsp; **`START`:** Save Backup RAM (`bup.bin`) & Exit

---

## Windows PC AOT Build (Optional)

You can also emit and run the AOT-compiled Windows build locally using your same `games/princess_crown/game.toml`:

```powershell
.\tools\build_princess_crown.ps1
.\play_princess_crown.bat
```

## Testing & Source-Only Release Audit

```powershell
.\build.ps1
.\tests\run_all.ps1
.\tools\audit_release.ps1
```

## Documentation

- [New 3DS / New 2DS LL Port Guide & Architecture](docs/3DS_PORT.md)
- [Princess Crown Setup & 38-Module Declaration Template](docs/PRINCESS_CROWN.md)
- [Firmware, Game Data, and Legal Policy](docs/LEGAL.md)
- [Upstream SaturnRecomp Architecture](docs/ARCHITECTURE.md)
- [Upstream General Game Setup](docs/GAME_SETUP.md)
- [Upstream Testing & Diagnostics](docs/TESTING.md)
- [Upstream Saturn Hardware Notes](docs/HARDWARE.md)

## Repository Layout

```text
recompiler/                 Disc/ISO9660/IP.BIN/TOML CLI + SH-2 AOT C emitter (sh2_aot_emit.c)
runner/                     Saturn runtime, SH-2 AOT host, portable savestates, 3DS frontend (frontend_3ds.c), PC SDL2/Vulkan frontend
tools/                      3DS cross-build (build_3ds.ps1), SD/FTP deploy, fastboot exporter, PC build & release audit
docs/                       3DS port guide, Princess Crown setup template, legal policy, and upstream SaturnRecomp docs
tests/                      SH-2, VDP1/VDP2, M68K, SCSP, savestate, controller, and scheduler test suite
external/                   SH-2 ISA decoder table (sh2-recomp-core) and Nuklear UI header
games/_template/            Template game declaration only (all local game dirs/dumps/gen are gitignored)
launcher/                   Upstream SaturnRecomp desktop Qt launcher
```
