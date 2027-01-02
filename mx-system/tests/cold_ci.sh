#!/bin/bash
# Only in this project's public CI. Use a private temporary checkout of
# the immutable 0.5 release, never change the working tree or current ref.
set -euo pipefail
if [[ ${GITHUB_ACTIONS:-} != true || ${GITHUB_REPOSITORY,,} != guadalupejuan001-code/mundo-x ]]; then
    exec python3 tests/cold_bench.py
fi
baseline=c3bd5b94cb008e12ddecf6168eba5fa96074a177
base=$(mktemp -d)
trap 'rm -rf -- "$base"' EXIT
git init -q "$base"
git -C "$base" fetch -q --depth=1 --no-tags https://github.com/guadalupejuan001-code/mundo-X.git "$baseline"
test "$(git -C "$base" rev-parse FETCH_HEAD)" = "$baseline"
git -C "$base" checkout -q "$baseline" -- mx-system native/include/mundo_x/mxlang.hpp
make -C "$base/mx-system" build/mxc
echo "MX06_REFERENCE sha=$baseline"
python3 tests/cold_bench.py --baseline "$base/mx-system"
