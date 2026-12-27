#!/usr/bin/env python3
"""Package the built game as an installable Nintendo Switch title (.nsp).

The homebrew-menu .nro (scripts/switch_build.py) is a file you copy to the SD
card and open from hbmenu.  An .nsp is installed into the console (DBI,
Goldleaf, Awoo, ...) and then appears as a normal title on the home menu, with
the icon, the full application memory pool and no "applet mode" limits.

This script turns the same ELF the .nro is made from into the three parts an
installed homebrew title is made of, then packs them with hacBrewPack:

    main                  the program as an NSO (elf2nso)
    main.npdm             the process descriptor (switch/npdm.json + npdmtool):
                          application, application pool, all services and full
                          filesystem access
    control.nacp + icon   the name, the title id and the 256x256 JPEG icon

Requirements:
    * a built ELF (run scripts/switch_build.py first)
    * devkitPro tools: elf2nso, npdmtool, nacptool
    * hacBrewPack (https://github.com/rlaphoenix/hacBrewPack, built with make)
    * the player's own prod.keys (for the console's NCA keys)

Game data:
    By default the .nsp is small and the game reads its data from the SD card
    exactly like the .nro does: sdmc:/switch/EmotionalSense-P3-data/ (disc/,
    module/eboot.elf, ms/).  With --embed-data DATA_DIR the disc tree and the
    module are also packed into the title's RomFS, so a freshly installed
    title starts with nothing on the SD card but its save/log folder
    (sdmc:/switch/EmotionalSense-P3-data/ms).  That .nsp is around the size of
    the disc data (1.7 GB for KR 1.00) and needs a larger install space.

Typical use, from the repository root on Windows:

    python scripts/switch_nsp.py --build-dir build-switch \
        --hacbrewpack ../emu/tools/hacBrewPack/hacbrewpack.exe \
        --keys C:/Users/me/Downloads/prod.keys

    python scripts/switch_nsp.py --build-dir build-switch --embed-data data-switch \
        --hacbrewpack ../emu/tools/hacBrewPack/hacbrewpack.exe \
        --keys C:/Users/me/Downloads/prod.keys

Environment: DEVKITPRO (default C:/devkitPro or /opt/devkitpro), HACBREWPACK
and PROD_KEYS may stand in for --hacbrewpack and --keys.
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# The title id of the installed port.  Homebrew titles live in
# 0x0100000000000000-0x01ffffffffffffff; this one stays clear of the retail
# range and of the ids the common homebrew loaders use.
TITLE_ID = "0100d1a0b3c00000"
APP_TITLE = "EmotionalSense-P3"
APP_AUTHOR = "burnermanx / Switch port"
APP_VERSION = "0.5.0"          # keep in sync with project(... VERSION) in CMakeLists.txt
NPDS_JSON = ROOT / "switch" / "npdm.json"
ICON = ROOT / "switch" / "icon.jpg"


def find_tool(name: str, devkitpro: str, extra=()) -> str | None:
    found = shutil.which(name)
    if found:
        return found
    dirs = list(extra) + [
        str(Path(devkitpro) / "tools" / "bin"),
        "C:/devkitPro/tools/bin",
        "/opt/devkitpro/tools/bin",
    ]
    for d in dirs:
        for ext in ("", ".exe"):
            p = Path(d) / (name + ext)
            if p.is_file():
                return str(p)
    return None


def run(cmd, cwd=None) -> None:
    print("+ " + " ".join(str(c) for c in cmd), flush=True)
    p = subprocess.run([str(c) for c in cmd], cwd=str(cwd) if cwd else None)
    if p.returncode != 0:
        raise SystemExit(f"command failed ({p.returncode}): {cmd[0]}")


def junction_or_link(link: Path, target: Path) -> None:
    """Make `link` point at the directory `target` (no copy of the data)."""
    if os.name == "nt":
        p = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(target)],
                           capture_output=True, text=True)
        if p.returncode != 0:
            shutil.copytree(target, link)
    else:
        try:
            os.symlink(target, link, target_is_directory=True)
        except OSError:
            shutil.copytree(target, link)


def stage_romfs(data_dir: Path, romfs: Path) -> None:
    """disc/ + module/eboot.elf (+ disc_lba.txt) as the program RomFS tree."""
    disc = data_dir / "disc"
    if not disc.is_dir():
        raise SystemExit(f"ERROR: {disc} is missing")
    elf = data_dir / "module" / "eboot.elf"
    if not elf.is_file():
        raise SystemExit(f"ERROR: {elf} is missing")
    romfs.mkdir(parents=True)
    junction_or_link(romfs / "disc", disc)
    (romfs / "module").mkdir()
    shutil.copy2(elf, romfs / "module" / "eboot.elf")
    lba = data_dir / "disc_lba.txt"
    if lba.is_file():
        shutil.copy2(lba, romfs / "disc_lba.txt")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--build-dir", type=Path, default=ROOT / "build-switch",
                    help="CMake build directory holding game/EmotionalSense-P3-game (default ./build-switch)")
    ap.add_argument("--dist", type=Path, default=ROOT / "dist",
                    help="folder for the .nsp (default ./dist)")
    ap.add_argument("--output", default=None,
                    help="output .nsp path (default: <dist>/EmotionalSense-P3.nsp, or "
                         "<dist>/EmotionalSense-P3-full.nsp with --embed-data)")
    ap.add_argument("--hacbrewpack", default=os.environ.get("HACBREWPACK"),
                    help="path to hacbrewpack(.exe); or set HACBREWPACK")
    ap.add_argument("--keys", default=os.environ.get("PROD_KEYS"),
                    help="path to the console's prod.keys; or set PROD_KEYS")
    ap.add_argument("--embed-data", type=Path, default=None, metavar="DATA_DIR",
                    help="pack DATA_DIR/disc and DATA_DIR/module/eboot.elf into the title's RomFS "
                         "(self-contained .nsp, about the size of the disc data)")
    ap.add_argument("--keep-work", action="store_true", help="keep the staging folder (build-dir/nsp)")
    a = ap.parse_args()

    devkitpro = os.environ.get("DEVKITPRO") or ("C:/devkitPro" if os.name == "nt" else "/opt/devkitpro")
    build_dir = a.build_dir.expanduser().resolve()
    dist = a.dist.expanduser().resolve()
    elf = build_dir / "game" / "EmotionalSense-P3-game"
    if not elf.is_file():
        print(f"ERROR: {elf} is missing. Run scripts/switch_build.py first.", file=sys.stderr)
        return 1
    if not a.hacbrewpack:
        print("ERROR: --hacbrewpack (or HACBREWPACK) is required: path to hacbrewpack(.exe).\n"
              "       Build it from https://github.com/rlaphoenix/hacBrewPack (make).", file=sys.stderr)
        return 1
    hacbrewpack = Path(a.hacbrewpack).expanduser().resolve()
    if not hacbrewpack.is_file():
        print(f"ERROR: {hacbrewpack} not found.", file=sys.stderr)
        return 1
    if not a.keys:
        print("ERROR: --keys (or PROD_KEYS) is required: the console's prod.keys.", file=sys.stderr)
        return 1
    keys = Path(a.keys).expanduser().resolve()
    if not keys.is_file():
        print(f"ERROR: {keys} not found.", file=sys.stderr)
        return 1
    for f in (NPDS_JSON, ICON):
        if not f.is_file():
            print(f"ERROR: {f} is missing.", file=sys.stderr)
            return 1

    elf2nso = find_tool("elf2nso", devkitpro)
    npdmtool = find_tool("npdmtool", devkitpro)
    nacptool = find_tool("nacptool", devkitpro)
    for name, tool in (("elf2nso", elf2nso), ("npdmtool", npdmtool), ("nacptool", nacptool)):
        if not tool:
            print(f"ERROR: {name} not found (is devkitPro installed?).", file=sys.stderr)
            return 1

    embed = a.embed_data.expanduser().resolve() if a.embed_data else None
    if embed is not None and not embed.is_dir():
        print(f"ERROR: --embed-data {embed} is not a directory.", file=sys.stderr)
        return 1
    if a.output:
        out_nsp = Path(a.output).expanduser().resolve()
    else:
        out_nsp = dist / ("EmotionalSense-P3-full.nsp" if embed else "EmotionalSense-P3.nsp")

    work = build_dir / "nsp"
    if work.exists():
        # rmdir on a junction removes the link, not the data it points at.
        for sub in ("romfs",):
            link = work / sub / "disc"
            if link.exists() or link.is_symlink():
                if os.name == "nt":
                    subprocess.run(["cmd", "/c", "rmdir", str(link)], capture_output=True)
                else:
                    link.unlink()
        shutil.rmtree(work)
    exefs = work / "exefs"
    control = work / "control"
    exefs.mkdir(parents=True)
    control.mkdir(parents=True)

    # --- the three parts of an installed homebrew title --------------------
    print("== elf2nso: exefs/main")
    run([elf2nso, str(elf), str(exefs / "main")])
    print("== npdmtool: exefs/main.npdm")
    run([npdmtool, str(NPDS_JSON), str(exefs / "main.npdm")])
    print("== nacptool: control/control.nacp")
    run([nacptool, "--create", APP_TITLE, APP_AUTHOR, APP_VERSION,
         str(control / "control.nacp"), f"--titleid={TITLE_ID.upper()}"])
    shutil.copy2(ICON, control / "icon_AmericanEnglish.dat")

    # --- optional: the disc tree and module in the program RomFS ----------
    cmd = [
        str(hacbrewpack),
        "--keyset", str(keys),
        "--exefsdir", str(exefs),
        "--controldir", str(control),
        "--nologo",
        "--tempdir", str(work / "temp"),
        "--ncadir", str(work / "nca"),
        "--nspdir", str(work / "out"),
        "--titleid", TITLE_ID.upper(),
        "--titlename", APP_TITLE,
        "--titlepublisher", APP_AUTHOR,
    ]
    if embed is not None:
        romfs = work / "romfs"
        print("== staging RomFS (disc/ + module/eboot.elf)")
        stage_romfs(embed, romfs)
        cmd += ["--romfsdir", str(romfs)]
    else:
        cmd += ["--noromfs"]
    print("== hacbrewpack: NSP")
    run(cmd, cwd=work)

    produced = work / "out" / f"{TITLE_ID}.nsp"
    if not produced.is_file():
        print(f"ERROR: hacBrewPack finished but {produced} is missing.", file=sys.stderr)
        return 1
    out_nsp.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(produced, out_nsp)

    if not a.keep_work:
        link = work / "romfs" / "disc"
        if link.exists() or link.is_symlink():
            if os.name == "nt":
                subprocess.run(["cmd", "/c", "rmdir", str(link)], capture_output=True)
            else:
                link.unlink()
        shutil.rmtree(work, ignore_errors=True)

    size = out_nsp.stat().st_size
    print(f"\nbuilt: {out_nsp} ({size / (1024 * 1024):.1f} MiB)")
    print(f"title id {TITLE_ID}  ({'data embedded in RomFS' if embed else 'data on the SD card'})")
    if embed is None:
        print("The game reads sdmc:/switch/EmotionalSense-P3-data/ (disc/, module/eboot.elf, ms/);")
        print("saves and logs are written to the same folder.")
    else:
        print("The disc and module are inside the title; saves and logs go to")
        print("sdmc:/switch/EmotionalSense-P3-data/ms.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
