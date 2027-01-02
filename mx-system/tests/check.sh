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
src=examples/laplace.mx
./mx plan "$src" | tee build/graph.plan
grep -q 'laplace=2 dot=4 find=1 sitios=7' build/graph.plan
./mx ir "$src" --local >build/local.mxir
./mx ir "$src" >build/global.mxir
test "$(grep -c ' = dot_i8 ' build/local.mxir)" = 4
if grep -Eq ' = (dot_i8|find8) ' build/global.mxir; then exit 1; fi
if sed -n '/^fn fijo/,/^fn observable/p' build/global.mxir | grep -q ' jmp '; then exit 1; fi
sed -n '/^fn observable/,$p' build/global.mxir | grep -q ' jmp '
test "$(./mx run "$src" ejemplo --mem=4096)" = 36880
test "$(./mx run "$src" ejemplo --mem=4096 --sparse)" = 36880
test "$(./mx run "$src" fijo 7 --budget=32)" = 4525363033753621511
if ./mx run "$src" fijo 7 --local --budget=32 >build/o 2>build/err; then exit 1; fi
grep -q 'trap=3' build/err
test "$(./mx run "$src" energia_delta 0 68719476736 3 30000 5 --sparse --mem=68719476736 --budget=128 2>build/run.stats)" = 618475290640
grep -q 'tramos=3 bytes_logicos=68719476736' build/run.stats
bash tests/frontier.sh
# Edited leaf changes transitive write effects. Verify the actual ELF, not just IR.
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp examples/regiones.mx "$work/cambio.mx"
cat >"$work/caller.cpp" <<'CPP'
#include <cstdint>
#include <cstdlib>
using U=std::uint64_t;
extern "C" U mx_energia(std::uint8_t*,U,U*,U);
int main(int,char** argv){
    std::uint8_t mem[16]={};
    U err=0;
    auto expected=std::strtoull(argv[1],nullptr,10);
    if(mx_energia(mem,16,&err,5)!=expected || err)return 1;
    if(mem[0]!=(expected==144?3:5))return 2;
    for(int i=1;i<16;++i)if(mem[i]!=3)return 3;
}
CPP
for step in cold warm edited;do
    expected=144
    if [[ $step == edited ]];then
        sed -i 's/# store8/store8/' "$work/cambio.mx"
        expected=160
    fi
    ./mx obj "$work/cambio.mx" "$work/m.o" --backend=llvm --cache="$work/cache" --jobs=4 --trace 2>"$work/log" || { cat "$work/log"; exit 1; }
    cat "$work/log"
    case $step in
        cold) grep -q 'compiled=5 reused=0' "$work/log" ;;
        warm) grep -q 'compiled=0 reused=5' "$work/log" ;;
        edited)
            grep -q 'parsed=1 read_hits=4 optimized=3 opt_hits=2' "$work/log"
            grep -q 'compiled=3 reused=2' "$work/log" ;;
    esac
    "${CXX:-g++}" "$work/caller.cpp" "$work/m.o" -o "$work/example"
    "$work/example" "$expected"
done
./mx obj "$work/cambio.mx" "$work/sub.o" --backend=llvm --entry=avance --cache="$work/cache" --trace
test "$(nm -g --defined-only "$work/sub.o" | awk '{print $3}')" = mx_avance
echo 'MX_REGIONS_PASS cold=5 warm=0 edit=3 parsed=1 isolated=2 original=144 edited=160 entry=1'
