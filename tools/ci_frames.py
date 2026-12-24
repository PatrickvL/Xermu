#!/usr/bin/env python3
"""Frame check: render pages of the nxdk_pgraph_tests disc and check them.

  tools/ci_frames.py --capture build/xermu_capture [--cache DIR] [--out DIR]

Boots the pinned nxdk_pgraph_tests release ISO (MIT) under xermu_capture with a
config on the hard disk that runs only PAGES, then checks the pages the guest
writes from its frame buffer to E:
  (a) exact: their md5 against tests/frames/pgraph.md5, when that file's driver
      line names the driver used (else the new list is printed: a warning);
  (b) always: against the hardware captures (nxdk_pgraph_tests_golden_results,
      CC0): a page fails with more than 20 pixels off by more than 8 whose 8
      neighbours are all off too.
The ISO and the golden pages are downloaded into --cache (never committed).
Needs python3-numpy and python3-pil.  Renders: run it under the GPU lock.
"""
import argparse, hashlib, json, os, re, shutil, subprocess, sys, urllib.request
import numpy as np
from PIL import Image

ISO_URL = ("https://github.com/abaire/nxdk_pgraph_tests/releases/download/"
           "v2026-12-21_18-35-47-578121396/nxdk_pgraph_tests_xiso.iso")
ISO_SHA256 = "d95eee69b01a3b08cb60a7bf4cd0c03bf5fae4ad9a5ada7ed2f4ddce8b12a0e3"
GOLDEN_URL = ("https://raw.githubusercontent.com/abaire/nxdk_pgraph_tests_golden_results/"
              "91ff0b66d25e571989e6ef43ada23cb128653aec/results")

LIGHT = ["NoNormal", "Nz_-100", "Nz_0", "Nz_100", "Nz_31", "Nz_70", "Nz_97",
         "RotatedModelView", "RotatedScaledModelView"]
FILTER = ["Convolution2DKernel", "Convolution2DKernel_X9Y9", "FilterTie_A8R8G8B8",
          "FilterTie_A8R8G8B8_Signed", "FilterTie_Y16", "FilterTie_YB16YA16_Signed",
          "Filter_A1R5G5B5", "Filter_A4R4G4B4", "Filter_A8", "Filter_A8B8G8R8", "Filter_A8Y8",
          "Filter_AY8", "Filter_B8G8R8A8", "Filter_G8B8", "Filter_R5G6B5", "Filter_R6G5B5",
          "Filter_R8B8", "Filter_R8G8B8A8", "Filter_X1R5G5B5", "Filter_X8R8G8B8", "Filter_Y16",
          "Filter_Y8", "Filter_YB16YA16", "Filter_Y8_L", "Filter_R5G6B5_L"]
COMBINER = ["AlphaFromBlue", "ColorAlphaIndependence", "CombinerOps", "Independence",
            "InputMappings", "Mux", "SameDestination", "ShiftClamping", "SignedCombinerOps",
            "SignedToUnsignedMapping", "SpecialInputs", "SpecularR0Sum", "SpecularR0SumFlags",
            "TextureDestination", "UnboundTexSampler"]
FOG = ["AFF-exp-planar", "AFF-exp2-planar", "AFF-exp2_abs-planar", "AFF-exp_abs-planar",
       "AFF-linear-planar", "AFF-linear_abs-planar"]
# Three groups: combiners; vertex lighting and fog; texture decode and filtering.
PAGES = {"Combiner": COMBINER, "Lighting normals": LIGHT, "Fog": FOG, "Texture filter": FILTER}


def fetch(url, path):
    if not os.path.exists(path):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with urllib.request.urlopen(url, timeout=60) as r, open(path + ".part", "wb") as f:
            shutil.copyfileobj(r, f)
        os.replace(path + ".part", path)
    return path


def core_mismatches(a, b):
    if a.shape != b.shape:
        return 10**9
    mm = np.abs(a - b).max(2) > 8
    c = mm.copy()
    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            c &= np.roll(np.roll(mm, dy, 0), dx, 1)
    return int(c.sum())


def driver_line(log):
    m = re.search(r"Vulkan device: (.*)", log)
    dev = m.group(1).strip() if m else "unknown"
    try:
        mesa = subprocess.run(["dpkg-query", "-W", "-f=${Version}\\n", "mesa-vulkan-drivers"],
                              capture_output=True, text=True).stdout.split("\n")[0]
    except OSError:
        mesa = ""
    return f"# driver: {dev}" + (f"; mesa {mesa}" if mesa else "")


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser()
    ap.add_argument("--capture", required=True)
    ap.add_argument("--cache", default=os.path.expanduser("~/.cache/xermu-ciframes"))
    ap.add_argument("--out", default="ciframes-out")
    ap.add_argument("--expected", default=os.path.join(root, "tests/frames/pgraph.md5"))
    args = ap.parse_args()

    iso = fetch(ISO_URL, os.path.join(args.cache, "nxdk_pgraph_tests_xiso.iso"))
    if hashlib.sha256(open(iso, "rb").read()).hexdigest() != ISO_SHA256:
        sys.exit(f"{iso}: sha256 does not match the pinned release")

    shutil.rmtree(args.out, ignore_errors=True)
    e = os.path.join(args.out, "hdd", "Partition1", "nxdk_pgraph_tests")
    os.makedirs(e)
    cfg = {"settings": {"disable_autorun": False, "enable_autorun_immediately": True,
                        "enable_shutdown_on_completion": True, "skip_tests_by_default": True,
                        "delay_milliseconds_between_tests": 0, "delay_milliseconds_before_exit": 100,
                        "output_directory_path": "e:/nxdk_pgraph_tests"},
           "test_suites": {s: {t: {"skipped": False} for t in ts} for s, ts in PAGES.items()}}
    json.dump(cfg, open(os.path.join(e, "nxdk_pgraph_tests_config.json"), "w"), indent=1)

    env = dict(os.environ, XERMU_HDD_DIR=os.path.join(args.out, "hdd"), XERMU_LOG="warning")
    run = subprocess.run([args.capture, "--out", os.path.join(args.out, "cap"), "--steps", "50000000",
                          "--time-limit", "850", iso], env=env, capture_output=True, text=True,
                         timeout=900)
    log = run.stdout + run.stderr
    open(os.path.join(args.out, "run.log"), "w").write(log)
    result = re.search(r"RESULT end=\S+", log)
    print(driver_line(log)[2:], "|", result.group(0) if result else "no RESULT line")

    fails, sums = [], []
    for suite, tests in PAGES.items():
        d = suite.replace(" ", "_")
        for t in tests:
            page = os.path.join(e, d, t + ".png")
            if not os.path.exists(page):
                fails.append(f"{d}/{t}: not written")
                continue
            sums.append(f"{hashlib.md5(open(page, 'rb').read()).hexdigest()}  {d}/{t}.png")
            gold = fetch(f"{GOLDEN_URL}/{d}/{t}.png", os.path.join(args.cache, "golden", d, t + ".png"))
            n = core_mismatches(np.asarray(Image.open(page).convert("RGB"), np.int16),
                                np.asarray(Image.open(gold).convert("RGB"), np.int16))
            if n > 20:
                fails.append(f"{d}/{t}: {n} pixels differ from the hardware capture")
    print(f"tolerance check: {len(sums)} pages written, {len(fails)} failed")

    listing = driver_line(log) + "\n" + "\n".join(sums) + "\n"
    open(os.path.join(args.out, "pgraph.md5"), "w").write(listing)
    expected = open(args.expected).read().splitlines() if os.path.exists(args.expected) else []
    if expected and expected[0] == listing.splitlines()[0]:
        want = dict(l.split("  ", 1)[::-1] for l in expected[1:] if l)
        have = dict(l.split("  ", 1)[::-1] for l in sums)
        diff = sorted(p for p in want.keys() | have.keys() if want.get(p) != have.get(p))
        fails += [f"{p}: md5 differs from {os.path.relpath(args.expected, root)}" for p in diff]
        print(f"exact check: {len(have) - len(diff)}/{len(want)} pages match")
    else:
        print(f"warning: {os.path.relpath(args.expected, root)} is missing or names another driver; "
              f"exact check skipped. The list for this driver:\n{listing}", end="")

    for f in fails:
        print("FAIL", f)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
