#!/bin/bash
set -euo pipefail
# Fast startup without spawning make or dirname on every invocation.
case "$0" in
    */*) root=${0%/*} ;;
    *) root=. ;;
esac
[[ "$root" == /* ]] || root="$PWD/$root"
compiler="$root/build/mxc"
cache="--cache=$root/build/cache"
case "${1:-}" in
  asm|obj) ;;
  run|plan|check|llvm|header|ir)
    if (( $# >= 2 )) && [[ $1 != run || $# -ge 3 ]]; then
        for opt in "$@"; do
            case "$opt" in --cache=*|--no-cache) exec "$compiler" "$@" ;; esac
        done
        exec "$compiler" "$@" "$cache"
    fi
    exec "$compiler" "$@" ;;
  *) exec "$compiler" "$@" ;;
esac
if (( $# < 3 )); then "$compiler" --help; exit 2; fi
kind=$1; src=$2; dst=$3; shift 3
if [[ "$dst" == -* || "$src" -ef "$dst" || -d "$dst" ]]; then echo 'Ruta de salida no válida' >&2; exit 2; fi
target=host; flags=(); opts=(); dot=0; tune=0
split=auto; native_opts=(); backend=auto; explicit_cache=0
while (( $# )); do
  case "$1" in
    --target=arm64|--target=x86_64|--target=host) target=${1#*=} ;;
    --backend=mx|--backend=llvm) backend=${1#*=} ;;
    --native) tune=1 ;;
    --dotprod) dot=1; opts+=(--dotprod) ;;
    --split|--whole)
        if [[ $kind != obj || $split != auto ]]; then echo 'Selecciona --split o --whole solo con obj' >&2; exit 2; fi
        split=${1#--} ;;
    --trace|--jobs=*) opts+=("$1"); native_opts+=("$1") ;;
    --no-cache|--cache=*) cache=$1; explicit_cache=1 ;;
    --raw|--local|--entry=*) opts+=("$1") ;;
    *) echo "Opción no válida $1" >&2; exit 2 ;;
  esac
  shift
done
# ARM64 objects use the native MX emitter in one fresh process. LLVM-only
# switches and other targets keep their existing driver.
if [[ $backend == auto && $kind == obj && $split == auto && $tune == 0 &&
      ( $target == arm64 || ( $target == host && ${HOSTTYPE:-} == aarch64 ) ) ]]; then
    backend=mx
fi
if [[ $backend == mx ]]; then
    if (( !explicit_cache )); then cache=--no-cache; fi
    if [[ $kind != obj || $split != auto || $tune == 1 || $target == x86_64 ||
          ( $target == host && ${HOSTTYPE:-} != aarch64 ) ]]; then
        echo 'El emisor directo requiere obj --backend=mx --target=arm64 [--dotprod], sin --native, --whole ni --split' >&2
        exit 2
    fi
    exec "$compiler" a64 "$src" "${opts[@]}" "$cache" "--output=$dst"
fi
if (( tune )); then
  if [[ "$target" != host || "$dot" == 1 ]]; then echo 'Usa --native solo con host y sin --dotprod' >&2; exit 2; fi
  if [[ $(uname -m) == aarch64 ]]; then flags+=(-mcpu=native); else flags+=(-march=native); fi
fi
if (( dot )); then
  if [[ "$target" == x86_64 || ( "$target" == host && $(uname -m) != aarch64 ) ]]; then echo 'SDOT requiere ARM64' >&2; exit 2; fi
  flags+=(-march=armv8.2-a+dotprod)
fi
case "$target" in
  arm64) flags+=(--target=aarch64-linux-gnu) ;;
  x86_64) flags+=(--target=x86_64-linux-gnu) ;;
esac
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
if [[ $kind == obj && ( $split == split || ( $split == auto && $target == host ) ) ]]; then
    "$compiler" llvm "$src" "${opts[@]}" "$cache" --parts="$tmp/parts"
    if [[ $cache != --no-cache ]]; then native_opts+=("$cache"); fi
    python3 "$root/native.py" --input="$tmp/parts" --output="$dst" "${native_opts[@]}" -- "${flags[@]}"
else
    "$compiler" llvm "$src" "${opts[@]}" "$cache" > "$tmp/module.ll"
    if [[ $kind == obj ]]; then flags+=(-c); else flags+=(-S); fi
    "${MX_CLANG:-clang}" -x ir -O3 -fPIC -Wno-override-module "${flags[@]}" "$tmp/module.ll" -o "$tmp/out"
    mv -T -- "$tmp/out" "$dst"
fi
