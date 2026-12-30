#!/usr/bin/env bash
set -euo pipefail
base=ff1e7fcc111a2904a71c500a6c872edaee91cca3
candidate=067428d188bc428bb2b9af995d9809f6597412e5
diag="${GITHUB_WORKSPACE}/.github/diagnostics"
root="${RUNNER_TEMP}/png333"
mkdir -p "$root"
if [ ! -d "$root/base-src" ]; then
  git fetch origin "$base" "$candidate"
  git worktree add --detach "$root/base-src" "$base"
  git worktree add --detach "$root/candidate-src" "$candidate"
fi
# Reject scope drift before using independent module builds.
[ "$(git diff --name-only "$base" "$candidate" -- src | sort | paste -sd ' ' -)" = "src/core/image.cpp src/core/zip.cpp src/core/zip.cppm" ]
clang=clang++-19
compile() {
  local v="$1" variant="$2"
  local src="$root/$v-src"
  local build="$root/build-$v-$variant"
  mkdir -p "$build/pcm" "$build/obj"
  cd "$build"
  local flags=(-std=c++23 -stdlib=libc++ -pthread -fPIC -fexperimental-library)
  local link=(-stdlib=libc++ -pthread -ldl -fexperimental-library -fuse-ld=lld-19)
  if [ "$variant" = sanitize ]; then
    flags+=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -march=x86-64 -msse4.2 -maes -mpclmul -fno-plt)
    link+=(-fsanitize=address,undefined)
  else
    flags+=(-O3 -fomit-frame-pointer -march=native -fno-plt -flto=thin)
    link+=(-flto=thin)
  fi
  "$clang" "${flags[@]}" -Wno-reserved-module-identifier --precompile /usr/lib/llvm-19/share/libc++/v1/std.cppm -o pcm/std.pcm
  for spec in "fsus.types:src/base/types.cppm" "fsus.secure_mem:src/core/secure_mem.cppm" "fsus.crypto:src/core/crypto.cppm" "fsus.image:src/core/image.cppm" "fsus.zip:src/core/zip.cppm" "fsus.json:src/core/json.cppm" "fsus.sys:src/sys/sys.cppm"; do
    "$clang" "${flags[@]}" -fprebuilt-module-path="$build/pcm" --precompile "$src/${spec#*:}" -o "pcm/${spec%:*}.pcm"
  done
  for p in pcm/*.pcm; do
    "$clang" "${flags[@]}" -fprebuilt-module-path="$build/pcm" -c "$p" -o "obj/$(basename "$p").o"
  done
  for p in src/base/types_simd.cpp src/core/image.cpp src/core/zip.cpp src/core/crypto.cpp src/core/json.cpp src/core/secure_mem.cpp src/sys/sys.cpp; do
    "$clang" "${flags[@]}" -Wall -Wextra -Wpedantic -Wno-unused-parameter -fprebuilt-module-path="$build/pcm" -c "$src/$p" -o "obj/$(basename "$p").o"
  done
  local check_flags=()
  if [ "$variant" = sanitize ]; then check_flags+=(-DFSUS_VERIFY_OWNED_ZLIB); fi
  "$clang" "${flags[@]}" "${check_flags[@]}" -fprebuilt-module-path="$build/pcm" -c "$diag/png333-codec.cpp" -o codec.o
  "$clang" "${link[@]}" codec.o obj/*.o -o "$root/$v-$variant"
  if [ "$variant" = native ]; then
    "$clang" "${flags[@]}" -c "$diag/png333-alloc.cpp" -o alloc.o
    "$clang" "${link[@]}" codec.o alloc.o obj/*.o -o "$root/$v-alloc"
  fi
}
if [ "${1:-native}" = native ]; then
  compile base native
  compile candidate native
  for v in base candidate; do
    "$root/$v-native" verify | tee "$root/$v-digest.txt"
  done
  cmp "$root/base-digest.txt" "$root/candidate-digest.txt"
else
  compile candidate sanitize
  ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 "$root/candidate-sanitize" verify
fi
