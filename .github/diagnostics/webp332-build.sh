#!/usr/bin/env bash
set -euo pipefail
base=8b1f97c1a6a6db6764904f598e66d721407a6557
candidate=d17a03270d5fe26a2a9982526bb4633c39397f41
diag="${GITHUB_WORKSPACE}/.github/diagnostics"
root="${RUNNER_TEMP}/webp332"
mkdir -p "$root"
git fetch origin "$base" "$candidate"
git worktree add --detach "$root/base-src" "$base"
git worktree add --detach "$root/candidate-src" "$candidate"
# Fail closed if a dependency used by the compiled codec changed.
[ "$(git diff --name-only "$base" "$candidate" -- src)" = src/core/image.cpp ]
cd "$root"
mkdir -p pcm obj
flags=(-std=c++23 -O3 -fomit-frame-pointer -stdlib=libc++ -pthread -fPIC -fexperimental-library -march=native -fno-plt -flto=thin)
clang=clang++-19
"$clang" "${flags[@]}" -Wno-reserved-module-identifier --precompile /usr/lib/llvm-19/share/libc++/v1/std.cppm -o pcm/std.pcm
module() {
  local name="$1" file="$2"
  "$clang" "${flags[@]}" -fprebuilt-module-path="$root/pcm" --precompile "$root/base-src/$file" -o "pcm/$name.pcm"
}
module fsus.types src/base/types.cppm
module fsus.secure_mem src/core/secure_mem.cppm
module fsus.crypto src/core/crypto.cppm
module fsus.image src/core/image.cppm
module fsus.zip src/core/zip.cppm
module fsus.json src/core/json.cppm
module fsus.sys src/sys/sys.cppm
for p in pcm/*.pcm; do
  "$clang" "${flags[@]}" -fprebuilt-module-path="$root/pcm" -c "$p" -o "obj/$(basename "$p").o"
done
for p in src/base/types_simd.cpp src/core/zip.cpp src/core/crypto.cpp src/core/json.cpp src/core/secure_mem.cpp src/sys/sys.cpp; do
  "$clang" "${flags[@]}" -fprebuilt-module-path="$root/pcm" -c "$root/base-src/$p" -o "obj/$(basename "$p").o"
done
"$clang" "${flags[@]}" -fprebuilt-module-path="$root/pcm" -c "$diag/webp332-codec.cpp" -o codec.o
for v in base candidate; do
  "$clang" "${flags[@]}" -fprebuilt-module-path="$root/pcm" -c "$root/$v-src/src/core/image.cpp" -o "$v-image.o"
  "$clang" -stdlib=libc++ -pthread -ldl -flto=thin -fexperimental-library -fuse-ld=lld-19 codec.o "$v-image.o" obj/*.o -o "$v"
done
for v in base candidate; do
  "$root/$v" verify | tee "$root/$v-digest.txt"
done
cmp "$root/base-digest.txt" "$root/candidate-digest.txt"
grep -Fx '6134b47f329ffb282921f9170092d7585d5e7da3fb0bec83bbbc01056cef5089df373a4e8d3439f68e12b16a2998fe38' "$root/base-digest.txt"
