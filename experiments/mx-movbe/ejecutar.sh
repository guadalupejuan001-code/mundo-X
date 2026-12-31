#!/usr/bin/env bash
# Ejecutar desde experiments/mx-movbe del repositorio mundo-X.
set -euo pipefail
test "$(uname -m)" = aarch64
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
lab="$PWD"
inc="$lab/../../native/include"
lscpu | grep -E 'Architecture:|Model name:|^CPU\(s\):'
g++ --version | head -1
g++ -std=c++17 -O2 -I"$inc" emitir.cpp -o "$tmp/emitir"
"$tmp/emitir" > "$tmp/mx.s"
gcc -c "$tmp/mx.s" -o "$tmp/mx.o"
objdump -d "$tmp/mx.o"
objcopy -O binary -j .text "$tmp/mx.o" "$tmp/mx.bin"
# Control negativo. No generar REV si falta un intercambio.
mkdir "$tmp/error"
sed 's/repeat 8 as i/repeat 7 as i/' movbe16.mx > "$tmp/error/movbe16.mx"
if (cd "$tmp/error" && ../emitir > salida); then exit 1; fi
test ! -s "$tmp/error/salida"
echo 'RECHAZO_CORRECTO red incompleta'
g++ -std=c++17 -O2 -I"$inc" verificar.cpp -o "$tmp/verificar"
"$tmp/verificar"
if [ "${1:-}" = '--solo-mx' ]; then exit 0; fi

# Solo lectura del remoto público. Los dos identificadores quedan fijos.
revision=77e83cb85d36437c7a28cc09c5bc96e7eac34bb0
base=d3179ec7a0c2d0c833ddcd9d0c015d63bc54de4e
export RUNNER_TEMP="$tmp"
export GITHUB_WORKSPACE="$tmp/fuente"
export GITHUB_ENV=/dev/null
git init -q "$GITHUB_WORKSPACE"
git -C "$GITHUB_WORKSPACE" remote add origin https://github.com/guadalupejuan001-code/reverse-windows.git
git -C "$GITHUB_WORKSPACE" remote set-url --push origin disabled
git -C "$GITHUB_WORKSPACE" fetch -q --depth=1 --no-tags origin "$revision"
test "$(git -C "$GITHUB_WORKSPACE" rev-parse FETCH_HEAD)" = "$revision"
git -C "$GITHUB_WORKSPACE" archive FETCH_HEAD etapa1/terminalx/reverse-linux | tar -x -C "$GITHUB_WORKSPACE"
r="$GITHUB_WORKSPACE/etapa1/terminalx/reverse-linux"
sed "s@origin laplace/q3-salto-1@origin $base@" "$r/restaurar-q3.sh" > "$tmp/restaurar.sh"
grep -q "origin $base" "$tmp/restaurar.sh"
bash "$tmp/restaurar.sh"
test "$(git -C "$GITHUB_WORKSPACE" rev-parse FETCH_HEAD)" = "$base"
prime="$tmp/q3/laplace/salto-1/Q3-Salto-1/Prime"
test -f "$prime/CMakeLists.txt"
# El banco se instrumenta solo en una copia local que se descarta al salir.
# Preservar la comprobación de dependencias. La copia original ya fue
# verificada por restaurar.sh. Fijar ahora la revisión experimental local.
mx="$prime/deps/mundo-X"
anterior=$(git -C "$mx" rev-parse HEAD)
test "$anterior" = 79ee187c97105495b02cf4f63dbd95f327309050
python3 preparar.py "$mx/pc-android/native" "$tmp/mx.bin"
export GIT_AUTHOR_NAME="Laboratorio MX" GIT_AUTHOR_EMAIL="mx@example.invalid"
export GIT_COMMITTER_NAME="$GIT_AUTHOR_NAME" GIT_COMMITTER_EMAIL="$GIT_AUTHOR_EMAIL"
export GIT_AUTHOR_DATE=2026-12-30T20:00:00Z GIT_COMMITTER_DATE=2026-12-30T20:00:00Z
git -C "$mx" add pc-android/native/{x86_cpu.hpp,x86_mundo_x_strings_arm64.inc,tests/x86_ether_fuzz_test.cpp}
git -C "$mx" -c commit.gpgsign=false commit -qm "Banco temporal MX MOVBE en ARM64"
nuevo=$(git -C "$mx" rev-parse HEAD)
sed -i "s/$anterior/$nuevo/g" "$prime/config/dependencies.lock.json"
git -C "$prime" add config/dependencies.lock.json
git -C "$prime" -c commit.gpgsign=false commit -qm "Anclar el banco local a su revisión exacta"
(cd "$prime" && python3 scripts/verify_deps.py)
cmake -S "$prime" -B "$tmp/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DCMAKE_EXE_LINKER_FLAGS="-Wl,--no-as-needed -lEGL -lGLESv2" > "$tmp/config.log" || { tail -40 "$tmp/config.log"; exit 1; }
target=reverse_windows_x86_ether_fuzz_test
cmake --build "$tmp/build" --parallel 4 --target "$target" > "$tmp/build.log" 2>&1 || { tail -60 "$tmp/build.log"; exit 1; }
exe=$(find "$tmp/build" -name "$target" -type f -print -quit)
test -x "$exe"
python3 -u comparar.py "$exe"
