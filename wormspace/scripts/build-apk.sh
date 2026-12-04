#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
project="$root/wormspace"
sdk="$ANDROID_HOME"
bt="$sdk/build-tools/35.0.0"
ndk="$sdk/ndk/27.2.12479018/toolchains/llvm/prebuilt/linux-x86_64/bin"
jar="$sdk/platforms/android-35/android.jar"
out="$project/out"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$out" "$work/classes" "$work/dex" "$work/payload"
test -f "$jar"; test -x "$bt/aapt2"; test -x "$ndk/aarch64-linux-android26-clang++"
"$bt/aapt2" compile --dir "$project/app/src/main/res" -o "$work/res.zip"
"$bt/aapt2" link -I "$jar" --manifest "$project/app/src/main/AndroidManifest.xml" --min-sdk-version 26 --target-sdk-version 35 --version-code 1 --version-name 0.1.0 -o "$work/unsigned.apk" "$work/res.zip"
find "$project/app/src/main/java" -name '*.java' > "$work/sources.txt"
javac --release 8 -encoding UTF-8 -classpath "$jar" -d "$work/classes" @"$work/sources.txt"
(cd "$work/classes" && jar cf "$work/classes.jar" .)
"$bt/d8" --release --min-api 26 --lib "$jar" --output "$work/dex" "$work/classes.jar"
cp "$work/dex/classes.dex" "$work/payload/"
for item in 'arm64-v8a:aarch64-linux-android26-clang++' 'armeabi-v7a:armv7a-linux-androideabi26-clang++' 'x86_64:x86_64-linux-android26-clang++'; do
  abi=$(echo "$item" | cut -d: -f1); compiler=$(echo "$item" | cut -d: -f2)
  mkdir -p "$work/payload/lib/$abi"
  "$ndk/$compiler" -std=c++17 -O3 -DNDEBUG -fPIC -shared -static-libstdc++ -Wl,-z,max-page-size=16384 -Wl,--no-undefined -I"$root/native/include" "$project/app/src/main/cpp/wormspace_jni.cpp" -o "$work/payload/lib/$abi/libwormspace.so"
done
(cd "$work/payload" && zip -q -0 -r "$work/unsigned.apk" classes.dex lib)
"$bt/zipalign" -P 16 -f 4 "$work/unsigned.apk" "$work/aligned.apk"
# Disposable development certificate. Never publish its private key.
keytool -genkeypair -noprompt -storetype PKCS12 -keystore "$work/debug.p12" -storepass android -keypass android -alias wormspace -keyalg RSA -keysize 2048 -validity 3650 -dname 'CN=Wormspace development'
"$bt/apksigner" sign --ks "$work/debug.p12" --ks-pass pass:android --key-pass pass:android --out "$out/Wormspace-v0.1.apk" "$work/aligned.apk"
"$bt/apksigner" verify --verbose --print-certs "$out/Wormspace-v0.1.apk" | tee "$out/signature.txt"
"$bt/zipalign" -c -P 16 4 "$out/Wormspace-v0.1.apk"
"$bt/aapt" dump badging "$out/Wormspace-v0.1.apk" | tee "$out/badging.txt"
grep -F "name='com.mundox.wormspace' versionCode='1'" "$out/badging.txt"
for abi in arm64-v8a armeabi-v7a x86_64; do unzip -l "$out/Wormspace-v0.1.apk" | grep -F "lib/$abi/libwormspace.so"; done
(cd "$out" && sha256sum Wormspace-v0.1.apk > SHA256SUMS.txt)
