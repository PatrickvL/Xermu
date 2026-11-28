#!/usr/bin/env python3
"""Run the benchmark workloads (bench/*.asm) and report the run times.

    tools/bench.py build/test_runner                    # one build
    tools/bench.py old/test_runner new/test_runner      # compare two builds

Each workload runs --repeat times per runner and memory mode, interleaved;
the median of the runner-reported run time is shown (startup excluded).
Workloads run on a generic machine (--generic) unless --machine xbox.  Run nothing else that
loads the machine at the same time; timings are only comparable then.
"""
import argparse
import os
import re
import statistics
import subprocess
import sys

TIME_RE = re.compile(r"\[test_runner\] time ([0-9.]+) ms")
PASS_RE = re.compile(r"\[test_runner\] PASS")


MACHINE_ARGS = ["--generic"]


def run_once(runner, mode_args, binary):
    out = subprocess.run([runner, *MACHINE_ARGS, "--steps", "4000000000", "--time", *mode_args, binary],
                         capture_output=True, text=True, timeout=600).stdout
    m = TIME_RE.search(out)
    if not m or not PASS_RE.search(out):
        return None
    return float(m.group(1))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("runners", nargs="+", help="test_runner executables (first is the baseline)")
    ap.add_argument("--bench-dir", help="directory with the assembled *.bin (default: <runner dir>/bench)")
    ap.add_argument("--repeat", type=int, default=5)
    ap.add_argument("--modes", default="fastmem,handlers", help="comma-separated: fastmem, handlers")
    ap.add_argument("--only", help="comma-separated workload names")
    ap.add_argument("--machine", choices=["generic", "xbox"], default="generic",
                    help="xbox: Xbox mode (loops not linked, spin heuristics on)")
    args = ap.parse_args()
    if args.machine == "xbox":
        MACHINE_ARGS.clear()

    bench_dir = args.bench_dir or os.path.join(os.path.dirname(os.path.abspath(args.runners[0])), "bench")
    names = sorted(f[:-4] for f in os.listdir(bench_dir) if f.endswith(".bin"))
    if args.only:
        wanted = set(args.only.split(","))
        names = [n for n in names if n in wanted]
    modes = {"fastmem": [], "handlers": ["--mem-handlers"]}

    header = f"{'workload':<10} {'mode':<9}" + "".join(f" {'run ' + str(i):>10}" for i in range(len(args.runners)))
    if len(args.runners) > 1:
        header += "".join(f" {'x' + str(i):>7}" for i in range(1, len(args.runners)))
    print(header)
    failed = False
    for name in names:
        binary = os.path.join(bench_dir, name + ".bin")
        for mode in args.modes.split(","):
            samples = [[] for _ in args.runners]
            for _ in range(args.repeat):
                for i, runner in enumerate(args.runners):
                    t = run_once(runner, modes[mode], binary)
                    if t is not None:
                        samples[i].append(t)
            medians = [statistics.median(s) if s else None for s in samples]
            line = f"{name:<10} {mode:<9}"
            line += "".join(f" {m:>8.1f}ms" if m is not None else f" {'FAIL':>10}" for m in medians)
            for m in medians[1:]:
                if m is not None and medians[0]:
                    line += f" {medians[0] / m:>6.2f}x"
                else:
                    line += f" {'-':>7}"
            failed |= any(m is None for m in medians)
            print(line, flush=True)
    for i, r in enumerate(args.runners):
        print(f"run {i}: {r}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
