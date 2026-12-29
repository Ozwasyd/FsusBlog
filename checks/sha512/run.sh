#!/bin/bash
set -euo pipefail
: "${BOCHS:?Set BOCHS to the absolute path to the Bochs executable}"
: "${VGAROM:?Set VGAROM to the absolute path to the VGABIOS binary}"
ar x "$(gcc -print-libgcc-file-name)" cpuinfo.o
model=${1:-arrow_lake}
xcr=${2:-7}
clang++-19 -std=c++23 -stdlib=libc++ -msse4.2 -maes -mpclmul -fno-pic -ffreestanding -fno-stack-protector -fno-rtti -fno-exceptions -mno-red-zone -fno-threadsafe-statics -O3 -c main.cpp -o run.o
clang-19 -DXCR="$xcr" -c boot.S -o boot.o
ld.lld-19 -T guest.ld -o guest.elf boot.o run.o cpuinfo.o
objcopy -O binary guest.elf guest.bin
test "$(wc -c <guest.bin)" = 65536
cat > bochsrc <<CONF
display_library: nogui
cpu: model=$model, ips=50000000, reset_on_triple_fault=0
memory: guest=32,host=32
romimage: file=$PWD/guest.bin
vgaromimage: file=$VGAROM
boot: disk
log: $PWD/guest.log
panic: action=fatal
error: action=report
info: action=report
debug: action=ignore
port_e9_hack: enabled=1
clock: sync=none
CONF
timeout 60 "$BOCHS" -q -f bochsrc >run.out 2>run.err || grep -q "Shutdown port: shutdown requested" run.err || { tail -10 run.err; tail -9 guest.log; exit 1; }
cat run.out
grep -Fq "${3:?Specify the expected path} SHA384 SHA512 HMAC-SHA384 165 checks PASSED" run.out
