#!/usr/bin/env bash
set -euo pipefail
#
# Writes tests/native/fixture-<abi>.{bin,txt} from fixture.h with a built
# metadata-generator (https://github.com/NativeScript/metadata-generator).
#
# Usage: regenerate.sh <metadata-generator> <libclang> <NDK>
#
cd "$(dirname "$0")"
generator=$1 libclang=$2 ndk=$3
prebuilt=("$ndk"/toolchains/llvm/prebuilt/*)
resources=("${prebuilt[0]}"/lib/clang/*)
for pair in arm64-v8a:aarch64-linux-android armeabi-v7a:armv7a-linux-androideabi \
            x86:i686-linux-android x86_64:x86_64-linux-android; do
  abi=${pair%%:*}
  "$generator" generate --module shared/fixture --library libfixture.so \
    --libclang "$libclang" --target "${pair#*:}35" --header fixture.h \
    --output "fixture-$abi.bin" -- --sysroot="${prebuilt[0]}/sysroot" \
    -resource-dir "${resources[0]}" -I.
  "$generator" describe "fixture-$abi.bin" > "fixture-$abi.txt"
done
