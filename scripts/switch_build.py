#!/usr/bin/env python3
"""Build the Nintendo Switch .nro and assemble an SD-card folder.

This is the second half of the Switch port (scripts/switch_prepare.py is the
first). It configures and builds the CMake tree with the Switch toolchain, then
copies the .nro and the runtime data into a ready-to-copy folder:

    dist/
      EmotionalSense-P3.nro                 -> sdmc:/switch/EmotionalSense-P3.nro
      EmotionalSense-P3-data/               -> sdmc:/switch/EmotionalSense-P3-data/
        disc/                               the extracted disc tree
        module/eboot.elf                    the decrypted, relocated module
        ms/                                 the memory-stick folder (saves)
      README-SD.txt                         install notes

The generated C (djmax_*.c) is a build input only and is not copied: the data
folder holds just what the console reads at run time. Nothing from the game is
written into the repository.

Typical use, after scripts/switch_prepare.py has produced the data folder:

    python scripts/switch_build.py --data data-switch

Environment:
    DEVKITPRO   devkitPro root (default C:/devkitPro, or /opt/devkitpro)
    PATH        must contain cmake, ninja and the devkitPro tools (msys2 mingw
                on Windows; the script also tries well-known locations)
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# The runtime data the console reads. gen/ (the generated C) is a compile-time
# input and is deliberately left out of the SD folder.
RUNTIME_DATA = ("disc", "module", "ms")

README = """\
EmotionalSense-P3 -- DJMAX Portable 3 (Nintendo Switch port)
============================================================

Homebrew menu (.nro) -- copy onto the SD card:

    EmotionalSense-P3.nro        -> sdmc:/switch/EmotionalSense-P3.nro
    EmotionalSense-P3-data/      -> sdmc:/switch/EmotionalSense-P3-data/

So the card ends up as:

    sdmc:/switch/EmotionalSense-P3.nro
    sdmc:/switch/EmotionalSense-P3-data/disc/...
    sdmc:/switch/EmotionalSense-P3-data/module/eboot.elf
    sdmc:/switch/EmotionalSense-P3-data/ms/            (saves are written here)

Launch it from the homebrew menu (album -> hold R -> hbmenu, or a forwarder).

Installed title (.nsp, built by scripts/switch_nsp.py) -- install with DBI,
Goldleaf, Awoo or any other title installer, then start it from the home menu:

    EmotionalSense-P3.nsp        small NSP (title id 0100d1a0b3c00000). The game
                                 reads the SAME SD folder as the .nro:
                                 sdmc:/switch/EmotionalSense-P3-data/ (disc/,
                                 module/eboot.elf, ms/); saves stay there.
    EmotionalSense-P3-full.nsp   self-contained NSP: disc/ and module/ are packed
                                 into the title's RomFS (about 1.7 GB). A fresh
                                 install needs nothing on the SD card; saves and
                                 logs go to sdmc:/switch/EmotionalSense-P3-data/.
                                 If that folder already holds a full SD data tree
                                 (disc/ + module/), it is used instead of RomFS.

In-game Options: on the title screen press SELECT (Backspace on the keyboard,
Back or Minus on a controller) to open the options menu. L / R switch tabs,
the arrows move and change rows, the confirm button enters or toggles, and
SELECT / cancel closes. Changes are saved to
sdmc:/switch/EmotionalSense-P3-data/launcher.json. Most options take effect the
next time the game starts; the live Controls rows (Triggers in .2T modes,
D-pad for the left side track, Button symbols) apply at once. Only options that
work on the Switch are shown (Audio, Controls, Game rules, General); the
PC/Android renderer and window options are left out.

Both NSPs run as a normal home-menu title with the full application memory
pool, so no "Override applications memory" is needed. Installing them needs
CFW (Atmosphere) that allows homebrew titles; they are not signed by Nintendo.

The player supplies their own game data; nothing copyrighted is shipped.

The game needs about the whole 4 GB of RAM. If the .nro fails to load or the
homebrew menu warns about memory, launch it as a title (the .nsp, a forwarder,
or "Override applications memory" for a title) rather than through hbmenu. The
build defaults to the GLES renderer.
"""


def find_tool(name: str, extra_dirs=()) -> str | None:
    """Find an executable on PATH or in the given directories."""
    found = shutil.which(name)
    if found:
        return found
    for d in extra_dirs:
        for ext in ("", ".exe", ".bat", ".cmd"):
            p = Path(d) / (name + ext)
            if p.is_file():
                return str(p)
    return None


def resolve_gen_dir(data_root: Path) -> Path | None:
    """Find the folder holding the generated djmax_*.c.

    switch_prepare.py writes it to <edition>/gen; kr100 (the base disc) is the
    data root itself, the other editions live under <data>/editions/<key>/gen.
    """
    candidates = [data_root / "gen"]
    ed = data_root / "editions"
    if ed.is_dir():
        candidates += sorted(p / "gen" for p in ed.iterdir() if p.is_dir())
    for c in candidates:
        if c.is_dir() and any(c.glob("djmax_*.c")):
            return c
    return None


def resolve_edition_dir(data_root: Path, gen_dir: Path) -> Path:
    """The folder that holds disc/, module/, ms/ (the parent of gen/)."""
    return gen_dir.parent


def run(cmd, env, cwd=None):
    print("+ " + " ".join(str(c) for c in cmd), flush=True)
    p = subprocess.run([str(c) for c in cmd], cwd=str(cwd) if cwd else None, env=env)
    if p.returncode != 0:
        raise SystemExit(f"command failed ({p.returncode}): {cmd[0]}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--data", type=Path, default=ROOT / "data-switch",
                    help="data root from switch_prepare.py (default ./data-switch)")
    ap.add_argument("--build-dir", type=Path, default=ROOT / "build-switch",
                    help="CMake build directory (default ./build-switch)")
    ap.add_argument("--dist", type=Path, default=ROOT / "dist",
                    help="output folder for the SD files (default ./dist)")
    ap.add_argument("--build-type", default="Release", help="CMake build type (default Release)")
    ap.add_argument("--jobs", "-j", type=int, default=0, help="parallel build jobs (default: all cores)")
    ap.add_argument("--configure", action="store_true",
                    help="run CMake configure again even if the build dir is already set up")
    ap.add_argument("--clean", action="store_true", help="delete the build dir first")
    ap.add_argument("--no-dist", action="store_true", help="only build the .nro; do not assemble dist/")
    a = ap.parse_args()

    data_root = a.data.expanduser().resolve()
    build_dir = a.build_dir.expanduser().resolve()
    dist = a.dist.expanduser().resolve()

    gen_dir = resolve_gen_dir(data_root)
    if gen_dir is None:
        print(f"ERROR: no generated C (djmax_*.c) under {data_root}.\n"
              f"       Run scripts/switch_prepare.py first.", file=sys.stderr)
        return 1
    edata = resolve_edition_dir(data_root, gen_dir)
    elf = edata / "module" / "eboot.elf"
    if not elf.is_file():
        print(f"ERROR: {elf} is missing; run scripts/switch_prepare.py first.", file=sys.stderr)
        return 1
    print(f"generated C: {gen_dir}")
    print(f"edition dir: {edata}")

    # --- environment: devkitPro + a cmake/ninja on PATH --------------------
    devkitpro = os.environ.get("DEVKITPRO") or ("C:/devkitPro" if os.name == "nt" else "/opt/devkitpro")
    env = dict(os.environ)
    env["DEVKITPRO"] = devkitpro
    devkit_bin = str(Path(devkitpro) / "tools" / "bin")
    search = [devkit_bin, "C:/msys64/mingw64/bin", "C:/msys64/usr/bin",
              str(Path(devkitpro) / "msys2" / "usr" / "bin")]
    if os.name == "nt":
        env["PATH"] = ";".join(search + [env.get("PATH", "")])
    else:
        env["PATH"] = ":".join(search + [env.get("PATH", "")])

    cmake = find_tool("cmake", search)
    ninja = find_tool("ninja", search)
    if not cmake:
        print("ERROR: cmake not found (put it on PATH, e.g. C:/msys64/mingw64/bin).", file=sys.stderr)
        return 1
    if not ninja:
        print("ERROR: ninja not found (install it or put it on PATH).", file=sys.stderr)
        return 1
    print(f"cmake: {cmake}\nninja: {ninja}\nDEVKITPRO: {devkitpro}")

    toolchain = ROOT / "cmake" / "switch-toolchain.cmake"

    # --- configure ---------------------------------------------------------
    if a.clean and build_dir.exists():
        shutil.rmtree(build_dir)
    need_configure = a.configure or not (build_dir / "CMakeCache.txt").is_file()
    if need_configure:
        run([cmake, "-S", ROOT, "-B", build_dir, "-G", "Ninja",
             f"-DCMAKE_TOOLCHAIN_FILE={toolchain}",
             f"-DCMAKE_BUILD_TYPE={a.build_type}",
             f"-DEMOTIONALSENSE_GEN_DIR={gen_dir}"], env)
    else:
        # keep the gen dir in sync with the one this run resolved
        run([cmake, "-S", ROOT, "-B", build_dir, f"-DEMOTIONALSENSE_GEN_DIR={gen_dir}"], env)

    # --- build -------------------------------------------------------------
    jobs = a.jobs if a.jobs > 0 else (os.cpu_count() or 4)
    run([cmake, "--build", build_dir, "--parallel", str(jobs)], env)

    nro = build_dir / "game" / "EmotionalSense-P3.nro"
    if not nro.is_file():
        print(f"ERROR: build finished but {nro} is missing.", file=sys.stderr)
        return 1
    print(f"\nbuilt: {nro} ({nro.stat().st_size >> 20} MiB)")

    if a.no_dist:
        return 0

    # --- assemble the SD folder -------------------------------------------
    # Only the files this script owns are replaced; the .nsp files from
    # scripts/switch_nsp.py (one of them is about 1.7 GB) are left in dist/.
    dist_data = dist / "EmotionalSense-P3-data"
    if dist_data.exists():
        shutil.rmtree(dist_data)
    dist.mkdir(parents=True, exist_ok=True)
    shutil.copy2(nro, dist / "EmotionalSense-P3.nro")

    dist_data.mkdir()
    for name in RUNTIME_DATA:
        src = edata / name
        if not src.exists():
            if name == "ms":
                (dist_data / "ms").mkdir()
                continue
            print(f"WARNING: {src} is missing; the dist will be incomplete.", file=sys.stderr)
            continue
        if name == "module":
            # only the relocated module is read at run time; the raw ELF is a
            # build intermediate and is left out.
            dst = dist_data / "module"
            dst.mkdir()
            shutil.copy2(src / "eboot.elf", dst / "eboot.elf")
        elif src.is_dir():
            shutil.copytree(src, dist_data / name)
        else:
            shutil.copy2(src, dist_data / name)
    # disc_lba.txt sits beside disc/ for editions that ship one (kr100 has none).
    lba = edata / "disc_lba.txt"
    if lba.is_file():
        shutil.copy2(lba, dist_data / "disc_lba.txt")

    (dist / "README-SD.txt").write_text(README, encoding="utf-8")

    # A quick size report so the user knows what goes on the card.
    def dir_size(p: Path) -> int:
        return sum(f.stat().st_size for f in p.rglob("*") if f.is_file())
    print(f"dist: {dist}")
    print(f"  EmotionalSense-P3.nro   {nro.stat().st_size >> 20} MiB")
    print(f"  EmotionalSense-P3-data  {dir_size(dist_data) >> 20} MiB")
    print("\nCopy EmotionalSense-P3.nro and EmotionalSense-P3-data/ to sdmc:/switch/.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
