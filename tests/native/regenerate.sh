#!/usr/bin/env bash
set -euo pipefail
#
# Writes tests/native/fixture-<abi>.{bin,txt} from fixture.h, and
# calls-<abi>.bin from calls.h, with a built metadata-generator
# (https://github.com/NativeScript/metadata-generator).
#
# Usage: regenerate.sh <metadata-generator> <libclang> <NDK>
#
folder=$(dirname "$0")
generator=$1 libclang=$2 ndk=$3
prebuilt=("$ndk"/toolchains/llvm/prebuilt/*)
resources=("${prebuilt[0]}"/lib/clang/*)
for pair in arm64-v8a:aarch64-linux-android armeabi-v7a:armv7a-linux-androideabi \
            x86:i686-linux-android x86_64:x86_64-linux-android; do
  abi=${pair%%:*}
  for library in fixture calls; do
    "$generator" generate --module "android/$library" \
      --library "lib$library.so" --libclang "$libclang" \
      --target "${pair#*:}35" --header "$library.h" \
      --output "$folder/$library-$abi.bin" -- --sysroot="${prebuilt[0]}/sysroot" \
      -resource-dir "${resources[0]}" -I"$folder"
  done
  "$generator" describe "$folder/fixture-$abi.bin" > \
    "$folder/fixture-$abi.txt"
done
