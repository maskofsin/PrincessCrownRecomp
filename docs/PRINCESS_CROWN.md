# Princess Crown setup (PC & New 3DS / New 2DS LL)

This guide configures **Princess Crown** (Sega Saturn, Japan `T-14418G`, including English-patched dumps of your own disc) for **SaturnRecomp's SH-2 AOT Recompiler** on Windows PC and New Nintendo 3DS / New 2DS LL.

> **Status — Not Completely Tested:** This build is experimental and has not been tested through a complete playthrough. Short tests on New 2DS LL reach nearly 100% speed, though heavier scenes and untested parts of the game may still experience dips or glitches.

> **No copyrighted files are included.** This repository contains no BIOS ROM, disc image, extracted executable, generated AOT C code, savestate, or game assets. Dump your own Sega Saturn BIOS and Princess Crown disc (multi-track CUE/BIN) and keep those files in ignored local folders.

---

## 1. Build SaturnRecomp

Install the Windows prerequisites from [GAME_SETUP.md](GAME_SETUP.md) (64-bit Windows, PowerShell 5.1+, MSYS2 MinGW-w64 GCC, SDL2, Vulkan headers) and build:

```powershell
.\build.ps1
.\tests\run_all.ps1
```

## 2. Place your private dumps locally

Create the ignored local directories:

```powershell
New-Item -ItemType Directory -Force .\bios, .\discs\princess_crown, .\games\princess_crown
```

- Place your 512 KiB Japanese Saturn BIOS dump at `bios\saturn_jp.bin` (or any filename under `bios\`).
- Place your multi-track Princess Crown CUE/BIN dump (the `.cue` plus all track `.bin` files) under `discs\princess_crown\`.

Validate your dump:

```powershell
.\recompiler\saturnrecomp.exe inspect ".\discs\princess_crown\Princess Crown.cue"
```

Confirm product number `T-14418G`, first-read `/0.BIN` at `0x06004000`, and that every CUE track is readable.

## 3. Create `games/princess_crown/game.toml`

Create the ignored file `games\princess_crown\game.toml` with the declarative 38-module table below (adjusting only `disc` and `bios` to match your local filenames):

```toml
[game]
name       = "Princess Crown"
prefix     = "pcrown"
product_no = "T-14418G"
disc       = "../../discs/princess_crown/Princess Crown.cue"
bios       = "../../bios/saturn_jp.bin"

# Main executable (IP.BIN 1st-read @ 0x06004000)
[[module]]
name        = "main"
file        = "/0.BIN"
cpu         = "sh2"
compression = "none"
load_addr   = 0x06004000
entry       = 0x06004000
first_read  = true

# 37 character / enemy / boss AI overlays in Low WRAM (0x002F4000)
[[module]]
name = "dohdoh"
file = "/DOHDOH.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "slime"
file = "/SLIME.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "myco"
file = "/MYCO.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "zombie"
file = "/ZOMBIE.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "goblin"
file = "/GOBLIN.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "frog"
file = "/FROG.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "kage"
file = "/KAGE.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "basil"
file = "/BASIL.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "dragon"
file = "/DRAGON.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "kumo"
file = "/KUMO.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "nise"
file = "/NISE.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "grifon"
file = "/GRIFON.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "demon"
file = "/DEMON.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "knight"
file = "/KNIGHT.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "egrad"
file = "/EGRAD.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "ghost"
file = "/GHOST.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "card"
file = "/CARD.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "barb"
file = "/BARB.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "dgrad"
file = "/DGRAD.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "vorg"
file = "/VORG.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "eeriel"
file = "/EERIEL.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "ryon"
file = "/RYON.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "necro"
file = "/NECRO.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "sirene"
file = "/SIRENE.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "cent"
file = "/CENT.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "wgod"
file = "/WGOD.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "skul"
file = "/SKUL.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "polt"
file = "/POLT.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "iced"
file = "/ICED.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "hind"
file = "/HIND.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "blud"
file = "/BLUD.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "blud2"
file = "/BLUD2.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "grad"
file = "/GRAD.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "puppet"
file = "/PUPPET.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "pros"
file = "/PROS.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "ceye"
file = "/CEYE.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000

[[module]]
name = "larv"
file = "/LARV.PRG"
cpu = "sh2"
compression = "none"
load_addr = 0x002F4000
entry = 0x002F4000
```

Verify all 38 modules resolve cleanly against your disc:

```powershell
.\recompiler\saturnrecomp.exe modules .\games\princess_crown\game.toml
```

## 4. Build & play on Windows PC (AOT-compiled)

```powershell
.\tools\build_princess_crown.ps1
.\play_princess_crown.bat
```

## 5. Build & deploy for New Nintendo 3DS / New 2DS LL

See [docs/3DS_PORT.md](3DS_PORT.md) for the devkitPro setup, `SATURN_AOT_FAST_BLOCKS=1` AOT emission, `.3dsx` build, optional `fastboot_3ds.bin` export, SD/FTP deployment, and New 3DS / New 2DS LL controls.
