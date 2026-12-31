#!/usr/bin/env bash
set -euo pipefail
mkdir -p build
test "$(./mx run examples/maquina.mx demo 41)" = 42
test "$(./mx run examples/maquina.mx demo 255 --raw)" = 0
test "$(./mx run examples/vm.mx invertir16 0x1234)" = 13330
if ./mx run examples/maquina.mx demo 1 --mem=9 >build/o 2>build/err; then exit 1; fi
grep -q 'trap=1' build/err
if ./mx run examples/maquina.mx demo 1 --budget=1 >build/o 2>build/err; then exit 1; fi
grep -q 'trap=3' build/err
./mx xasm ../examples/mx_bell.mx > build/legacy.x
grep -Fxq 'cx 0 1' build/legacy.x
./mx ir examples/vm.mx >build/plan
grep -q 'bswap16' build/plan
if sed -n '/^fn limpiar_y_buscar/,/^fn puntuar/p' build/plan | grep -q 'find8'; then exit 1; fi
./mx asm examples/vm.mx build/vm-x86.S --target=x86_64
./mx asm examples/vm.mx build/vm-arm.S --target=arm64 --dotprod
grep -Eq '[[:space:]]sdot[[:space:]]' build/vm-arm.S
if ./mx obj examples/vm.mx build/invalid.o --target=x86_64 --dotprod 2>build/target.err; then exit 1; fi
grep -q "SDOT requiere ARM64" build/target.err
echo "MX_CROSS_PASS arm64_sdot=$(grep -Ec '[[:space:]]sdot[[:space:]]' build/vm-arm.S) x86_64=1 legacy=1"
for name in vm maquina; do
    ./mx header "examples/$name.mx" > "build/$name.h"
    ./mx obj "examples/$name.mx" "build/$name.o"
done
"${CXX:-g++}" -O2 -std=c++17 -Isrc -Ibuild -c tests/native.cpp -o build/test.o
run_test() {
    "${CXX:-g++}" build/test.o "$1" build/maquina.o -o build/native
    build/native
}
echo "NATIVE generic"
run_test build/vm.o
./mx obj examples/vm.mx build/raw.o --raw
echo "NATIVE raw"
run_test build/raw.o
if [[ $(uname -m) == aarch64 ]] && grep -qw asimddp /proc/cpuinfo; then
    ./mx obj examples/vm.mx build/dot.o --dotprod
    echo "NATIVE dotprod"
    run_test build/dot.o
fi
test "$(./mx run examples/estados.mx ejemplo --mem=72)" = 68719476733
for f in examples/estados tests/arith; do
    name=${f##*/}
    ./mx header "$f.mx" >"build/$name.h"
    ./mx obj "$f.mx" "build/$name.o"
    "${CXX:-g++}" -O2 -std=c++17 -Isrc -Ibuild "tests/$name.cpp" "build/$name.o" -o "build/$name"
    "build/$name"
done
