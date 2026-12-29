# SHA-512 instruction and fallback checks

Only the comparison branch uses this harness. It extracts the compressor, selector, streaming update, finalization, padding, one-shot hashing and HMAC-SHA384 from the indicated product revision. The small freestanding ROM supplies byte-order helpers, memory functions and a volatile wipe. The boot code enables XCR0 state before calling the compiler's CPU detection. The reference digests and tags come from Python hashlib and hmac. Every model must match all 165 checks (33 inputs, two one-shot digests, two fragmented digests and one HMAC). Bochs is used only for correctness.

On Linux x86_64 with Clang 19, libc++, LLD, GNU binutils, GCC 13 and Bochs 3.1, run the following from the comparison checkout in a disposable environment. Use absolute paths for BOCHS and VGAROM. Our Bochs build used tag REL_3_1_FINAL and the configuration below.

```sh
# From the Bochs source directory
./configure --with-nogui --without-x --enable-x86-64 --enable-avx --enable-evex --enable-a20-pin --disable-debugger --disable-readline --disable-docbook --disable-plugins --enable-vmx=2
make -j4
export BOCHS="$PWD/bochs"
export VGAROM="$PWD/bios/VGABIOS-lgpl/VGABIOS-lgpl-latest.bin"
```

```sh
# From the comparison checkout
work=$(mktemp -d)
cp checks/sha512/* "$work/"
export GIT_DIR=$(git rev-parse --absolute-git-dir)
cd "$work"
python3 generate.py 917e5b32c3d68b100fae33d1b8893d59c3497f18
bash run.sh arrow_lake 7 SHA512-NI
objdump -d guest.elf | grep -Eo 'vsha512(msg1|msg2|rnds2)|vpro[rl]q|vpternlogq' | sort | uniq -c
bash run.sh arrow_lake 3 Scalar
bash run.sh corei7_haswell_4770 7 AVX2
```

The independent measure.py comparison uses actual hardware and rotates the order of the original, AVX2, AVX-512VL and (where present) SHA512 instruction paths. Check the job's CPU model before interpreting throughput. The two production builds and their interleaved protocol and workload runs are the primary comparison.
