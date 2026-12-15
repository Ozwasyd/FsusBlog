// Hand-written ARM64 (Apple Silicon / ARMv8.2-A FEAT_SHA512) SHA-384 / SHA-512 compression kernel.
// Zero callee-saved register spills; fully unrolled 80 rounds with 5-register zero-mov rotation,
// pre-pipelined W+K additions, immediate K512 offsets, and next-block preload/rev64.

#if defined(__aarch64__)
.arch armv8.2-a+sha3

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

    // Preload first 128-byte block into v16..v23 and byte-swap 64-bit lanes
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

    // Zero-mov 5-register rotation 2-round macro with pre-pipelined next (W+K) and optional schedule update:
    //   Before: ab={A,B}, cd={C,D}, ef={E,F}, gh={G,H}, t=dead, wk=swapped(W_cur+K_cur)
    //   After:  new_AB=t, new_CD=ab, new_EF=gh, new_GH=ef, dead=cd; wknext=swapped(W_next+K_next)
    .macro SHA512_R2_PIPE ab, cd, ef, gh, t, qcd, qt, wk, wnext, wknext, koff
        add      \t\().2d, \gh\().2d, \wk\().2d
        ext      v27.16b, \cd\().16b, \ef\().16b, #8
        ext      v28.16b, \ef\().16b, \gh\().16b, #8
        sha512h  \qt, q28, v27.2d
        ldr      q29, [x3, #\koff]
        add      \gh\().2d, \cd\().2d, \t\().2d
        sha512h2 \qt, \qcd, \ab\().2d
        add      \wknext\().2d, \wnext\().2d, v29.2d
        ext      \wknext\().16b, \wknext\().16b, \wknext\().16b, #8
    .endm

    .macro SHA512_R2_LAST ab, cd, ef, gh, t, qcd, qt, wk
        add      \t\().2d, \gh\().2d, \wk\().2d
        ext      v27.16b, \cd\().16b, \ef\().16b, #8
        ext      v28.16b, \ef\().16b, \gh\().16b, #8
        sha512h  \qt, q28, v27.2d
        add      \gh\().2d, \cd\().2d, \t\().2d
        sha512h2 \qt, \qcd, \ab\().2d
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

    // Precompute pair 0: v24 = swapped(v16 + K[0..1])
    ldr     q29, [x3, #0]
    add     v24.2d, v16.2d, v29.2d
    ext     v24.16b, v24.16b, v24.16b, #8

    // Pairs 0..5 (rounds 0..11)
    SHA512_R2_PIPE v0,  v1,  v2, v3, v26, q1,  q26, v24, v17, v25, 16
    SHA512_SCHED2  v16, v17, v20, v21, v23
    SHA512_R2_PIPE v26, v0,  v3, v2, v1,  q0,  q1,  v25, v18, v24, 32
    SHA512_SCHED2  v17, v18, v21, v22, v16
    SHA512_R2_PIPE v1,  v26, v2, v3, v0,  q26, q0,  v24, v19, v25, 48
    SHA512_SCHED2  v18, v19, v22, v23, v17
    SHA512_R2_PIPE v0,  v1,  v3, v2, v26, q1,  q26, v25, v20, v24, 64
    SHA512_SCHED2  v19, v20, v23, v16, v18
    SHA512_R2_PIPE v26, v0,  v2, v3, v1,  q0,  q1,  v24, v21, v25, 80
    SHA512_SCHED2  v20, v21, v16, v17, v19
    SHA512_R2_PIPE v1,  v26, v3, v2, v0,  q26, q0,  v25, v22, v24, 96
    SHA512_SCHED2  v21, v22, v17, v18, v20

    // Pairs 6..11 (rounds 12..23)
    SHA512_R2_PIPE v0,  v1,  v2, v3, v26, q1,  q26, v24, v23, v25, 112
    SHA512_SCHED2  v22, v23, v18, v19, v21
    SHA512_R2_PIPE v26, v0,  v3, v2, v1,  q0,  q1,  v25, v16, v24, 128
    SHA512_SCHED2  v23, v16, v19, v20, v22
    SHA512_R2_PIPE v1,  v26, v2, v3, v0,  q26, q0,  v24, v17, v25, 144
    SHA512_SCHED2  v16, v17, v20, v21, v23
    SHA512_R2_PIPE v0,  v1,  v3, v2, v26, q1,  q26, v25, v18, v24, 160
    SHA512_SCHED2  v17, v18, v21, v22, v16
    SHA512_R2_PIPE v26, v0,  v2, v3, v1,  q0,  q1,  v24, v19, v25, 176
    SHA512_SCHED2  v18, v19, v22, v23, v17
    SHA512_R2_PIPE v1,  v26, v3, v2, v0,  q26, q0,  v25, v20, v24, 192
    SHA512_SCHED2  v19, v20, v23, v16, v18

    // Pairs 12..17 (rounds 24..35)
    SHA512_R2_PIPE v0,  v1,  v2, v3, v26, q1,  q26, v24, v21, v25, 208
    SHA512_SCHED2  v20, v21, v16, v17, v19
    SHA512_R2_PIPE v26, v0,  v3, v2, v1,  q0,  q1,  v25, v22, v24, 224
    SHA512_SCHED2  v21, v22, v17, v18, v20
    SHA512_R2_PIPE v1,  v26, v2, v3, v0,  q26, q0,  v24, v23, v25, 240
    SHA512_SCHED2  v22, v23, v18, v19, v21
    SHA512_R2_PIPE v0,  v1,  v3, v2, v26, q1,  q26, v25, v16, v24, 256
    SHA512_SCHED2  v23, v16, v19, v20, v22
    SHA512_R2_PIPE v26, v0,  v2, v3, v1,  q0,  q1,  v24, v17, v25, 272
    SHA512_SCHED2  v16, v17, v20, v21, v23
    SHA512_R2_PIPE v1,  v26, v3, v2, v0,  q26, q0,  v25, v18, v24, 288
    SHA512_SCHED2  v17, v18, v21, v22, v16

    // Pairs 18..23 (rounds 36..47)
    SHA512_R2_PIPE v0,  v1,  v2, v3, v26, q1,  q26, v24, v19, v25, 304
    SHA512_SCHED2  v18, v19, v22, v23, v17
    SHA512_R2_PIPE v26, v0,  v3, v2, v1,  q0,  q1,  v25, v20, v24, 320
    SHA512_SCHED2  v19, v20, v23, v16, v18
    SHA512_R2_PIPE v1,  v26, v2, v3, v0,  q26, q0,  v24, v21, v25, 336
    SHA512_SCHED2  v20, v21, v16, v17, v19
    SHA512_R2_PIPE v0,  v1,  v3, v2, v26, q1,  q26, v25, v22, v24, 352
    SHA512_SCHED2  v21, v22, v17, v18, v20
    SHA512_R2_PIPE v26, v0,  v2, v3, v1,  q0,  q1,  v24, v23, v25, 368
    SHA512_SCHED2  v22, v23, v18, v19, v21
    SHA512_R2_PIPE v1,  v26, v3, v2, v0,  q26, q0,  v25, v16, v24, 384
    SHA512_SCHED2  v23, v16, v19, v20, v22

    // Pairs 24..29 (rounds 48..59)
    SHA512_R2_PIPE v0,  v1,  v2, v3, v26, q1,  q26, v24, v17, v25, 400
    SHA512_SCHED2  v16, v17, v20, v21, v23
    SHA512_R2_PIPE v26, v0,  v3, v2, v1,  q0,  q1,  v25, v18, v24, 416
    SHA512_SCHED2  v17, v18, v21, v22, v16
    SHA512_R2_PIPE v1,  v26, v2, v3, v0,  q26, q0,  v24, v19, v25, 432
    SHA512_SCHED2  v18, v19, v22, v23, v17
    SHA512_R2_PIPE v0,  v1,  v3, v2, v26, q1,  q26, v25, v20, v24, 448
    SHA512_SCHED2  v19, v20, v23, v16, v18
    SHA512_R2_PIPE v26, v0,  v2, v3, v1,  q0,  q1,  v24, v21, v25, 464
    SHA512_SCHED2  v20, v21, v16, v17, v19
    SHA512_R2_PIPE v1,  v26, v3, v2, v0,  q26, q0,  v25, v22, v24, 480
    SHA512_SCHED2  v21, v22, v17, v18, v20

    // Pairs 30..31 (rounds 60..63 — final two schedule updates!)
    SHA512_R2_PIPE v0,  v1,  v2, v3, v26, q1,  q26, v24, v23, v25, 496
    SHA512_SCHED2  v22, v23, v18, v19, v21
    SHA512_R2_PIPE v26, v0,  v3, v2, v1,  q0,  q1,  v25, v16, v24, 512
    SHA512_SCHED2  v23, v16, v19, v20, v22

    // Pairs 32..39 (rounds 64..79 — no schedule updates; spread next-block loads + rev64 across Pairs 32..39)
    subs    x2, x2, #1
    b.eq    L_sha512_last_8pairs

    // Multi-block path: v16..v23 die sequentially; overlap 4 x ldp + 8 x rev64 with sha512h/h2!
    SHA512_R2_PIPE v1,  v26, v2, v3, v0,  q26, q0,  v24, v17, v25, 528
    ldp      q16, q17, [x1], #32
    SHA512_R2_PIPE v0,  v1,  v3, v2, v26, q1,  q26, v25, v18, v24, 544
    rev64    v16.16b, v16.16b
    rev64    v17.16b, v17.16b
    SHA512_R2_PIPE v26, v0,  v2, v3, v1,  q0,  q1,  v24, v19, v25, 560
    ldp      q18, q19, [x1], #32
    SHA512_R2_PIPE v1,  v26, v3, v2, v0,  q26, q0,  v25, v20, v24, 576
    rev64    v18.16b, v18.16b
    rev64    v19.16b, v19.16b
    SHA512_R2_PIPE v0,  v1,  v2, v3, v26, q1,  q26, v24, v21, v25, 592
    ldp      q20, q21, [x1], #32
    SHA512_R2_PIPE v26, v0,  v3, v2, v1,  q0,  q1,  v25, v22, v24, 608
    rev64    v20.16b, v20.16b
    rev64    v21.16b, v21.16b
    SHA512_R2_PIPE v1,  v26, v2, v3, v0,  q26, q0,  v24, v23, v25, 624
    ldp      q22, q23, [x1], #32

    // Pair 39 (rounds 78..79): overlap final rev64 v22/v23 with sha512h/h2
    add      v26.2d, v2.2d, v25.2d
    ext      v27.16b, v1.16b, v3.16b, #8
    ext      v28.16b, v3.16b, v2.16b, #8
    sha512h  q26, q28, v27.2d
    rev64    v22.16b, v22.16b
    add      v2.2d, v1.2d, v26.2d
    sha512h2 q26, q1, v0.2d
    rev64    v23.16b, v23.16b

    // Zero-mov final accumulation: new_AB=v26, new_CD=v0, new_EF=v2, new_GH=v3
    add     v1.2d, v0.2d,  v5.2d
    add     v0.2d, v26.2d, v4.2d
    add     v2.2d, v2.2d,  v6.2d
    add     v3.2d, v3.2d,  v7.2d
    b       L_sha512_blk

    .p2align 4
L_sha512_last_8pairs:
    SHA512_R2_PIPE v1,  v26, v2, v3, v0,  q26, q0,  v24, v17, v25, 528
    SHA512_R2_PIPE v0,  v1,  v3, v2, v26, q1,  q26, v25, v18, v24, 544
    SHA512_R2_PIPE v26, v0,  v2, v3, v1,  q0,  q1,  v24, v19, v25, 560
    SHA512_R2_PIPE v1,  v26, v3, v2, v0,  q26, q0,  v25, v20, v24, 576
    SHA512_R2_PIPE v0,  v1,  v2, v3, v26, q1,  q26, v24, v21, v25, 592
    SHA512_R2_PIPE v26, v0,  v3, v2, v1,  q0,  q1,  v25, v22, v24, 608
    SHA512_R2_PIPE v1,  v26, v2, v3, v0,  q26, q0,  v24, v23, v25, 624
    SHA512_R2_LAST v0, v1, v3, v2, v26, q1, q26, v25
    add     v1.2d, v0.2d,  v5.2d
    add     v0.2d, v26.2d, v4.2d
    add     v2.2d, v2.2d,  v6.2d
    add     v3.2d, v3.2d,  v7.2d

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

#endif // __aarch64__

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
