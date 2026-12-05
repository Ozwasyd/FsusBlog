// Hand-written ARM64 (Apple Silicon / ARMv8.2-A FEAT_SHA512) SHA-384 / SHA-512 compression kernel.
// Zero callee-saved register spills; keeps state in v0..v3 as {A,B},{C,D},{E,F},{G,H} and W[0..15] in v16..v23.

#if defined(__aarch64__) && defined(__ARM_FEATURE_SHA512)

#if defined(__APPLE__)
#define SYM(name) _##name
.macro load_sym_addr reg, sym
    adrp    \reg, \sym@PAGE
    add     \reg, \reg, \sym@PAGEOFF
.endm
#else
#define SYM(name) name
.macro load_sym_addr reg, sym
    adrp    \reg, \sym
    add     \reg, \reg, :lo12:\sym
.endm
#endif

    .text
    .p2align 4

// -----------------------------------------------------------------------------
// void fsus_sha512_blocks_arm64(uint64_t state[8], const uint8_t* blocks, size_t nblocks)
//   x0 = state[8] (A..H), x1 = blocks (128 B each), x2 = nblocks
// -----------------------------------------------------------------------------
    .globl SYM(fsus_sha512_blocks_arm64)
SYM(fsus_sha512_blocks_arm64):
    cbz     x2, L_sha512_done

    // Load state[0..7] directly as v0={A,B}, v1={C,D}, v2={E,F}, v3={G,H}
    ld1     {v0.2d, v1.2d, v2.2d, v3.2d}, [x0]
    load_sym_addr x3, L_sha512_k

    // Exact ARMv8.2-A SHA512H / SHA512H2 2-round macro:
    //   Before: sAB={A,B}, sCD={C,D}, sEF={E,F}, sGH={G,H}
    //   After:  sCD <- new {A,B}, sAB = new {C,D}, sGH <- new {E,F}, sEF = new {G,H}
    .macro SHA512_ROUND2 sAB, sCD, sEF, sGH, wk_reg, qCD_name, qAB_name
        ld1      {v24.2d}, [x4], #16
        add      v25.2d, \wk_reg\().2d, v24.2d         // {WK[0], WK[1]}
        ext      v25.16b, v25.16b, v25.16b, #8         // {WK[1], WK[0]}
        add      v26.2d, \sGH\().2d, v25.2d            // {G + WK[1], H + WK[0]}
        ext      v27.16b, \sCD\().16b, \sEF\().16b, #8 // {D, E}
        ext      v28.16b, \sEF\().16b, \sGH\().16b, #8 // {F, G}
        sha512h  q26, q28, v27.2d                      // v26 = {T1_1, T1_0}
        add      \sGH\().2d, \sCD\().2d, v26.2d        // new {E, F} = {C + T1_1, D + T1_0}
        sha512h2 q26, \qCD_name, \sAB\().2d            // v26 = new {A, B}
        mov      \sCD\().16b, v26.16b                  // new {A, B}
    .endm

    .macro SHA512_SCHED2 w0, w1, w4, w5, w7
        sha512su0 \w0\().2d, \w1\().2d
        ext       v30.16b, \w4\().16b, \w5\().16b, #8
        sha512su1 \w0\().2d, \w7\().2d, v30.2d
    .endm

    .p2align 4
L_sha512_blk:
    mov     v4.16b, v0.16b
    mov     v5.16b, v1.16b
    mov     v6.16b, v2.16b
    mov     v7.16b, v3.16b

    // Load 128-byte block and byte-swap each 64-bit word into v16..v23
    ld1     {v16.16b, v17.16b, v18.16b, v19.16b}, [x1], #64
    ld1     {v20.16b, v21.16b, v22.16b, v23.16b}, [x1], #64
    rev64   v16.16b, v16.16b
    rev64   v17.16b, v17.16b
    rev64   v18.16b, v18.16b
    rev64   v19.16b, v19.16b
    rev64   v20.16b, v20.16b
    rev64   v21.16b, v21.16b
    rev64   v22.16b, v22.16b
    rev64   v23.16b, v23.16b

    mov     x4, x3
    mov     w5, #4

    .p2align 4
L_sha512_r16:
    SHA512_ROUND2 v0, v1, v2, v3, v16, q1, q0
    SHA512_SCHED2 v16, v17, v20, v21, v23

    SHA512_ROUND2 v1, v0, v3, v2, v17, q0, q1
    SHA512_SCHED2 v17, v18, v21, v22, v16

    SHA512_ROUND2 v0, v1, v2, v3, v18, q1, q0
    SHA512_SCHED2 v18, v19, v22, v23, v17

    SHA512_ROUND2 v1, v0, v3, v2, v19, q0, q1
    SHA512_SCHED2 v19, v20, v23, v16, v18

    SHA512_ROUND2 v0, v1, v2, v3, v20, q1, q0
    SHA512_SCHED2 v20, v21, v16, v17, v19

    SHA512_ROUND2 v1, v0, v3, v2, v21, q0, q1
    SHA512_SCHED2 v21, v22, v17, v18, v20

    SHA512_ROUND2 v0, v1, v2, v3, v22, q1, q0
    SHA512_SCHED2 v22, v23, v18, v19, v21

    SHA512_ROUND2 v1, v0, v3, v2, v23, q0, q1
    SHA512_SCHED2 v23, v16, v19, v20, v22

    subs    w5, w5, #1
    b.ne    L_sha512_r16

    // Final 16 rounds (64..79)
    SHA512_ROUND2 v0, v1, v2, v3, v16, q1, q0
    SHA512_ROUND2 v1, v0, v3, v2, v17, q0, q1
    SHA512_ROUND2 v0, v1, v2, v3, v18, q1, q0
    SHA512_ROUND2 v1, v0, v3, v2, v19, q0, q1
    SHA512_ROUND2 v0, v1, v2, v3, v20, q1, q0
    SHA512_ROUND2 v1, v0, v3, v2, v21, q0, q1
    SHA512_ROUND2 v0, v1, v2, v3, v22, q1, q0
    SHA512_ROUND2 v1, v0, v3, v2, v23, q0, q1

    add     v0.2d, v0.2d, v4.2d
    add     v1.2d, v1.2d, v5.2d
    add     v2.2d, v2.2d, v6.2d
    add     v3.2d, v3.2d, v7.2d

    subs    x2, x2, #1
    b.ne    L_sha512_blk

    st1     {v0.2d, v1.2d, v2.2d, v3.2d}, [x0]

L_sha512_done:
    ret

#if defined(__APPLE__)
    .section __TEXT,__const
#else
    .section .rodata
#endif
    .p2align 4
L_sha512_k:
    .quad 0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f, 0xe9b5dba58189dbbc
    .quad 0x3956c25bf348b538, 0x59f111f1b605d019, 0x923f82a4af194f9b, 0xab1c5ed5da6d8118
    .quad 0xd807aa98a3030242, 0x12835b0145706fbe, 0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2
    .quad 0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235, 0xc19bf174cf692694
    .quad 0xe49b69c19ef14ad2, 0xefbe4786384f25e3, 0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65
    .quad 0x2de92c6f592b0275, 0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5
    .quad 0x983e5152ee66dfab, 0xa831c66d2db43210, 0xb00327c898fb213f, 0xbf597fc7beef0ee4
    .quad 0xc6e00bf33da88fc2, 0xd5a79147930aa725, 0x06ca6351e003826f, 0x142929670a0e6e70
    .quad 0x27b70a8546d22ffc, 0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed, 0x53380d139d95b3df
    .quad 0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6, 0x92722c851482353b
    .quad 0xa2bfe8a14cf10364, 0xa81a664bbc423001, 0xc24b8b70d0f89791, 0xc76c51a30654be30
    .quad 0xd192e819d6ef5218, 0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8
    .quad 0x19a4c116b8d2d0c8, 0x1e376c085141ab53, 0x2748774cdf8eeb99, 0x34b0bcb5e19b48a8
    .quad 0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb, 0x5b9cca4f7763e373, 0x682e6ff3d6b2b8a3
    .quad 0x748f82ee5defb2fc, 0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec
    .quad 0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915, 0xc67178f2e372532b
    .quad 0xca273eceea26619c, 0xd186b8c721c0c207, 0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178
    .quad 0x06f067aa72176fba, 0x0a637dc5a2c898a6, 0x113f9804bef90dae, 0x1b710b35131c471b
    .quad 0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc, 0x431d67c49c100d4c
    .quad 0x4cc5d4becb3e42b6, 0x597f299cfc657e2a, 0x5fcb6fab3ad6faec, 0x6c44198c4a475817

#endif // __aarch64__ && __ARM_FEATURE_SHA512

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
