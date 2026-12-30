#!/usr/bin/env python3
"""Run games unattended on the PC twin of the emulator and collect pictures.

The PC build (build_pc_dx8.bat -> PS1emu_pc_dx8.exe) runs the same PS1 core and
the same renderer logic as the Xbox build. This script starts it hidden and
muted, presses scripted buttons, saves the picture at chosen frames and makes a
contact sheet per game, so rendering problems can be looked at and re-checked
without a console.

    python tools/pc_harness.py run  <disc> [--out DIR] [--frames N] [--shots SPEC]
                                    [--keys SPEC] [--region 0|1|2] [--pgxp N]
    python tools/pc_harness.py batch <folder-or-list.txt> [--out DIR] [same options]

  --frames  emulated frames to run (default 3600 = one minute of game time)
  --shots   "600,900,1200+8": frames to save; "+N" saves N presents in a row
            (default: every 300 frames, plus an 8-frame burst near the end)
  --keys    "start:600-620,cross:900-905": buttons held between those frames.
            Default presses Start and Cross now and then to get past title screens.
  --region  0 NTSC-U, 1 NTSC-J, 2 PAL. Default: from the disc serial if it can
            be read from a file named like "... [SLUS-00493].chd", else NTSC-U.

Needs: the exe built, SCPH1001.BIN (path in PS1_BIOS or beside the exe), Pillow.
What it cannot show: Xbox-only behaviour (NV2A, 64 MB memory, speed, audio).
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw

ROOT = Path(__file__).resolve().parents[1]
EXE = ROOT / "PS1emu_pc_dx8.exe"
DISC_EXT = (".chd", ".cue", ".bin", ".iso", ".img")
REGION_BY_PREFIX = {"SLUS": 0, "SCUS": 0, "SLPS": 1, "SLPM": 1, "SCPS": 1, "SIPS": 1, "SLES": 2, "SCES": 2}


def default_shots(frames):
    pts = [str(f) for f in range(300, frames - 60, 300)]
    pts.append("%d+8" % (frames - 40))
    return ",".join(pts)


def default_keys(frames):
    # Start, then Cross, repeated: enough to leave most logos, titles and first menus.
    keys = []
    for f in range(700, frames, 420):
        keys.append("start:%d-%d" % (f, f + 6))
        keys.append("cross:%d-%d" % (f + 200, f + 206))
    return ",".join(keys)


def find_bios():
    for p in (os.environ.get("PS1_BIOS"), ROOT / "SCPH1001.BIN", ROOT / "Media" / "SCPH1001.BIN"):
        if p and Path(p).is_file():
            return Path(p)
    sys.exit("SCPH1001.BIN not found: set PS1_BIOS to its path")


def safe_name(disc):
    return re.sub(r"[^A-Za-z0-9._-]+", "_", Path(disc).stem).strip("_")


def run_one(disc, out_root, args, serial=None):
    disc = Path(disc)
    out = Path(out_root) / safe_name(disc)
    out.mkdir(parents=True, exist_ok=True)
    for old in list(out.glob("shot_*.bmp")) + list(out.glob("shot_*.png")) + list(out.glob("vram_*.*")):
        old.unlink()
    bios = find_bios()
    if not (out / "SCPH1001.BIN").exists():
        shutil.copyfile(bios, out / "SCPH1001.BIN")

    region = args.region
    if region is None:
        m = re.search(r"([A-Z]{4})-\d{5}", serial or disc.name)
        region = REGION_BY_PREFIX.get(m.group(1), 0) if m else 0
    env = dict(os.environ, PS1_HIDE="1", PS1_MUTE="1", PS1_NO_OVERLAY="1",
               PS1_STOP_AT=str(args.frames), PS1_SHOTS=args.shots or default_shots(args.frames),
               PS1_KEYS=default_keys(args.frames) if args.keys is None else args.keys,
               PS1_REGION=str(region), PS1_PGXP=str(args.pgxp))
    if args.cycmult:
        env["PS1_CYCMULT"] = str(args.cycmult)
    if args.vram:
        env["PS1_VRAMSHOTS"] = "1"
    if args.trace:
        env["PS1_TRACE"] = args.trace
    if args.wav:
        env["PS1_WAV"] = "sound.wav"
    if args.swap:
        env["PS1_SWAP"] = args.swap
        env["PS1_DISCLOG"] = "1"
    t0 = time.time()
    status = "ok"
    with open(out / "run.log", "w") as log:
        try:
            r = subprocess.run([str(EXE), str(disc)], cwd=out, env=env, stdout=log,
                               stderr=subprocess.STDOUT, timeout=args.timeout)
            if r.returncode:
                status = "exit %d" % r.returncode
        except subprocess.TimeoutExpired:
            status = "timeout"
    secs = time.time() - t0

    shots = []
    for bmp in sorted(out.glob("shot_*.bmp")):
        png = bmp.with_suffix(".png")
        with Image.open(bmp) as im:
            im.convert("RGB").save(png, optimize=True)
        bmp.unlink()
        shots.append(png)
    for bmp in sorted(out.glob("vram_*.bmp")):
        with Image.open(bmp) as im:
            im.convert("RGB").save(bmp.with_suffix(".png"), optimize=True)
        bmp.unlink()
    info = analyse(shots)
    info.update(name=disc.stem, dir=out, status=status, secs=secs, shots=len(shots), region=region)
    if shots:
        sheet(shots, out / "sheet.png", "%s  [%s]  %s" % (disc.stem, status, info["summary"]))
    return info


def analyse(shots):
    """Cheap signals: blank pictures, and flicker inside a burst of consecutive presents."""
    blank = 0
    groups = {}
    for p in shots:
        frame, k = p.stem.split("_")[1:3]
        with Image.open(p) as im:
            small = im.convert("L").resize((64, 48))
            lo, hi = small.getextrema()
            if hi - lo < 12:
                blank += 1
            groups.setdefault(frame, []).append(small.copy())
    flicker = 0.0
    for frames in groups.values():
        if len(frames) < 4:
            continue
        # flicker = consecutive pictures differ a lot while alternate ones match
        d1 = [mean_diff(a, b) for a, b in zip(frames, frames[1:])]
        d2 = [mean_diff(a, b) for a, b in zip(frames, frames[2:])]
        if d1 and d2:
            flicker = max(flicker, (sum(d1) / len(d1)) - (sum(d2) / len(d2)))
    parts = []
    if shots and blank == len(shots):
        parts.append("ALL BLANK")
    elif blank:
        parts.append("%d/%d blank" % (blank, len(shots)))
    if flicker > 4:
        parts.append("FLICKER %.0f" % flicker)
    return {"blank": blank, "flicker": flicker, "summary": ", ".join(parts) or "no flags"}


def mean_diff(a, b):
    h = ImageChops.difference(a, b).histogram()
    return sum(i * n for i, n in enumerate(h)) / float(sum(h))


def sheet(shots, path, title, cols=5, tw=256):
    ims = [Image.open(p).convert("RGB") for p in shots]
    th = int(tw * ims[0].height / ims[0].width)
    rows = (len(ims) + cols - 1) // cols
    canvas = Image.new("RGB", (cols * tw, 18 + rows * (th + 14)), (24, 26, 30))
    d = ImageDraw.Draw(canvas)
    d.text((4, 3), title, fill=(235, 235, 235))
    for i, (im, p) in enumerate(zip(ims, shots)):
        x, y = (i % cols) * tw, 18 + (i // cols) * (th + 14)
        canvas.paste(im.resize((tw, th)), (x, y + 12))
        frame, k = p.stem.split("_")[1:3]
        d.text((x + 3, y), "frame %d%s" % (int(frame), "" if k == "00" else " +" + str(int(k))), fill=(170, 200, 255))
    canvas.save(path, optimize=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mode", choices=["run", "batch"])
    ap.add_argument("target")
    ap.add_argument("--out", default=str(ROOT.parent / "PCSX-Profiler" / "Harness" / "runs"))
    ap.add_argument("--frames", type=int, default=3600)
    ap.add_argument("--shots")
    ap.add_argument("--keys")
    ap.add_argument("--region", type=int)
    ap.add_argument("--pgxp", type=int, default=0)
    ap.add_argument("--cycmult", type=int, default=0)
    ap.add_argument("--timeout", type=int, default=240)
    ap.add_argument("--trace", help="'from-to': log flips and primitives for those frames into run.log")
    ap.add_argument("--swap", help="'frame=image;frame=image': change the disc at those frames")
    ap.add_argument("--wav", action="store_true", help="save the mixed sound of the run as sound.wav")
    ap.add_argument("--vram", action="store_true", help="also save PS1 VRAM with each timed shot")
    ap.add_argument("--serials", help="text file of 'SERIAL|file name without extension' lines, for region")
    args = ap.parse_args()
    if not EXE.is_file():
        sys.exit("build the PC twin first: build_pc_dx8.bat")

    serials = {}
    if args.serials:
        for line in open(args.serials, encoding="utf-8"):
            s, _, n = line.rstrip("\n").partition("|")
            serials[n] = s

    if args.mode == "run":
        discs = [Path(args.target)]
    else:
        t = Path(args.target)
        if t.is_dir():
            discs = sorted(p for p in t.iterdir() if p.suffix.lower() == ".chd") or \
                    sorted(p for p in t.iterdir() if p.suffix.lower() == ".cue")
        else:
            discs = [Path(l.strip()) for l in open(t, encoding="utf-8") if l.strip() and not l.startswith("#")]
    results = []
    for disc in discs:
        info = run_one(disc, args.out, args, serials.get(disc.stem))
        results.append(info)
        print("%-52s %-8s %5.1fs %2d shots  %s" % (info["name"][:52], info["status"], info["secs"],
                                                  info["shots"], info["summary"]), flush=True)
    if args.mode == "batch":
        with open(Path(args.out) / "summary.tsv", "w", encoding="utf-8") as f:
            f.write("game\tstatus\tseconds\tshots\tblank\tflicker\tflags\n")
            for i in results:
                f.write("%s\t%s\t%.1f\t%d\t%d\t%.1f\t%s\n" % (i["name"], i["status"], i["secs"], i["shots"],
                                                              i["blank"], i["flicker"], i["summary"]))
        print("summary:", Path(args.out) / "summary.tsv")


if __name__ == "__main__":
    main()
