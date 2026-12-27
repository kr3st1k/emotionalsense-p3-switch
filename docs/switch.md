# Nintendo Switch

EmotionalSense-P3 runs on Nintendo Switch homebrew as an `.nro` launched from
the homebrew menu, and as an installable title: `.nsp` files built by
`scripts/switch_nsp.py` that are installed with DBI / Goldleaf / Awoo and then
start from the home menu like any other application. This is the Switch-specific
build and runtime; everything else (the game logic, HLE, renderers) is shared
with the desktop and Android builds.

## What is different on the Switch

- **No Vulkan.** The Switch port uses the **GLES** renderer
  (`psprecomp/src/render_gles.c`) by default: one ES3 context on the SDL
  window's own surface, drawing into a 480×272 framebuffer object that mirrors
  the PSP framebuffer with the same shader as the desktop GL path, and
  presenting by blitting that object to the window and swapping (vsync). The
  software renderer is still available (`--renderer software`) but is far too
  slow for 60 fps.
- **The data folder lives on the SD card**, not inside the `.nro` (the game
  data is the player's own and is never shipped). The `.nro` reads
  `sdmc:/switch/EmotionalSense-P3-data/`. An installed title (`.nsp`) can also
  carry `disc/` and `module/eboot.elf` in its own RomFS (`romfs:`); the host
  uses the SD folder when it holds the data and falls back to the RomFS
  otherwise. Saves and logs are always written to the SD folder.
- **The compiler does not run on the console.** The generated C
  (`djmax_*.c`) is produced on a PC by `scripts/switch_prepare.py` and compiled
  into the `.nro` there; the console only runs the finished binary.

The GLES renderer is verified against the software renderer: at a fixed frame
the two produce **pixel-identical** output (diff 0) through the logo, title and
gameplay scenes. Any difference you see between them at the same frame number is
a timing artifact of the virtual clock used for deterministic captures, not a
rendering bug — with the real clock the two stay identical.

## Building

You need devkitPro (devkitA64, libnx and the switch portlibs: `switch-sdl2`,
`switch-ffmpeg`, `switch-libpng`, `switch-zlib`, `switch-mesa`,
`switch-libdrm_nouveau`), CMake and Ninja. On Windows the devkitPro MSYS2 has no
`cmake` wrapper usable here, so call a host CMake/Ninja (for example from
`C:/msys64/mingw64/bin`) with `DEVKITPRO` set.

Two scripts do the whole job:

```sh
# 1. PC side: extract the disc, decrypt EBOOT.BIN, recompile to C
python scripts/switch_prepare.py --iso "DJ Max Portable 3 (Korea).iso" \
    --data data-switch \
    --pspdecrypt build-tools/pspdecrypt.exe \
    --recompiler build-tools/allegrexrecomp.exe

# 2. configure + build the .nro, then assemble a ready-to-copy dist/ folder
python scripts/switch_build.py --data data-switch
```

`switch_prepare.py` writes everything into `--data` (default `data-switch/`):
`disc/` (the disc tree), `module/eboot.elf` (the relocated module), `ms/` (the
save folder) and `gen/djmax_*.c` (the generated C). Nothing is written into the
repository.

`switch_build.py` finds the generated C, configures `build-switch/` with
`cmake/switch-toolchain.cmake`, builds `EmotionalSense-P3.nro`, and copies the
runtime files into `dist/`:

```
dist/
  EmotionalSense-P3.nro          the homebrew (hbmenu)
  EmotionalSense-P3.nsp          installable title, data on the SD card
  EmotionalSense-P3-full.nsp     installable title with the data in its RomFS
  EmotionalSense-P3-data/        disc/, module/eboot.elf, ms/
  README-SD.txt                  install notes
```

The generated C is a build input only and is **not** copied into `dist/`.

### The installable title (.nsp)

`scripts/switch_nsp.py` turns the same ELF into an installable homebrew title.
It needs devkitPro's `elf2nso`, `npdmtool` and `nacptool` (already there), a
built [hacBrewPack](https://github.com/rlaphoenix/hacBrewPack) (built with
`make`; it is the Switch NSP packer, `makerom` is 3DS-only) and the console's
own `prod.keys` (the NCA keys; never commit them):

```sh
# small NSP (about 16 MB): the game reads sdmc:/switch/EmotionalSense-P3-data/
python scripts/switch_nsp.py --build-dir build-switch \
    --hacbrewpack /path/to/hacbrewpack --keys /path/to/prod.keys

# self-contained NSP (about the size of the disc data, 1.7 GB for KR 1.00):
# disc/ and module/eboot.elf are packed into the title's RomFS
python scripts/switch_nsp.py --build-dir build-switch --embed-data data-switch \
    --hacbrewpack /path/to/hacbrewpack --keys /path/to/prod.keys
```

What goes into the title:

- `exefs/main` -- the game as an NSO (`elf2nso`), `exefs/main.npdm` -- the
  process descriptor from `switch/npdm.json` (`npdmtool`): a regular
  application (`application_type` 1) in the application pool (`pool_partition`
  0), 64-bit address space, wildcard service access and full filesystem access;
- `control.nacp` -- name, author, version and title id `0100d1a0b3c00000`
  (`nacptool`), plus `switch/icon.jpg` as the 256x256 icon;
- no logo section (`--nologo`); optional RomFS with the game data.

For `--embed-data`, hacBrewPack stages the encrypted sections under
`build-switch/nsp/`, so allow about twice the disc data size (roughly 3.5 GB
for KR 1.00) of free space on the build drive while it packs the NSP; the
staging folder is removed afterwards. The finished `EmotionalSense-P3-full.nsp`
is about 1.6 GiB.

The RomFS variant is read by the host through `romfsMountFromCurrentProcess`
(`romfsInit()` in the `__SWITCH__` block of `game/host.c`) when
`sdmc:/switch/EmotionalSense-P3-data/module/eboot.elf` does not exist; the SD
folder always wins when it is present, so an existing SD data layout keeps
working after installing this NSP.

If you prefer to drive CMake yourself:

```sh
cmake -B build-switch -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE=cmake/switch-toolchain.cmake \
    -DCMAKE_BUILD_TYPE=Release \
    -DEMOTIONALSENSE_GEN_DIR=$PWD/data-switch/gen
cmake --build build-switch
```

## Installing on the console

### As a homebrew (.nro)

Copy `dist/` to the SD card so it ends up as:

```
sdmc:/switch/EmotionalSense-P3.nro
sdmc:/switch/EmotionalSense-P3-data/disc/...
sdmc:/switch/EmotionalSense-P3-data/module/eboot.elf
sdmc:/switch/EmotionalSense-P3-data/ms/          (saves go here)
```

Launch it from the homebrew menu (Album → hold **R** → hbmenu, or a forwarder).

### As an installed title (.nsp)

Install `EmotionalSense-P3.nsp` (or `EmotionalSense-P3-full.nsp`) with DBI,
Goldleaf, Awoo or another title installer and start it from the home menu.
This needs CFW (Atmosphere) that allows unsigned homebrew titles; the NSPs are
signed with hacBrewPack's test key, not with Nintendo's.

- `EmotionalSense-P3.nsp` is small and reads the same
  `sdmc:/switch/EmotionalSense-P3-data/` folder as the `.nro` (`disc/`,
  `module/eboot.elf`, `ms/`). Keep that folder on the card.
- `EmotionalSense-P3-full.nsp` carries `disc/` and `module/eboot.elf` in the
  title's RomFS (about 1.7 GB, so it needs that much free install space). A
  fresh console needs nothing on the SD card; saves and logs still go to
  `sdmc:/switch/EmotionalSense-P3-data/`. If that folder already contains a
  complete data tree, it is used instead of the RomFS.

The title id is `0100d1a0b3c00000`. To use the embedded data on a console that
already has the SD layout, remove or rename `sdmc:/switch/EmotionalSense-P3-data`.

Both NSPs were launched in Ryujinx 1.4.0 (firmware 15.0.0), which loads an
`.nsp` through its title loader:

- `EmotionalSense-P3.nsp` with the SD data folder present reached the mode and
  song select screens and played a song at 60 fps with the same frame trace as
  the `.nro` (the opening movie and the song-start transition dip, steady
  gameplay is 60 fps).
- `EmotionalSense-P3-full.nsp` with no SD data folder (the `EmotionalSense-P3-data`
  folder absent) booted from its embedded RomFS, passed the opening movie and
  reached the first-run player-name screen at 60 fps; the game created
  `sdmc:/switch/EmotionalSense-P3-data/` with only `ms/`, `logs/`, `crashes/`
  and `glyph_keys.txt`.

A title that has never run before shows the first-run flow (player name, then
DATA INSTALL / profile registration) because its save folder is empty; copy a
save into `sdmc:/switch/EmotionalSense-P3-data/ms/` or complete the first-run
screens to get the saved profile back.

### Memory

The game uses close to the whole 4 GB of RAM. The homebrew menu gives applets
less; an installed title gets the full application pool, and for hbmenu launch
it as a title (a forwarder, or "Override applications memory" for a title) if
the menu warns about memory. The `.nro` and the NSPs disable auto-sleep and
enable the capture button while they run.

## Options

The same options as the other builds, via `--flag` or an `EMOTIONALSENSE_*`
environment variable (see [`docs/technical.md`](technical.md)): `--renderer
gles|software|null`, `--internal-scale`, `--frames`, `--capture`, etc. On the
Switch the default renderer is `gles` and the internal scale is `1`.

The in-game options menu is usable on the console: on the title screen press
**SELECT** (`Backspace` in Ryujinx, the controller's **Back** / **Minus**
button) to open it. The host overlay is drawn over the directly presented GLES
frame (still dialogs are blended on the GPU; the speed label and the AV
badge/patches that read the frame are composited through a readback), so the
menu, the version/`Press SELECT for options` hint, the exit dialog and the
calibration screens are all visible. On the title, **Cancel** opens the
"Quit the game?" dialog.

Inside the menu, **L / R** (`Q` / `W` in Ryujinx) switch tabs, the arrows move
and change a row, the confirm button enters/toggles and **SELECT** or cancel
closes. Every change is written immediately to
`sdmc:/switch/EmotionalSense-P3-data/launcher.json`; because the Switch build
has no launcher to restart the game, the file is read on every launch after
argument parsing and its options take effect in that run (a note in the menu
still says the change appears after restarting). `Triggers in .2T modes`
(`Analog (side notes)` / `L/R (speed)`) is applied immediately, without a
restart: it is read through the trigger hook on every controller read.
`D-pad for the left side track` (`Off` / `On`) is applied immediately and saved
too: in a 3.2T / 4.2T / 6.2T song, while the analog stick is held left (LT or
the left stick), the D-pad arrows press the left side track's Square / Triangle
/ Circle instead; the right side track keeps the face buttons, and the centre
lanes, menus, the pause menu and the game-over screen keep the normal D-pad
(see [`docs/buttons.md`](buttons.md)). Both
first-time saves and later overwrites work on the SD card: the FAT layer does
not replace an existing file on `rename()`, so `launcher.json` (and the speed
autosave and score tables) remove the old file before renaming the temporary
one.

Only the options that do something on the Switch are shown. The tabs are
**Audio** (`Audio output`, `Audio offset`, `Video offset`, `Calibrate audio
and video`), **Controls** (`Confirm button`, `Triggers in .2T modes`, `D-pad
for the left side track`, `Controller` mapping, `Key sound latency trim`; the keyboard
mapping row is hidden), **Game rules** (`Speed system`, `Scoring system`, `Fever mode`,
`Unlock all songs`, `Unlock all items`) and **General** (`Language`, `Restore
defaults`). The PC/Android-only rows are hidden, and their tabs disappear when
empty: video/window options (`Start mode`, `Scale`, `Present filter`, `AA`,
`High FPS`, `High-FPS effects`, `VRR`, `Refresh rate`, `Renderer`), background
video smoothing, audio latency buffer, the AI texture pack rows, texture
upscale, button symbols and the launcher update check. A `launcher.json`
copied from another device does not apply those hidden keys on the Switch
either, so it cannot switch the console to a missing renderer or an
unsupported window mode.

## How the GLES backend works

`render_gles.c` keeps a GL context on its own worker thread (EGL contexts are
per-thread, and libnx wants all GL on one thread). The GE interpreter hands it
draw commands; the backend:

1. uploads the dirty rectangle of the guest framebuffer into a colour texture,
2. renders into a 480×272 FBO (colour + depth) with the ported PSP fragment
   shader — texture fetch/CLUT decode, alpha/colour tests, blend modes and the
   clear mode all happen in the shader,
3. reads the dirty rectangle back into guest VRAM, so a guest that reads VRAM
   after a draw (render-to-texture, GE readback) sees the right pixels.

`present()` waits for the worker, and `finish()` is a barrier, so the frame is
complete before the display is published — the same contract the software
renderer keeps.

On the Switch the backend also **owns the presentation** (`PSPRECOMP_GLES_OWN_PRESENT`,
set for `ES_SWITCH` in `psprecomp/CMakeLists.txt`): the GL worker creates its ES3
context on SDL's window surface (SDL uses the console's nwindow) and, at
`present()`, blits the finished FBO to the window's back buffer (aspect fit,
black bars) and calls `SDL_GL_SwapWindow`. `window.c` sees
`psp_render_direct_live()` and skips the SDL renderer and the per-frame texture
copy, so there is a single GL context, no readback of the drawn frame into guest
VRAM and no second GL context competing for the window. That per-batch readback
was both slow and the cause of GPU faults in emulators (and is the reason the
console build does not copy the frame per draw); guest VRAM therefore does not
hold the drawn frame in this mode, which only matters to the host's own
screenshot/capture paths, not to the game.

## Audio

The guest is a 44.1 kHz stereo PSP soundtrack. On the Switch the output is the
console's `audout` service, which is fixed at **48 kHz stereo S16**
(`psprecomp/src/hle/audio_hist.c`, the `__SWITCH__` section): a thread of our
own takes the mixed 44.1 kHz guest rings, resamples them to 48 kHz with 4-point
cubic interpolation and keeps three 512-frame (10.7 ms) page-aligned audout
buffers in flight. `audoutWaitPlayFinish` paces that thread, so the guest-side
ring pacing (`psp_audio_wait`) sees one steady consumer and stays locked to the
song: keysounds and BGM are mixed sample-aligned from the same rings. The SDL
`switch` audio driver is not used (it ran a 44.1 kHz voice on the 48 kHz
renderer with two small wave buffers and its callback stalled under load, which
is what produced crackle and drift in the emulator); desktop builds keep the
SDL audio path unchanged.

`EMOTIONALSENSE_TRACE_AUDIO=1` (compile-time env, e.g. for a dev build) makes
the sink log one line per second and active channel: ring level against the
prefill target, callbacks per second, underrun count, queue latency and scene;
`audio: underrun ...` marks a channel that ran dry.

## Running under Ryujinx

The built `.nro` runs in Ryujinx (tested with Ryubing 1.4.0, Vulkan, NVIDIA).
Put `EmotionalSense-P3-data/` on the emulated SD card at
`sdcard/switch/EmotionalSense-P3-data` (a directory junction works) and launch
`EmotionalSense-P3.nro` from the emulator.

Ryujinx's default input profile maps the host keyboard to an emulated Pro
Controller, but the game reads the Switch controller (and the HID keyboard when
Ryujinx has `"enable_keyboard": true` in `Config.json`). With the keyboard
enabled the guest's SDL keyboard gives: arrows = D-pad, `Z` = cross,
`X` = circle, `A` = square, `S` = triangle, `Q`/`W` = L/R, and `Enter` = START.
Ryujinx's Avalonia window can swallow `Enter`, so map `button_plus` (the `+`
button, which is PSP START on the controller path) to an ordinary key, e.g.
`"button_plus": "P"`, in the `input_config` entry of `Config.json`. With that,
the flow is: title screen -> `P` (START) -> mode select -> `Z` (Yes) -> song
select -> `P` (START) -> gameplay.

Do not run two emulator instances at once: a leftover instance keeps playing in
the background and its window covers the new one.

## Diagnostics on the console

If `sdmc:/switch/es-debug` exists (an empty file is enough), all diagnostic
output goes to `sdmc:/switch/es-debug.log` and the log is turned on, with the
frame-rate trace (one line per guest second), the input trace (every change
of the pressed buttons, plus `triggers=.. hook=..` and `2t: triggers as
stick=.. (option stick=.., scene=.., style=..)` when a trigger is held, and
`dpad: left side track=.. (option=.., scene=.., style=.., ax=.., paused=..)`
/ `input[...]: dpad 0080 -> left track face 8000 (ax=0)` when the D-pad option
is on), the
build stamp (`build: EmotionalSense-P3 0.5.0 (<date> <time>)`) and the UMD
disc-check verdict (`umd: check ... a2=.. a3=.. a4=..`, see
[`docs/anti-copy.md`](anti-copy.md)) enabled. That is enough to see whether the
game is looping (60 vblanks/s), whether the buttons arrive, whether the build
on the card is the new one, whether `Triggers in .2T modes` / `D-pad for the
left side track` reach their hooks in a song, and whether the game's anti-copy timing
check passes. Delete the marker file for normal play.
