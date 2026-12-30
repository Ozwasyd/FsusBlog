#!/usr/bin/env bash
set -euo pipefail
root="$1"
out="$root/verify-output"
mkdir -p "$out"
cxx=/usr/bin/clang++-19
std=/usr/lib/llvm-19/share/libc++/v1/std.cppm
harness="$root/diagnostic/tools/verify_encoded_329.cpp"
common=(-std=c++23 -O3 -stdlib=libc++ -pthread -fPIC -fexperimental-library -fno-plt -flto=thin)
for isa in generic native; do
  case "$isa" in
    generic) arch=-march=x86-64 ;;
    native) arch=-march=native ;;
  esac
  shared="$out/$isa"
  mkdir -p "$shared"
  "$cxx" "${common[@]}" "$arch" -Wno-reserved-module-identifier --precompile "$std" -o "$shared/std.pcm"
  "$cxx" "${common[@]}" "$arch" -c "$shared/std.pcm" -o "$shared/std.o"
  for impl in baseline candidate; do
    d="$shared/$impl"
    mkdir -p "$d"
    "$cxx" "${common[@]}" "$arch" -fprebuilt-module-path="$shared" --precompile "$root/$impl/src/base/types.cppm" -o "$d/fsus.types.pcm"
    "$cxx" "${common[@]}" "$arch" -fprebuilt-module-path="$shared" -c "$d/fsus.types.pcm" -o "$d/types.o"
    "$cxx" "${common[@]}" "$arch" -fprebuilt-module-path="$d" -fprebuilt-module-path="$shared" "$harness" "$d/types.o" "$shared/std.o" -fuse-ld=lld-19 -o "$d/probe"
    "$d/probe" --check
    if [[ "$isa" == generic ]]; then
      qemu-x86_64 -cpu Westmere "$d/probe" --require-no-avx2
    fi
  done
done
cpu=$(awk '/Cpus_allowed_list/ {split($2,a,/[,-]/); print a[1]}' /proc/self/status)
echo "Pinned logical CPU: $cpu"
A="$out/native/baseline/probe"
B="$out/native/candidate/probe"
for round in {1..6}; do
  # A0-A1 is same-build A/A. A1-B1-B2-A2 is the treatment ABBA.
  taskset -c "$cpu" "$A" --bench > "$out/${round}-a0.tsv"
  taskset -c "$cpu" "$A" --bench > "$out/${round}-a1.tsv"
  taskset -c "$cpu" "$B" --bench > "$out/${round}-b1.tsv"
  taskset -c "$cpu" "$B" --bench > "$out/${round}-b2.tsv"
  taskset -c "$cpu" "$A" --bench > "$out/${round}-a2.tsv"
done
python3 "$root/diagnostic/tools/verify_encoded_329.py" "$out"
