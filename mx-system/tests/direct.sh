#!/usr/bin/env bash
# Native execution only. Never label results from a cross compiler as timings.
set -euo pipefail
export LC_ALL=C
if [[ $(uname -m) != aarch64 ]]; then
    echo "MX04_SKIP native ARM64 required, host=$(uname -m)"
    exit 0
fi

dir=build/arm64
src=examples/arm64.mx
mkdir -p "$dir"
./mx header "$src" >"$dir/arm64.h"
./mx header examples/maquina.mx >"$dir/maquina.h"
"${CXX:-g++}" -std=c++17 -O3 -fno-lto -Wall -Wextra -Wpedantic -I"$dir" -c tests/direct.cpp -o "$dir/harness.o"

# Follow both edges of each conditional jump. A successful MOVBE path
# contains a byte reversal and a memory access. Never count a padding NOP
# or the return of a trap just because it occurs before the successful ret.
paths(){
    python3 - "$1" "$2" "$3" <<'PY'
import re
import subprocess
import sys

def read(path):
    text = subprocess.check_output(["objdump", "-d", "--no-show-raw-insn", path], text=True)
    code = {}
    symbols = {}
    for line in text.splitlines():
        label = re.match(r"^([0-9a-f]+) <([^>]+)>:$", line)
        if label:
            symbols[label.group(2)] = int(label.group(1),16)
        ins = re.match(r"^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$", line)
        if ins:
            code[int(ins.group(1),16)] = (ins.group(2),ins.group(3))
    counts = {}
    for op in ("desde", "hacia"):
        for width in (16,32,64):
            name = "mx_"+op+str(width)
            todo = [(symbols[name],[])]
            valid = []
            while todo:
                pc,steps = todo.pop()
                if len(steps) >= 128 or pc not in code:
                    raise RuntimeError("unexpected control flow in "+name)
                inst,arg = code[pc]
                row = steps+[inst]
                if inst == "ret":
                    access = "ldr" if op == "desde" else "str"
                    if any(x.startswith("rev") for x in row) and any(x.startswith(access) for x in row):
                        valid.append(row)
                    continue
                if inst.startswith("b.") or inst in ("b","cbnz","cbz","tbnz","tbz"):
                    target = int(arg.split("<")[0].split(",")[-1].strip().split()[0],16)
                    todo.append((target,row))
                    if inst == "b":
                        continue
                todo.append((pc+4,row))
            if len(valid)!=1:
                raise RuntimeError(f"{path} {name} successful paths {valid}")
            counts[name] = valid[0]
    return counts

mode,mx,llvm = sys.argv[1:]
left,right = read(mx),read(llvm)
for name,ops in left.items():
    print(f"MX04_PATH mode={mode} op={name} mx={len(ops)} llvm={len(right[name])} "
          f"mx_ops={','.join(ops)} llvm_ops={','.join(right[name])}")
PY
}

run_pair(){
    local mode=$1
    shift
    local d="$dir/$mode"
    mkdir -p "$d"
    MX_CLANG=/bin/false ./mx obj "$src" "$d/mx.o" --backend=mx --target=arm64 --trace "$@"
    ./mx obj "$src" "$d/llvm.o" --backend=llvm --whole --target=arm64 --trace "$@"
    paths "$mode" "$d/mx.o" "$d/llvm.o"
    if [[ $mode == dotprod ]]; then
        for obj in mx llvm; do
            objdump -d "$d/$obj.o" >"$d/$obj.s"
            grep -Eq '[[:space:]]sdot[[:space:]]' "$d/$obj.s"
        done
    fi
    MX_CLANG=/bin/false ./mx obj examples/maquina.mx "$d/vm-mx.o" --backend=mx --target=arm64 --trace "$@"
    ./mx obj examples/maquina.mx "$d/vm-llvm.o" --backend=llvm --whole --target=arm64 --trace "$@"
    if [[ $mode == base && $action == bench ]]; then
        # Keep the actual guest dispatch and the installing wrapper in CI.
        objdump -dr "$d/vm-mx.o" "$d/vm-llvm.o"
    fi
    for prefix in "" vm-; do
        nm -g --defined-only "$d/${prefix}llvm.o" | awk '$3 ~ /^mx_/ {print $3, "llvm_"substr($3,4)}' > "$d/names"
        objcopy --redefine-syms="$d/names" "$d/${prefix}llvm.o" "$d/${prefix}reference.o"
    done
    "${CXX:-g++}" -fno-lto "$dir/harness.o" "$d/mx.o" "$d/reference.o" \
        "$d/vm-mx.o" "$d/vm-reference.o" -o "$d/compare"
    "$d/compare" "$mode" "$action"
}

action=${1:-test}
if [[ $action != test && $action != bench ]]; then exit 2; fi
echo "MX04_NATIVE host=$(uname -m) action=$action"
run_pair base
if grep -qw asimddp /proc/cpuinfo; then run_pair dotprod --dotprod; fi
