"""End-to-end latency to an ARM64 ELF. Optional side-by-side MX 0.4."""
import argparse
import os
from pathlib import Path
import statistics
import subprocess
import tempfile
import time

from pipeline_bench import N, source

MX = Path(__file__).resolve().parents[1] / "mx"
ENV = {**os.environ, "MX_CLANG": "/bin/false"}
CLOCK = time.perf_counter_ns
JOBS = "--jobs=4"


def module(bias):
    # Same 64-function workload as pipeline_bench, plus one composable
    # billion-step affine recurrence per function. One literal changes.
    return source(bias).replace("return z;",
        "var i=0; while i<1000000000 { z=z*3+7; i=i+1; } return z;").encode()


def command(driver, src, out, cache=None):
    flags = f"--cache={cache}" if cache else "--no-cache"
    args = [driver, "obj", src, out, "--backend=mx", "--target=arm64", JOBS, flags]
    t = CLOCK()
    subprocess.run(args, env=ENV, check=True, stdout=subprocess.DEVNULL)
    return (CLOCK()-t)/1e6


def measure(folder, name, driver, variants, reference):
    src, out = folder/"code.mx", folder/"code.o"
    proc = None
    results = {}
    try:
        for j, label in enumerate(("first", "same", "edit")):
            idx = int(j == 2)
            if j != 1:
                src.write_bytes(variants[idx])
            if name == "session":
                start = CLOCK()
                if proc is None:
                    proc = subprocess.Popen([driver, "session", src, out, JOBS], env=ENV,
                                            stdin=subprocess.PIPE, stdout=subprocess.PIPE)
                proc.stdin.write(b"build\n")
                proc.stdin.flush()
                line = proc.stdout.readline()
                results[label] = (CLOCK()-start)/1e6
                fields = dict(p.split("=") for p in line.decode().split()[1:])
                want = (N, 0, 1)[j]
                if not line.startswith(b"OK ") or any(int(fields[k]) != want
                        for k in ("parsed", "optimized", "emitted")):
                    raise AssertionError(line)
                if int(fields["written"]) != (j != 1):
                    raise AssertionError(line)
            else:
                results[label] = command(driver, src, out, folder/"cache")
            if out.read_bytes() != reference[idx]:
                raise AssertionError(f"{name} {label} differs from a clean build")
    finally:
        if proc is not None:
            proc.stdin.close()
            proc.stdout.close()
            if proc.wait(timeout=5):
                raise RuntimeError("session failed")
    return results


def bench(root, baseline, rounds):
    drivers = {"cli": MX, "session": MX}
    if baseline:
        drivers["old"] = baseline.resolve()/"mx"
    variants = (module(100), module(101))
    reference = []
    for text in variants:
        (root/"control.mx").write_bytes(text)
        command(MX, root/"control.mx", root/"control.o")
        reference.append((root/"control.o").read_bytes())
    assert reference[0] != reference[1]
    print("MX05_INPUT functions=%d loops=%d source_bytes=%d elf_bytes=%d jobs=4 rounds=%d" %
          (N,N,len(variants[0]),len(reference[0]),rounds))
    values = {name: [] for name in drivers}
    # A fresh output and an empty private cache for every arm of every
    # trial. Rotate launch order. First includes process start and first write.
    for i in range(-1, rounds):
        order = list(drivers)
        k = i % len(order)
        for name in order[k:]+order[:k]:
            folder = root/f"{name}-{i}"
            folder.mkdir()
            times = measure(folder, name, drivers[name], variants, reference)
            if i >= 0:
                values[name].append(times)
                print(f"MX05_SAMPLE round={i+1} mode={name} "+" ".join(
                    f"{key}_ms={value:.6f}" for key,value in times.items()))
    for name, rows in values.items():
        print(f"MX05_MEDIAN mode={name} "+" ".join(
            f"{k}_ms={statistics.median(r[k] for r in rows):.6f}" for k in rows[0]))
    print("MX05_BENCH_PASS identical=1 changed=1 controls=uncached")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--baseline", type=Path, help="prebuilt 0.4 mx-system directory")
    parser.add_argument("--rounds", type=int, default=15)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("invalid round count")
    with tempfile.TemporaryDirectory(prefix="mx05-") as tmp:
        bench(Path(tmp), args.baseline, args.rounds)
