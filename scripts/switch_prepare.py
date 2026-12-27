#!/usr/bin/env python3
"""Prepare the game data and generated C for the Nintendo Switch build.

This is the PC-side half of the Switch port (the console cannot run the
launcher's bundled compiler):

    ISO/CHD/CSO --extract--> <data>/disc/PSP_GAME/...
                --pspdecrypt--> <data>/module/eboot.raw.elf
                --relocate--> <data>/module/eboot.elf
                --allegrexrecomp--> <data>/gen/djmax_*.c

The generated C is then compiled into the .nro by the switch build script
(scripts/switch_build.py), and the data folder (disc/, module/, ms/) is copied
to the SD card as sdmc:/switch/EmotionalSense-P3-data.

Nothing from the game is written into the repository; everything goes into the
data directory you choose (default: ./data-switch).

    python scripts/switch_prepare.py --iso game.iso --data data-switch ^
        --pspdecrypt build-tools/pspdecrypt.exe ^
        --recompiler build-tools/allegrexrecomp.exe
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "launcher"))

from es_pipeline import Iso9660, PipelineError, parse_sfo  # noqa: E402
import es_edition  # noqa: E402
import es_prxreloc  # noqa: E402


def run(cmd, cwd=None):
    p = subprocess.run([str(c) for c in cmd], cwd=str(cwd) if cwd else None,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    if p.returncode != 0:
        raise PipelineError(f"{Path(str(cmd[0])).name} failed ({p.returncode}):\n{p.stdout[-2000:]}")
    return p.stdout


def find_iso_file(iso: Iso9660, name: str):
    for e in iso.walk():
        if not e.is_dir and e.path == name:
            return e
    return None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--iso", required=True, type=Path)
    ap.add_argument("--data", type=Path, default=ROOT / "data-switch", help="data root (default ./data-switch)")
    ap.add_argument("--edition", help="edition key (default: from the disc's PARAM.SFO)")
    ap.add_argument("--pspdecrypt", type=Path, default=ROOT / "build-tools" / "pspdecrypt.exe")
    ap.add_argument("--recompiler", type=Path, default=ROOT / "build-tools" / "allegrexrecomp.exe")
    ap.add_argument("--force", action="store_true", help="extract/decrypt/recompile again even if already done")
    a = ap.parse_args()

    iso_path = a.iso.expanduser().resolve()
    data_root = a.data.expanduser().resolve()
    if not iso_path.is_file():
        print(f"ERROR: ISO not found: {iso_path}", file=sys.stderr)
        return 1
    for tool, what in ((a.pspdecrypt, "pspdecrypt"), (a.recompiler, "allegrexrecomp")):
        if not tool.is_file():
            print(f"ERROR: {what} not found: {tool}", file=sys.stderr)
            return 1

    t0 = time.time()
    iso = Iso9660(iso_path)
    try:
        entries = [e for e in iso.walk() if not e.is_dir]
        sfo_e = next((e for e in entries if e.path == "PSP_GAME/PARAM.SFO"), None)
        if not sfo_e:
            raise PipelineError("PSP_GAME/PARAM.SFO not found: not a PSP game image")
        sfo = parse_sfo(iso.read_file(sfo_e))
        ed = es_edition.identify(sfo)
        if ed is None or not ed.supported:
            ident = f"{sfo.get('DISC_ID', '?')} {sfo.get('DISC_VERSION', '?')} / {sfo.get('APP_VER', '?')}"
            raise PipelineError(f"not a supported DJMAX Portable 3 edition: {ident}")
        key = ed.key
        if a.edition and a.edition != key:
            raise PipelineError(f"the disc is edition {key}, not {a.edition}")
        if es_edition.is_update(key):
            raise PipelineError("update editions (kr102/us101) are not supported by switch_prepare yet; use the base disc")

        edata = es_edition.edition_dir(data_root, key)
        disc = edata / "disc"
        edata.mkdir(parents=True, exist_ok=True)
        (edata / "ms").mkdir(parents=True, exist_ok=True)
        print(f"edition: {key} ({ed.disc_id}), data: {edata}")

        # 1. extract the disc tree (skipping files already extracted at the same size)
        total = sum(e.size for e in entries) or 1
        done = 0
        last = time.time()
        for e in entries:
            dest = disc / e.path
            if a.force or not (dest.is_file() and dest.stat().st_size == e.size):
                iso.extract(e, dest, lambda n: None)
            done += e.size
            if time.time() - last > 5:
                print(f"  extract {done * 100 // total}% ({done >> 20} / {total >> 20} MiB)", flush=True)
                last = time.time()
        es_edition.write_disc_lba(edata, key, es_edition.lbas_of(entries))
        (edata / ".extracted.json").write_text(json.dumps({"sha256": "switch-prepare", "size": iso_path.stat().st_size}))
        print(f"  disc extracted: {total >> 20} MiB in {time.time() - t0:.1f}s", flush=True)
    finally:
        iso.close()

    # 2. decrypt EBOOT.BIN (pspdecrypt is a separate GPL-3.0 program) and relocate it
    eboot = disc / "PSP_GAME" / "SYSDIR" / "EBOOT.BIN"
    moddir = edata / "module"
    moddir.mkdir(parents=True, exist_ok=True)
    raw = moddir / "eboot.raw.elf"
    elf = moddir / "eboot.elf"
    if a.force or not raw.is_file():
        run([a.pspdecrypt, eboot, "-o", raw])
    blob = raw.read_bytes()
    if blob[:4] != b"\x7fELF":
        raise PipelineError("pspdecrypt did not produce an ELF")
    got = hashlib.sha256(blob).hexdigest()
    if got != ed.sha256:
        raise PipelineError(f"decrypted module sha256 {got} is not the {key} build ({ed.sha256})")
    print("  decrypted module matches the edition hash")
    if a.force or not elf.is_file():
        out, st = es_prxreloc.relocate(blob)
        elf.write_bytes(out)
        print(f"  relocated: {st['total']} relocations ({st['applied']} applied)")

    # 3. static recompile to C
    work = edata / "work"
    work.mkdir(parents=True, exist_ok=True)
    gen = edata / "gen"
    tmp = edata / "gen.new"
    if a.force or not any(gen.glob("djmax_*.c")):
        run([a.recompiler, "funcs", elf], cwd=work)
        if tmp.exists():
            shutil.rmtree(tmp)
        tmp.mkdir(parents=True)
        tab = (ROOT / "game" / "editions" / f"{key}.h").read_text()
        import re
        externs = []
        for addr in re.findall(r"^#define ES_FN_\w+\s+([0-9A-Fa-f]{8})", tab, re.M):
            externs += ["--extern", "psp_func_" + addr]
        out = run([a.recompiler, "emit", elf, tmp, "djmax"] + externs, cwd=work)
        gen.mkdir(parents=True, exist_ok=True)
        names = {p.name for p in tmp.iterdir()}
        for old in gen.iterdir():
            if old.name not in names:
                old.unlink()
        for p in tmp.iterdir():
            dst = gen / p.name
            if not dst.exists() or dst.read_bytes() != p.read_bytes():
                shutil.copy2(p, dst)
        shutil.rmtree(tmp)
        print("  recompiled:", out.strip().splitlines()[-1] if out.strip() else "ok")
    n = len(list(gen.glob("djmax_*.c")))
    print(f"generated C: {n} files in {gen}")
    print(f"done in {time.time() - t0:.1f}s")
    print("next: python scripts/switch_build.py --data \"" + str(data_root) + "\"")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except PipelineError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        sys.exit(1)
