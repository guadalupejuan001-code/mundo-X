#!/usr/bin/env bash
set -euo pipefail
mkdir -p build
src=examples/laplace.mx
mode=--native
if [[ $(uname -m) == aarch64 ]] && grep -qw asimddp /proc/cpuinfo; then mode=--dotprod; fi
echo "STATE_TARGET $(uname -m) $mode"
./mx header "$src" >build/laplace.h
./mx obj "$src" build/graph.o "$mode"
./mx obj "$src" build/local.o "$mode" --local
# Rename only exports from the control object. Both modes use identical flags.
nm -g --defined-only build/local.o | awk '$3 ~ /^mx_/ {print $3, "base_"substr($3,4)}' >build/renames
objcopy --redefine-syms=build/renames build/local.o build/control.o
"${CXX:-g++}" -O3 -std=c++17 -Ibuild tests/frontier.cpp build/graph.o build/control.o -o build/frontier
build/frontier "$@"
