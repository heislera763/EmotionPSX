# EmotionPSX

**EmotionPSX** is an open-source, permissively licensed (MIT) PlayStation 1 emulator engineered from the ground up for PlayStation 2 hardware.

Retail builds ship as a single self-contained PS2 ELF with **OpenBIOS** bundled — no Sony PS1 BIOS dump, external IRX modules, or per-game hack packs required.

## Philosophy

EmotionPSX is built around three core ideas:

- **Use the PS2 silicon as a whole machine:** Rather than treating the PS2 like a slow generic PC, EmotionPSX maps each part of the PS1 directly onto the PS2 hardware best suited for it — Emotion Engine (EE), Graphics Synthesizer (GS), SPU2, and IOP all pull their weight.
- **Accuracy first, proven on real hardware:** Instead of relying on game-specific hacks or shortcuts, EmotionPSX targets faithful hardware behavior validated against reference test suites (including `ps1-tests` GTE vectors), deterministic CPU/bus replay harnesses, unit tests, and direct physical PS2 hardware testing *(tested on an SCPH-30001 so far; additional console revisions are welcome)*.
- **Clean, open, and self-contained:** Permissively licensed under MIT with readable, modular C and targeted EE assembly so anyone can inspect, extend, or embed it in PS2 frontends.

## Architecture at a Glance

```text
  PS1 Software  ──▶  Emotion Engine (R5900)  ──▶  Graphics Synthesizer (GS)
                     • R3000A → R5900 dynarec     • Direct GP0/GP1 → GIF packets
                     • Hot CPU state in 16 KiB    • Hardware CLUT cache & 480p/480i
                       zero-wait scratchpad       • Context 2 (FRAME_2) in-game OSD
                     • Hardware TLB fastmem &
                       self-modifying code watch  SPU2 (Core 0 + Core 1)
                     • Dual-MAC EE asm GTE        • Core 0: all 24 PS1 ADPCM voices
                     • 128-bit MMI MDEC FMV         & hardware reverb
                     • Generalized idle skipping  • Core 1: CD-DA & CD-XA streaming
                                                  
                     IOP (I/O Processor)
                     • Internal ATA exFAT/PFS async disc streaming
                     • Virtual memory card persistence (FatFs) & DualShock I/O
```

- **CPU & Memory (`src/jit/`, `src/core/`):** Compiles R3000A code into native R5900 blocks with hot CPU registers pinned and emulator state in the EE's 16 KiB scratchpad. Hardware EE TLB windows give zero-overhead RAM/BIOS/scratchpad access while transparently trapping self-modifying code. A generalized side-effect-free idle detector accelerates busy-wait loops straight to exact hardware timer/interrupt deadlines without game-specific hacks.
- **Geometry & Video (`src/core/gte*.S`, `src/gpu/`):** Exact EE dual-MAC assembly kernels implement the PS1 GTE (`1,150/1,150` `ps1-tests` vectors verified on hardware). PS1 GP0/GP1 commands translate directly into GS GIF packets with lazy state tracking, hardware CLUT caching, MMI-accelerated 24-bit MDEC decoding, and buffered `480p`/`480i` scanout.
- **Audio & Storage (`src/core/spu.c`, `iop/pcm/`, `src/ps2/`):** PS1 voice synthesis and reverb run natively on SPU2 Core 0 via async DMA0 uploads, while crystal-phase-locked CD-DA and CD-XA streams mix on SPU2 Core 1 through a lightweight IOP service. Disc images stream asynchronously from the internal HDD.
- **Guest-Imperceptible In-Game Menu (`src/gpu/osd.c`, `src/gpu/scanout.c`):** Pressing `L1 + R1 + Select + Start` pauses guest execution at a VBlank boundary, cleanly mutes SPU2 without altering guest registers, and renders a translucent shadow menu exclusively on GS Context 2 (`FRAME_2`) — leaving PS1 VRAM (`FRAME_1`) completely untouched.

## Features

- **No Sony BIOS Required:** Bundles patched OpenBIOS directly inside the ELF.
- **Self-Contained exFAT Internal HDD ELF:** Embedded internal ATA/BDM drivers, writable FatFs virtual memory card driver, audio IRX, and OSD font in one binary.
- **Multi-Disc `.m3u` Playlists & Instant Swapping:** Supports merged single-`.bin` + `.cue` discs, multi-track Redump `.cue`/`.bin` rips, and standard `.m3u` multi-disc playlists with 1-click swapping inside the in-game overlay.
- **Automatic Per-Game Virtual Memory Cards:** Automatically extracts the canonical Sony Game ID (`XXXX_NNN.NN`) from `SYSTEM.CNF` and creates/mounts a standard 128 KiB raw PS1 card at `mass0:/VMC/<GAME_ID>_0.mcr` (anchored to Disc 1 across all discs in an `.m3u` playlist).
- **Full DualShock Analog, Rumble & 2-Player Support:** Byte-accurate SCPH-1200 DualShock emulation on Ports 1 and 2 with analog sticks, dual-motor vibration, live Port 2 detection, and an in-game controller mode toggle (`DualShock` / `Analog` / `Digital`).
- **Live Video & Utility Controls:** Toggle `480p`/`480i` output, opt-in GS hardware bilinear smoothing (`Filter: Sharp` / `Smooth`, default `Sharp`), frametime/FPS HUD, controller mode, disc swapping, soft reset, game switching, or clean return to OPL (`mc0:/BOOT/IGR.ELF`) from the in-game overlay.
- **OPL & Frontend Ready:** Works out-of-the-box under OPL `APPS` (`title.cfg` with or without `argv1=`) and exposes a clean CLI contract for native frontend integration.

## Compatibility

See [COMPATIBILITY.md](COMPATIBILITY.md) for the living list of games tested on physical PS2 hardware, their canonical Game IDs, and observations of note.

## Installation & Deploying Games (PS2 exFAT HDD / OPL)

### 1. Install EmotionPSX

Download `APP_EMOTIONPSX-vX.Y.Z.zip` (or the standalone `EMOTIONPSX-vX.Y.Z.ELF` + `title.cfg`) from [GitHub Releases](https://github.com/heislera763/EmotionPSX/releases) and extract into `APPS/` on your internal exFAT PS2 HDD/SSD:

```text
/APPS/APP_EMOTIONPSX/
├── EMOTIONPSX-v1.1.0.ELF
└── title.cfg
```

`title.cfg` launches the built-in disc picker straight into `mass0:/PS1/`:
```ini
title=EmotionPSX
boot=EMOTIONPSX-v1.1.0.ELF
```
*(Optional: add `argv1=mass0:/PS1/<Game>/<Game>.m3u` to boot a specific title directly from OPL `APPS`.)*

### 2. Prepare & Deploy PS1 Games

Create a `/PS1/` directory on the root of your exFAT drive with **one folder per game**:

```text
/
├── APPS/APP_EMOTIONPSX/
│   ├── EMOTIONPSX-v1.1.0.ELF
│   └── title.cfg
├── PS1/
│   ├── Castlevania - Symphony of the Night (USA)/
│   │   ├── Castlevania - Symphony of the Night (USA).cue
│   │   └── Castlevania - Symphony of the Night (USA).bin
│   └── Metal Gear Solid (USA)/
│       ├── Metal Gear Solid (USA).m3u
│       ├── Metal Gear Solid (USA) (Disc 1) (v1.0).cue
│       ├── Metal Gear Solid (USA) (Disc 1) (v1.0).bin
│       ├── Metal Gear Solid (USA) (Disc 2) (v1.0).cue
│       └── Metal Gear Solid (USA) (Disc 2) (v1.0).bin
└── VMC/
    └── SLUS_005.94_0.mcr          # Auto-created 128 KiB raw PS1 VMC
```

- **Recommended disc format (`.cue` + merged single `.bin`):**
  - If your archival library uses Redump `.chd` files, extract each disc with `chdman`:
    ```bash
    chdman extractcd -i "Tomb Raider (USA) (v1.6).chd" -o "Tomb Raider (USA) (v1.6).cue"
    ```
  - This automatically merges multi-track CD-DA discs into **one `.bin` + one `.cue`** while keeping all tracks, pregaps, and audio offsets bit-exact — avoiding EE decompression overhead and multi-file track-switch stalls. Standard multi-`.bin` Redump rips are also supported.
- **Multi-disc games (`.m3u` playlist):**
  - Place all discs for the title in the **same folder** under `/PS1/<Game Title>/` and create a plain-text `<Game Title>.m3u` listing each disc's relative `.cue` filename in order, one per line:
    ```text
    Metal Gear Solid (USA) (Disc 1) (v1.0).cue
    Metal Gear Solid (USA) (Disc 2) (v1.0).cue
    ```
  - Selecting the game folder in EmotionPSX boots Disc 1 in one click, enables instant disc swapping in the in-game overlay (`Swap Disc...`), and anchors Slot 1 saves to Disc 1's canonical Game ID across every disc in the set.
- **Saves & Updates:**
  - Slot 1 virtual memory cards are created automatically on first launch at `mass0:/VMC/<GAME_ID>_0.mcr` (standard 128 KiB raw PS1 `.mcr`, compatible with DuckStation, PCSX-Redux, and RetroArch).
  - Updating EmotionPSX only requires replacing the ELF (and updating `boot=` in `title.cfg`); your `/PS1/` library and `/VMC/` saves are never touched.
  - Ensure `mc0:/BOOT/IGR.ELF` is installed on Memory Card Slot 1 for clean **Exit to OPL** support.

### Controls

- **Disc Picker (`mass0:/PS1/`):**
  - `Cross`: Play game (1-click launch on single-`.m3u` or single-`.cue` game folders) / open folder
  - `Square`: Browse inside a folder / assign manual swap disc
  - `Circle`: Parent folder
  - `L1` / `R1`: Page up / down
  - `Start`: Exit to OPL (`mc0:/BOOT/IGR.ELF`)
- **In-Game Overlay:** Press **`L1 + R1 + Select + Start`** (Resume, Swap Disc, Video Mode `480p`/`480i`, Filter `Sharp`/`Smooth`, Controller `DualShock`/`Analog`/`Digital`, FPS HUD, Reset PS1, Switch Game, Exit to OPL).

### Frontend CLI Contract

```text
EMOTIONPSX.ELF <path.cue | path.m3u | path.bin>
  [--disc <path>]               # Equivalent to positional path (normalizes mass:/ -> mass0:/)
  [--disc-index <1..8>]         # Boot directly onto Disc N of an .m3u (keeps Disc 1 VMC)
  [--card1 <path.mcr | none>]   # Override Slot 1 VMC (default: mass0:/VMC/<GAME_ID>_0.mcr)
  [--card2 <path.mcr | none>]   # Optional Slot 2 VMC
  [--no-auto-vmc]               # Disable automatic Slot 1 VMC creation
  [--output 480p|480i]          # Initial video output mode (also --480p / --480i)
  [--filter sharp|smooth]       # 480p scanout filter (default: sharp; smooth uses GS bilinear)
  [--pad dualshock|analog|digital] # Controller mode (default: dualshock)
  [--fps-hud | --no-fps-hud]    # Initial FPS HUD state
  [--return-elf <path.elf>]     # Return-to-OPL target (default: mc0:/BOOT/IGR.ELF)
```

## Building & Releases

Requires [PS2DEV](https://github.com/ps2dev/ps2dev) (`mips64r5900el-ps2-elf-gcc`, `mipsel-none-elf-gcc`, `ps2sdk`), PS2SDK FatFs sources (`PS2SDKSRC`), and a patched [OpenBIOS](https://github.com/pcsx-redux/nugget) ROM (`OPENBIOS_BIN`).

```bash
# Run host unit tests (19 suites)
scripts/build.sh --check

# Build patched OpenBIOS ROM
scripts/build-openbios.sh /path/to/nugget /path/to/openbios.bin

# Build a versioned exFAT release (ELF, title.cfg, ZIP, SHA256SUMS)
scripts/release.sh v1.1.0 dist/v1.1.0
```

Pushing a `v*` Git tag triggers [`.github/workflows/release.yml`](.github/workflows/release.yml) to run all host checks, build OpenBIOS and the versioned exFAT ELF inside `ps2dev/ps2dev:latest`, and publish the release assets automatically.

## License & Notices

EmotionPSX is released under the **MIT License** — see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for third-party component attributions (`ps1-tests` GTE vectors, OpenBIOS, PS2SDK/FatFs, newlib, compiler-rt, and optional QR code generator).
