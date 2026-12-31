#!/usr/bin/env bash
set -euo pipefail
mkdir -p build
# La referencia C y el código MX usan la misma versión de Clang, sin LTO.
cpp=()
if [[ $(uname -m) == aarch64 ]] && grep -qw asimddp /proc/cpuinfo; then
    tune=-march=armv8.2-a+dotprod
    mode=--dotprod
    cpp+=(-DENABLE_C_SDOT=1)
elif [[ $(uname -m) == aarch64 ]]; then
    tune=-mcpu=native
    mode=--native
else
    tune=-march=native
    mode=--native
fi
echo "BENCH_CPU $(uname -m) $tune $mode"
./mx header examples/vm.mx > build/vm.h
./mx obj examples/vm.mx build/mx-perf.o "$mode"
"${CC_MX_BENCH:-clang}" -std=c11 -O3 -fPIC "$tune" -c tests/comparador.c -o build/c-perf.o
"${CXX:-g++}" -Ibuild -std=c++17 -O3 "${cpp[@]}" tests/speed.cpp build/mx-perf.o build/c-perf.o -o build/speed
build/speed
bash tests/frontier.sh bench
