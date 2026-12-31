"""Measure MXIR + LLVM production in fresh processes, excluding Clang and Make."""
import re
import statistics
import subprocess
import tempfile
import time
from pathlib import Path

N = 64
ROUNDS = 7


def source(bias):
    lines = ["backend system;"]
    for i in range(N):
        lines.append(f"fn calc{i}(x:u64,y:u64)->u64 {{ var z=x+{bias if i==8 else i};")
        for j in range(40):
            lines.append(f"z=rotl((z+y)*{3+2*(j+i)},{j+7})^x;")
        lines.append("return z; }")
    return "\n".join(lines)


def bench(folder):
    src = folder / "test.mx"
    times = {k: [] for k in ("one", "four", "cold", "warm", "edit")}

    def run(name, check=False):
        opt = "--no-cache" if name in ("one", "four") else f"--cache={cache}"
        jobs = 1 if name == "one" else 4
        cmd = ["build/mxc", "llvm", src, "--trace", f"--jobs={jobs}", opt]
        start = time.perf_counter_ns()
        r = subprocess.run(cmd, stdout=subprocess.PIPE if check else subprocess.DEVNULL,
                           stderr=subprocess.PIPE, check=True)
        elapsed = (time.perf_counter_ns() - start) / 1e6
        fields = dict(re.findall(r"(\w+)=(\d+)", r.stderr.decode()))
        expected = {"warm": 0, "edit": 1}.get(name, N)
        if any(int(fields[f]) != expected for f in ("parsed", "optimized", "emitted")):
            raise AssertionError(r.stderr)
        if not check:
            times[name].append(elapsed)
        return r.stdout

    for i in range(ROUNDS):
        cache = folder / str(i)
        src.write_text(source(100))
        for key in (("one", "four") if i%2 == 0 else ("four", "one")):
            run(key)
        run("cold")
        run("warm")
        src.write_text(source(101))
        run("edit")
        if run("warm", True) != run("one", True):
            raise AssertionError("edited LLVM differs from clean output")
        print(f"MX_IR_SAMPLE round={i+1} " +
              " ".join(f"{key}_ms={v[-1]:.3f}" for key, v in times.items()))
    print(f"MX_IR_BENCH functions={N} rounds={ROUNDS} bytes={src.stat().st_size} " +
          " ".join(f"{key}_ms={statistics.median(v):.3f}" for key, v in times.items()))


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="mx-ir-") as tmp:
        bench(Path(tmp))
