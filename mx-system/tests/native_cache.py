"""Exercise split ELF generation and cache behavior through the public driver."""
import os
from pathlib import Path
import re
import statistics
import subprocess
import sys
import time
import tempfile


PROGRAM = """backend system;
fn total(x:u64) -> u64 { return triple(x) + mas(x); }
fn triple(x:u64) -> u64 { return x * 3; }
fn mas(x:u64) -> u64 { return x + 7; }
fn aparte(x:u64) -> u64 { return x - 1; }
"""

CHECK = r"""
#include <cstdint>
#include <cstdlib>
using U = std::uint64_t;
using B = std::uint8_t;
extern "C" U mx_total(B*,U,U*,U);
extern "C" U mx_aparte(B*,U,U*,U);
int main(int, char** argv) {
    U plus=std::strtoull(argv[1],nullptr,10);
    B mem[1] = {};
    U err=0;
    for (U i=0; i<4096; i++) {
        if (mx_total(mem,1,&err,i)!=4*i+plus || mx_aparte(mem,1,&err,i)!=i-1 || err) return 1;
    }
}
"""


def test(folder):
    source = folder / "example.mx"
    dest = folder / "out.o"
    cache = folder / "local cache"
    check = folder / "check.cpp"
    binary = folder / "check"
    cache.mkdir()
    cache.chmod(0o775)  # Common umask 002. Object records must remain private.
    check.write_text(CHECK)
    source.write_text(PROGRAM)

    def build(compiled, reused, *, jobs=3, native=False, use_cache=True):
        cmd = ["./mx", "obj", source, dest, "--split", f"--jobs={jobs}", "--trace"]
        if use_cache:
            cmd.append(f"--cache={cache}")
        else:
            cmd.append("--no-cache")
        if native:
            cmd.append("--native")
        run = subprocess.run(cmd, capture_output=True, text=True)
        report = re.search(r"^MX_NATIVE compiled=(\d+) reused=(\d+) jobs=(\d+)$", run.stderr, re.M)
        if (run.returncode or not report or tuple(map(int, report.groups())) !=
                (compiled, reused, min(jobs, compiled + reused))):
            raise AssertionError(f"expected {compiled}/{reused}/{jobs}, got {run.stderr}")
        return dest.read_bytes()

    def execute(expected):
        subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", check, dest, "-o", binary],
                       check=True)
        subprocess.run([binary, str(expected)], check=True)

    original = build(4, 0)
    execute(7)
    if build(0, 4, jobs=1) != original or build(4, 0, jobs=2, use_cache=False) != original:
        raise AssertionError("ELF output changed with worker count or cache")
    directory = cache / "native-v3"
    records = sorted(directory.glob("*.mxo"))
    if len(records) != 4 or directory.stat().st_mode & 0o077:
        raise AssertionError("invalid native cache permissions or number of records")
    # A damaged payload and records copied to wrong keys must both be detected.
    first, second, third = records[:3]
    first.write_bytes(first.read_bytes()[:-4])
    x, y = second.read_bytes(), third.read_bytes()
    second.write_bytes(y)
    third.write_bytes(x)
    if build(3, 1) != original:
        raise AssertionError("native cache recovery changed ELF output")
    # A single changed function with the same signature can be linked against
    # the previously compiled caller. That caller is tested again at runtime.
    source.write_text(PROGRAM.replace("x + 7", "x + 19"))
    edited = build(1, 3)
    execute(19)
    source.write_text("# moved down\n\n" + source.read_text())
    if build(0, 4) != edited:
        raise AssertionError("source line offsets invalidated native cache")
    build(4, 0, native=True)
    build(0, 4, native=True)
    execute(19)
    source.write_text(PROGRAM)
    if build(0, 4) != original:
        raise AssertionError("original object unavailable after reverting an edit")
    source.write_text("backend system; fn sola() -> u64 { return 7; }")
    single = build(1, 0)
    if build(0, 1) != single:
        raise AssertionError("single function object did not round-trip")
    source.write_text("backend system; fn error() -> u64 { return xyz(); }")
    bad = subprocess.run(["./mx", "obj", source, dest, "--split", f"--cache={cache}"],
                         capture_output=True)
    if bad.returncode == 0 or dest.read_bytes() != single:
        raise AssertionError("invalid source replaced a valid object")
    print("MX_NATIVE_CACHE_PASS cold=4 warm=0 edit=1 repaired=3 deterministic=1 cases=12288")


def benchmark(folder):
    # All 24 independent functions are exported. Each edit changes only one
    # integer in one function. Build a fresh cache for every round.
    def program(k):
        funcs = ["backend system;"]
        for i in range(24):
            funcs.append(f"fn f{i}(x:u64,y:u64) -> u64 {{ var z=x+{i+k*(i==0)};")
            for j in range(24):
                funcs.append(f"z=rotl((z+y)*{3+2*(j+i)}, {j+7}) ^ x;")
            funcs.append("return z; }")
        return "\n".join(funcs)

    source = folder / "bench.mx"
    dest = folder / "bench.o"
    samples = {key: [] for key in ("whole", "cold", "warm", "edit")}

    def measure(mode):
        cmd = ["./mx", "obj", source, dest, "--trace"]
        if mode == "whole":
            cmd += ["--whole", "--no-cache", "--jobs=1"]
        else:
            cmd += ["--split", "--jobs=4", f"--cache={folder / str(r)}"]
        start = time.perf_counter_ns()
        output = subprocess.run(cmd, capture_output=True, text=True)
        elapsed = (time.perf_counter_ns() - start) * 1e-6
        if output.returncode:
            raise AssertionError(output.stderr)
        if mode != "whole":
            n = {"cold":24, "warm":0, "edit":1}[mode]
            if f"MX_NATIVE compiled={n} reused={24-n} " not in output.stderr:
                raise AssertionError(output.stderr)
        samples[mode].append(elapsed)
        return dest.read_bytes()

    for r in range(5):
        source.write_text(program(1))
        if r%2 == 0:
            measure("whole")
        cold = measure("cold")
        if measure("warm") != cold:
            raise AssertionError("changed output on native cache hit")
        if r%2 == 1:
            measure("whole")
        source.write_text(program(2))
        if measure("edit") == cold:
            raise AssertionError("unchanged object after editing a constant")
        print(f"MX_NATIVE_SAMPLE round={r+1} " +
              " ".join(f"{k}_ms={v[-1]:.3f}" for k, v in samples.items()))
    print("MX_NATIVE_BENCH functions=24 rounds=5 " +
          " ".join(f"{k}_ms={statistics.median(v):.3f}" for k, v in samples.items()))


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="mx native ", dir=".") as tmp:
        action = benchmark if sys.argv[1:] == ["--bench"] else test
        action(Path(os.path.relpath(tmp)))
