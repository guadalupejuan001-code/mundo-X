"""Time the whole public MX command. Every sample opens a fresh process."""
import argparse
from math import ceil
import os
from pathlib import Path
import platform
from statistics import median
import subprocess as sp
import tempfile
from time import perf_counter_ns

from pipeline_bench import source

ROOT = Path(__file__).resolve().parents[1]
FLAGS = ["--backend=mx", "--target=arm64", "--no-cache", "--jobs=4"]
ENV = {**os.environ, "MX_CLANG": "/bin/false"}


def mixed(seed):
    return source(100+seed).replace("return z;",
        "var i=0; while i<1000000000 { z=z*3+7; i=i+1; } return z;")


def laws(seed):
    return "backend system;\n" + "\n".join(
        f"fn step{i}(v:u64)->u64{{ var i=0; var x=v; while i<{1000000000+seed+i}"
        f"{{ x=x*{3+2*i}+{seed+7}; i=i+1; }} return x; }}"
        for i in range(64))


def check(out):
    obj=out.read_bytes()
    if obj[:6]!=b"\x7fELF\x02\x01" or obj[16:20]!=b"\x01\x00\xb7\x00":
        raise AssertionError("expected an AArch64 ELF object")
    return obj


def bench(tmp, old, rounds):
    drivers={"current": ROOT/"mx"}
    default=[] if platform.machine()=="aarch64" else ["--target=arm64"]
    if old:
        drivers["previous"]=old.resolve()/"mx"
    drivers["default"]=ROOT/"mx"
    drivers["binary"]=ROOT/"build/mx"
    for driver in drivers.values():
        if not driver.is_file() or (driver.parent==ROOT and not (ROOT/"build/mxc").is_file()):
            raise RuntimeError("prebuild each compiler before timing")
    machine=(ROOT/"examples/maquina.mx").read_text()
    examples={"machine": lambda i: machine.replace("return 257;",f"return {257+i};"),
              "affine64":laws, "mixed64":mixed}
    for name,generate in examples.items():
        times={key:[] for key in drivers}
        for i in range(rounds):
            src=tmp/f"{name}-{i}.mx"
            src.write_text(generate(i))
            objects={}
            order=list(drivers)
            shift=i%len(order)
            order=order[shift:]+order[:shift]
            for version in order:
                out=tmp/f"{name}-{i}-{version}.o"
                if out.exists():
                    raise AssertionError("destination is not new")
                flags=default if version in ("default","binary") else FLAGS
                cmd=[drivers[version],"obj",src,out,*flags]
                start=perf_counter_ns()
                sp.run(cmd,env=ENV,stdin=sp.DEVNULL,stdout=sp.DEVNULL,check=True)
                elapsed=perf_counter_ns()-start
                times[version].append(elapsed/1e6)
                objects[version]=check(out)
            if len(set(objects.values()))!=1:
                raise AssertionError(f"byte mismatch {name} {i}")
        for version,values in times.items():
            print(f"MX06_SAMPLES case={name} version={version} ms="+
                  ",".join(f"{v:.6f}" for v in values))
            print(f"MX06_COLD case={name} version={version} rounds={rounds} "
                  f"first_ms={values[0]:.6f} median_ms={median(values):.6f} "
                  f"p95_ms={sorted(values)[ceil(.95*rounds)-1]:.6f} "
                  f"max_ms={max(values):.6f} below_1ms={sum(v<1 for v in values)} "
                  f"source_bytes={src.stat().st_size} elf_bytes={len(objects[version])}")
        # Check the trace outside the timed samples.
        out=tmp/f"{name}-trace.o"
        p=sp.run([ROOT/"mx","obj",src,out,*default,"--trace"],env=ENV,stdin=sp.DEVNULL,
                 capture_output=True,check=True)
        if check(out)!=objects["current"]:
            raise AssertionError("changed output with trace")
        log=p.stderr.decode()
        print(log.strip())
        if "MX_COLD cache=0 session=0" not in log:
            raise AssertionError("wrong path")
        if name!="machine" and "laplace=64\n" not in log:
            raise AssertionError("expected 64 affine loops")
    print(f"MX06_COLD_PASS paired={int(bool(old))} cases={len(examples)} "
          f"rounds={rounds} fresh_output=1 process_per_sample=1")


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("--baseline",type=Path,help="prebuilt MX 0.5 mx-system directory")
    parser.add_argument("--rounds",type=int,default=40)
    args=parser.parse_args()
    if args.rounds<=0:
        parser.error("invalid rounds")
    with tempfile.TemporaryDirectory(prefix="mx06-cold-") as tmp:
        bench(Path(tmp),args.baseline,args.rounds)
