#!/usr/bin/env bash
set -euo pipefail
# Run after tests/check.sh. Reuse its harness and ABI headers, never its MX
# subjects. The base_* oracle for frontier.cpp is the archived LLVM control.
if [[ $(uname -m) != aarch64 ]]; then
    echo "MX04_REGRESSION_SKIP host=$(uname -m)"
    exit 0
fi

emit_direct() {
    local source=$1 object=$2
    shift 2
    MX_CLANG=/bin/false ./mx obj "$source" "build/a64-$object.o" \
        --backend=mx --target=arm64 --no-cache "$@"
}

link_and_check() {
    local label=$1
    shift
    echo "MX04_REGRESSION case=$label"
    "${CXX:-g++}" "$@" -o "build/a64-$label"
    timeout 60s "build/a64-$label"
}

for suite in arith estados frontier; do
    "${CXX:-g++}" -O2 -std=c++17 -Isrc -Ibuild -c "tests/$suite.cpp" -o "build/a64-$suite-test.o"
done

for mode in optimized raw; do
    flags=()
    if [[ $mode == raw ]]; then flags+=(--raw); fi
    emit_direct examples/vm.mx "vm-$mode" "${flags[@]}"
    emit_direct examples/maquina.mx "maquina-$mode" "${flags[@]}"
    link_and_check "native-$mode" build/test.o "build/a64-vm-$mode.o" "build/a64-maquina-$mode.o"
    for source in tests/arith examples/estados; do
        name=${source##*/}
        emit_direct "$source.mx" "$name-$mode" "${flags[@]}"
        link_and_check "test-$name-$mode" "build/a64-$name-test.o" "build/a64-$name-$mode.o"
    done
done

# frontier.cpp includes an optimized 2^50-step recurrence.
emit_direct examples/laplace.mx laplace
link_and_check frontier build/a64-frontier-test.o build/a64-laplace.o build/control.o

dot=0
if grep -qw asimddp /proc/cpuinfo; then
    emit_direct examples/vm.mx vm-dotprod --dotprod
    objdump -d build/a64-vm-dotprod.o >build/a64-vm-dotprod.s
    grep -Eq '[[:space:]]sdot[[:space:]]' build/a64-vm-dotprod.s
    link_and_check native-dotprod build/test.o build/a64-vm-dotprod.o build/a64-maquina-optimized.o
    dot=1
fi
echo "MX04_REGRESSION_PASS vm=2 maquina=2 arith=2 estados=2 laplace=1 asimddp=$dot"
