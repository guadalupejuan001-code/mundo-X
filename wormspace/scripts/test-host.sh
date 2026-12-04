#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
project="$root/wormspace"
out="$project/build/host"
mkdir -p "$out/classes"
if [[ -z "$JAVA_HOME" ]]; then JAVA_HOME=$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")"); fi
g++ -std=c++17 -O2 -I"$root/native/include" "$project/tests/seed_test.cpp" -o "$out/seed-test"
"$out/seed-test"
g++ -std=c++17 -O2 -fPIC -shared -I"$JAVA_HOME/include" -I"$JAVA_HOME/include/linux" -I"$root/native/include" "$project/app/src/main/cpp/wormspace_jni.cpp" -o "$out/libwormspace.so"
javac --release 8 -encoding UTF-8 -d "$out/classes" "$project"/app/src/main/java/com/mundox/wormspace/core/*.java "$project/tests/WormspaceTest.java"
java -Djava.library.path="$out" -cp "$out/classes" WormspaceTest
