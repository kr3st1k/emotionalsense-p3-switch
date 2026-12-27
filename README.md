# EmotionalSense-P3 — Nintendo Switch port

> **Based on upstream [EmotionalSense-P3](https://github.com/burnermanx/emotionalsense-p3)**
> — version 0.5.0 (tag `v0.5.0`, commit `74a91f6`), MIT licensed.
> This is a new repository for the Nintendo Switch port, not the upstream
> project.

> [!WARNING]
> **Vibe-coded port, made with DeepSeek Flash.** The Nintendo Switch port in
> this repository (renderer, audio, input, options, NSP packaging, scripts and
> docs) was written and edited by an AI coding agent — **DeepSeek Flash** — in
> a "vibe coding" workflow. It has **not** been audited or reviewed line by
> line by a human. It boots, plays and passes the tests described below under
> Ryujinx, but it may contain bugs, crashes, memory-safety issues, undefined
> behaviour or regressions that the tests did not catch, especially on real
> Switch hardware. Treat it as an experimental hobby port: **back up your
> saves** (`sdmc:/switch/EmotionalSense-P3-data/ms/`), keep a copy of your SD
> card, don't run it on a console you cannot afford to lose, and read the code
> before relying on it. It is provided **"as is"**, without warranty of any
> kind (MIT licence). The upstream EmotionalSense-P3 0.5.0 code is a separate
> project; this warning covers the Switch port changes and everything added in
> this repository.

**DJMAX Portable 3** (PSP, 2010; Korean, Japanese, USA and PSN USA editions)
statically recompiled and running as a native **Nintendo Switch homebrew**
application: an `.nro` launched from the homebrew menu, or an installable
`.nsp` that starts from the home menu like any other title.

The `psprecomp` toolkit is vendored here (not a submodule), because the port
changes it too (GLES renderer, Switch input and audio, controller hooks).
Upstream 0.6.0 and later are not merged yet.

> [!CAUTION]
> **No game data lives in this repository or in any release.** The ISO,
> everything extracted or decrypted from it, the C generated from the game's
> code, the icons, textures, music, fonts and the binaries built from it are
> derived from *your own* disc. They stay on your machine, are git-ignored, and
> must never be committed or redistributed. No assets are shipped here: you
> supply your own game data.

## What works

- Native ARM64 (`aarch64`) code, **GLES ES3** renderer (no Vulkan on the
  Switch): one ES3 context on the SDL window surface, a 480×272 framebuffer
  object mirroring the PSP frame, presented straight from the GL thread at
  **60 fps**.
- **Audio** through libnx `audout` (48 kHz sink), BGM, keysounds, sound effects.
- **Two ways to run it**: `.nro` for hbmenu, and installable `.nsp` titles
  (small NSP with the data on the SD card, full NSP with the data in the
  title's RomFS; title id `0100d1a0b3c00000`).
- **In-game Options menu** (SELECT on the title screen): shows only the rows
  that make sense on the Switch, saves to `launcher.json`; the live Controls
  rows apply immediately.
- **Anti-copy check passes**: the real UMD timing is emulated and the check
  verdict is visible in the debug log (`a2=64 a3=64 a4=64 a5=37`).
- **Controls on the Switch**: D-pad, left stick, face buttons by position,
  L/R and ZL/ZR, Plus/Minus. `Triggers in .2T modes` (LT/RT as the analog
  stick's left/right for the side notes, or as L/R) and `D-pad for the left
  side track` (in 3.2T/4.2T/6.2T, with the stick held left, the D-pad presses
  Square/Triangle/Circle) are available and live.
- **Ryujinx-tested**: NRO and both NSPs boot, play and pass the UMD check;
  keyboard input works for routes and gameplay tests.

The shared desktop and Android code from upstream is still in the tree, but
this repository's tested target is the Switch.

## What you need

- Your own **ISO of DJMAX Portable 3** (Korea `ULKS46236`, Japan `ULJM05836`,
  USA `ULUS10538`, or the decrypted USA PSN image), or a CHD made from it.
- A **PC with devkitPro** (devkitA64, libnx and the Switch portlibs) to
  extract, recompile and compile the game. The console runs the finished
  binary; there is no launcher and no compiler on the Switch.
- For the `.nsp`: [hacBrewPack](https://github.com/rlaphoenix/hacBrewPack) and
  your console's `prod.keys` (never commit them; only needed to pack the NSP).
- A Switch with CFW (Atmosphere) for the `.nsp`, or hbmenu for the `.nro`.

## Build

Install devkitPro with the Switch packages (`devkitA64`, `libnx`,
`switch-sdl2`, `switch-ffmpeg`, `switch-libpng`, `switch-zlib`, `switch-mesa`,
`switch-libdrm_nouveau`), CMake and Ninja. On Windows, use a host CMake/Ninja
(for example from `C:/msys64/mingw64/bin`) with `DEVKITPRO` set.

The toolkit binaries (`allegrexrecomp`, `pspdecrypt`) are not committed. Build
or place them in `build-tools/` (git-ignored) or pass their paths explicitly.

```sh
# 1. PC side: extract the disc, decrypt EBOOT.BIN, recompile to C
python scripts/switch_prepare.py --iso "DJ Max Portable 3 (Korea).iso" \
    --data data-switch \
    --pspdecrypt build-tools/pspdecrypt.exe \
    --recompiler build-tools/allegrexrecomp.exe

# 2. configure + build the .nro, then assemble a ready-to-copy dist/ folder
python scripts/switch_build.py --data data-switch

# 3. optional: pack the installable title (small, data on the SD card)
python scripts/switch_nsp.py --build-dir build-switch \
    --hacbrewpack /path/to/hacbrewpack --keys /path/to/prod.keys

# or the self-contained NSP (disc/ and module/ inside the title's RomFS)
python scripts/switch_nsp.py --build-dir build-switch \
    --hacbrewpack /path/to/hacbrewpack --keys /path/to/prod.keys \
    --embed-data data-switch
```

`switch_prepare.py` writes everything into `--data` (default `data-switch/`):
`disc/`, `module/eboot.elf`, `ms/` and `gen/djmax_*.c`. `switch_build.py`
builds `build-switch/game/EmotionalSense-P3.nro` and fills `dist/`:

```
dist/
  EmotionalSense-P3.nro          the homebrew (hbmenu)
  EmotionalSense-P3-data/        disc/, module/eboot.elf, ms/
  README-SD.txt                  install notes
```

The NSPs (`EmotionalSense-P3.nsp` about 16 MB, `EmotionalSense-P3-full.nsp`
about 1.6 GiB) are written next to them. The generated C is a build input only
and is never copied into `dist/` or committed. Full instructions, the NSP
contents, memory notes and the Ryujinx section are in
[`docs/switch.md`](docs/switch.md).

## Install

### Homebrew (`.nro`)

Copy `dist/` to the SD card so that it ends up as:

```
sdmc:/switch/EmotionalSense-P3.nro
sdmc:/switch/EmotionalSense-P3-data/disc/...
sdmc:/switch/EmotionalSense-P3-data/module/eboot.elf
sdmc:/switch/EmotionalSense-P3-data/ms/          (saves go here)
```

Launch it from the homebrew menu (Album → hold **R** → hbmenu, or a forwarder).
The game needs about the whole 4 GB of RAM: if hbmenu warns about memory or the
`.nro` fails to load, install and launch one of the `.nsp` titles instead (or
use a title forwarder / "Override applications memory").

### Installable title (`.nsp`)

Install with DBI, Goldleaf, Awoo or any other title installer, then start it
from the home menu:

- `EmotionalSense-P3.nsp` — small NSP; reads the same
  `sdmc:/switch/EmotionalSense-P3-data/` folder as the `.nro` (disc, module,
  saves).
- `EmotionalSense-P3-full.nsp` — self-contained: `disc/` and
  `module/eboot.elf` are inside the title's RomFS (about 1.7 GB). A fresh
  install needs nothing on the SD card; saves and logs still go to
  `sdmc:/switch/EmotionalSense-P3-data/`. If that folder already holds a full
  SD data tree, it is used instead of RomFS.

The NSPs run as a normal home-menu application with the full application memory
pool, so no memory override is needed. They are homebrew titles (not signed by
Nintendo) and need CFW that allows homebrew titles. To update, reinstall the
new NSP or replace the `.nro`. Saves live in
`sdmc:/switch/EmotionalSense-P3-data/ms/` (`SD.BIN`); back that folder up
before changing versions.

## Controls

| Switch controller | PSP |
|---|---|
| D-pad | D-pad |
| Left stick | Analog stick |
| A / B / X / Y (by position: bottom / right / left / top) | Cross / Circle / Square / Triangle |
| L / R | L / R (speed in a song) |
| ZL / ZR | In 3.2T / 4.2T / 6.2T songs: analog stick left / right (the side notes) by default, or L / R with the option `L/R (speed)` |
| + / − | Start / Select (SELECT opens the Options menu on the title) |

The face buttons are read by position, so the bottom button is always the PSP
Cross; the on-screen prompts follow the `Switch` button style (B A Y X by
position) and the confirm button option. In Ryujinx the guest SDL keyboard
gives arrows = D-pad, `Z/X/A/S` = cross/circle/square/triangle, `Q/W` = L/R,
`E/R` = the analog stick left/right, `Enter` = START and `Backspace` = SELECT;
mapping `button_plus` to `P` in Ryujinx's input profile gives the controller's
`+` button as START (see [`docs/switch.md`](docs/switch.md)).

In the keyboard/controller test routes the first key after focus may be
swallowed; send a dummy key first.

## Options

On the title screen press **SELECT** (Backspace on the keyboard, Minus on a
controller) to open the in-game Options menu. L / R switch tabs, the arrows
move and change rows, the confirm button enters or toggles, SELECT / cancel
closes. Changes are saved to
`sdmc:/switch/EmotionalSense-P3-data/launcher.json`; most options take effect
on the next start, while the live Controls rows apply at once:

- **Triggers in .2T modes**: `Analog (side notes)` (default) makes ZL / ZR push
  the analog stick left / right in 3.2T/4.2T/6.2T songs (the physical stick
  wins; `E`/`R` always do on the keyboard); `L/R (speed)` keeps ZL / ZR as
  L / R everywhere.
- **D-pad for the left side track**: `Off` (default) / `On`. In a running
  3.2T/4.2T/6.2T song, while the stick is held left (ZL or the left stick), the
  D-pad arrows press Square / Triangle / Circle for the left side track
  (Left = Square, Up = Triangle, Right = Circle). The right side track keeps
  the face buttons; the centre lanes, menus, pause and game-over screens are
  unaffected.
- **Button symbols**: `Auto` (follows the controller last pressed),
  `PlayStation`, `Xbox`, `Steam Deck` or `Switch`.

Only the options that work on the Switch are shown (Audio, Controls, Game
rules, General); PC/Android renderer and window rows are hidden. The full list
and the option semantics are in [`docs/buttons.md`](docs/buttons.md),
[`docs/options-dialog.md`](docs/options-dialog.md) and
[`docs/switch.md`](docs/switch.md).

## Diagnostics

Create an empty file `sdmc:/switch/es-debug` and run the game: the log goes to
`sdmc:/switch/es-debug.log` (delete the marker for normal play). It contains
the build stamp (`build: EmotionalSense-P3 0.5.0 (<date> <time>)`), the
frame-rate trace, the input trace, the live option decisions
(`2t: triggers as stick=..`, `dpad: left side track=..`, `input[...]: dpad
0080 -> left track face 8000 (ax=0)`) and the UMD check verdict (`umd: check
... a2=.. a3=.. a4=.. a5=..`). That is enough to tell whether the console runs
the new build, whether the buttons arrive, and whether the anti-copy timing
check passes. Details: [`docs/diagnostics.md`](docs/diagnostics.md) and
[`docs/anti-copy.md`](docs/anti-copy.md).

## Ryujinx

The `.nro` and `.nsp` run in Ryujinx; the port was validated there (boot,
audio, 60 fps, NSP packaging, Options menu, a 4.2T/6.2T gameplay route, the UMD
check and the input hooks). Keyboard injection maps arrows to the app's D-pad,
`Z/X/A/S` to the face buttons, `P` to Start, Backspace to Select, `Q` to ZL
(with the app L) and `O` to ZR. See the Ryujinx section in
[`docs/switch.md`](docs/switch.md).

## Repository contents

This repository contains source, build scripts, documentation and the small
project icons needed by the build (`launcher/assets/icon*.png`,
`switch/icon.jpg`). It does **not** contain game data, extracted art, textures,
music, fonts, saves, generated C, `.nro`/`.nsp` files, `prod.keys` or other
keys: those are in `.gitignore` (`data-switch/`, `dist/`, `build-switch/`,
`build-tools/`, `*.nro`, `*.nsp`, `*.bin`, `*.elf`, `*.iso`, ...).

## Desktop and Android

The desktop launcher and Android app come from upstream
[EmotionalSense-P3](https://github.com/burnermanx/emotionalsense-p3) and are
kept for the shared code and tooling; see the upstream README and
[`docs/technical.md`](docs/technical.md). The Switch changes in this repository
are additive (GLES renderer, audout, Switch input, options, NSP scripts).

## Credits and legal

MIT (see `LICENSE`). Built on [psprecomp](https://github.com/sp00nznet/psprecomp)
and the upstream [EmotionalSense-P3](https://github.com/burnermanx/emotionalsense-p3)
fork of it; the vendored `psprecomp/` keeps its own license and notices.
`pspdecrypt` (GPL-3.0) is a separate program the preparation pipeline runs,
never linked or vendored. DJMAX is a trademark of NEOWIZ; this project contains
none of its code or data.
