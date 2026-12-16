// Hand-written ARM64 NEON ML-KEM-768 (FIPS 203, q=3329, n=256) NTT, InvNTT, and BaseMul kernels.
// Uses Becker-Hwang-Kannwischer 4-instruction signed Montgomery multiplication (mul/sqdmulh/sqdmulh/shsub).
// Note: AArch64 indexed 16-bit element ops (.h[idx]) require operand register in v0..v15 -> twiddles use v12..v15,
// while q=3329 (v30.8h) and barrett=20159 (v29.8h) use full vector-vector ops.
// Strictly constant-time (zero secret-dependent branches or memory accesses).

#if defined(__aarch64__)

#if defined(__APPLE__)
#define SYM(name) _##name
#else
#define SYM(name) name
#endif

    .text
    .p2align 4

// Signed Montgomery multiply of vector va.8h by scalar lane (z_reg.h[lane], zq_reg.h[lane]) with z_reg, zq_reg in v0..v15.
// v30.8h = dup(3329); clobbers v24, v25, v26; output in dst.8h
.macro FQMUL_LANE dst, va, z_reg, zq_reg, lane
    mul     v24.8h, \va\().8h, \zq_reg\().h[\lane]
    sqdmulh v25.8h, \va\().8h, \z_reg\().h[\lane]
    sqdmulh v26.8h, v24.8h, v30.8h
    shsub   \dst\().8h, v25.8h, v26.8h
.endm

// Signed Montgomery multiply of vector va.8h by vector vb.8h (vb_qinv = vb * (-3327) mod 2^16)
.macro FQMUL_VEC dst, va, vb, vb_qinv
    mul     v24.8h, \va\().8h, \vb_qinv\().8h
    sqdmulh v25.8h, \va\().8h, \vb\().8h
    sqdmulh v26.8h, v24.8h, v30.8h
    shsub   \dst\().8h, v25.8h, v26.8h
.endm

// Barrett reduction on va.8h (v30.8h=dup(3329), v29.8h=dup(20159))
.macro BARRETT_REDUCE va
    sqdmulh v24.8h, \va\().8h, v29.8h
    srshr   v24.8h, v24.8h, #11
    mls     \va\().8h, v24.8h, v30.8h
.endm

.macro BARRETT_REDUCE2 va, vb
    sqdmulh v24.8h, \va\().8h, v29.8h
    sqdmulh v25.8h, \vb\().8h, v29.8h
    srshr   v24.8h, v24.8h, #11
    srshr   v25.8h, v25.8h, #11
    mls     \va\().8h, v24.8h, v30.8h
    mls     \vb\().8h, v25.8h, v30.8h
.endm

.macro CT_BFLY a, b, z_reg, zq_reg, lane
    FQMUL_LANE v27, \b, \z_reg, \zq_reg, \lane
    sub     \b\().8h, \a\().8h, v27.8h
    add     \a\().8h, \a\().8h, v27.8h
.endm

// Pipelined 2-butterfly CT macro (clobbers v20..v27)
.macro CT_BFLY2 a0, b0, a1, b1, z_reg, zq_reg, lane0, lane1
    mul     v24.8h, \b0\().8h, \zq_reg\().h[\lane0]
    mul     v20.8h, \b1\().8h, \zq_reg\().h[\lane1]
    sqdmulh v25.8h, \b0\().8h, \z_reg\().h[\lane0]
    sqdmulh v21.8h, \b1\().8h, \z_reg\().h[\lane1]
    sqdmulh v26.8h, v24.8h, v30.8h
    sqdmulh v22.8h, v20.8h, v30.8h
    shsub   v27.8h, v25.8h, v26.8h
    shsub   v23.8h, v21.8h, v22.8h
    sub     \b0\().8h, \a0\().8h, v27.8h
    add     \a0\().8h, \a0\().8h, v27.8h
    sub     \b1\().8h, \a1\().8h, v23.8h
    add     \a1\().8h, \a1\().8h, v23.8h
.endm

.macro GS_BFLY a, b, z_reg, zq_reg, lane
    sub     v28.8h, \b\().8h, \a\().8h
    add     \a\().8h, \a\().8h, \b\().8h
    FQMUL_LANE \b, v28, \z_reg, \zq_reg, \lane
.endm

// Pipelined 2-butterfly GS macro (clobbers v20..v28, v31)
.macro GS_BFLY2 a0, b0, a1, b1, z_reg, zq_reg, lane0, lane1
    sub     v28.8h, \b0\().8h, \a0\().8h
    sub     v31.8h, \b1\().8h, \a1\().8h
    add     \a0\().8h, \a0\().8h, \b0\().8h
    add     \a1\().8h, \a1\().8h, \b1\().8h
    mul     v24.8h, v28.8h, \zq_reg\().h[\lane0]
    mul     v20.8h, v31.8h, \zq_reg\().h[\lane1]
    sqdmulh v25.8h, v28.8h, \z_reg\().h[\lane0]
    sqdmulh v21.8h, v31.8h, \z_reg\().h[\lane1]
    sqdmulh v26.8h, v24.8h, v30.8h
    sqdmulh v22.8h, v20.8h, v30.8h
    shsub   \b0\().8h, v25.8h, v26.8h
    shsub   \b1\().8h, v21.8h, v22.8h
.endm

// -----------------------------------------------------------------------------
// void fsus_mlkem_ntt_arm64(int16_t a[256], const int16_t* zetas, const int16_t* zetas_qinv)
// -----------------------------------------------------------------------------
    .globl SYM(fsus_mlkem_ntt_arm64)
SYM(fsus_mlkem_ntt_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    mov     w9, #3329
    mov     w10, #20159
    dup     v30.8h, w9
    dup     v29.8h, w10

    // Fused Layers 1 + 2 (len=128 + len=64) in ONE 4-quarter pass (eliminates 512 B store+reload!).
    // zetas[1..3] sit in v12.h[1..3] and zetas_qinv[1..3] sit in v13.h[1..3].
    ldr     d12, [x1, #0]
    ldr     d13, [x2, #0]
    mov     x3, x0
    add     x4, x0, #128
    add     x5, x0, #256
    add     x6, x0, #384
    mov     w7, #4                      // 4 * 16 = 64 int16_t per quarter = 256 total
    .p2align 4
L_kem_ntt_l12:
    ld1     {v0.8h, v1.8h}, [x3]
    ld1     {v2.8h, v3.8h}, [x4]
    ld1     {v4.8h, v5.8h}, [x5]
    ld1     {v6.8h, v7.8h}, [x6]
    // Layer 1 (len = 128): zeta = zetas[1] (lane 1)
    CT_BFLY2 v0, v4, v1, v5, v12, v13, 1, 1
    CT_BFLY2 v2, v6, v3, v7, v12, v13, 1, 1
    // Layer 2 (len = 64): zetas[2] (lane 2) & zetas[3] (lane 3)
    CT_BFLY2 v0, v2, v1, v3, v12, v13, 2, 2
    CT_BFLY2 v4, v6, v5, v7, v12, v13, 3, 3
    st1     {v0.8h, v1.8h}, [x3], #32
    st1     {v2.8h, v3.8h}, [x4], #32
    st1     {v4.8h, v5.8h}, [x5], #32
    st1     {v6.8h, v7.8h}, [x6], #32
    subs    w7, w7, #1
    b.ne    L_kem_ntt_l12

    // Layers 3..7 (len = 32, 16, 8, 4, 2) fused IN-REGISTERS v0..v7 per 64-coeff block (4 blocks)
    mov     x3, x0
    mov     w11, #0
L_kem_ntt_fused:
    ld1     {v0.8h, v1.8h, v2.8h, v3.8h}, [x3]
    add     x4, x3, #64
    ld1     {v4.8h, v5.8h, v6.8h, v7.8h}, [x4]

    // Layer 3 (len = 32): zetas[4 + b]
    add     w12, w11, #4
    ldr     h12, [x1, w12, uxtw #1]
    ldr     h13, [x2, w12, uxtw #1]
    CT_BFLY2 v0, v4, v1, v5, v12, v13, 0, 0
    CT_BFLY2 v2, v6, v3, v7, v12, v13, 0, 0

    // Layer 4 (len = 16): zetas[8 + 2*b .. +1]
    lsl     w12, w11, #1
    add     w12, w12, #8
    add     x6, x1, w12, uxtw #1
    add     x7, x2, w12, uxtw #1
    ldr     s12, [x6]
    ldr     s13, [x7]
    CT_BFLY2 v0, v2, v1, v3, v12, v13, 0, 0
    CT_BFLY2 v4, v6, v5, v7, v12, v13, 1, 1

    // Layer 5 (len = 8): zetas[16 + 4*b .. +3]
    lsl     w12, w11, #2
    add     w12, w12, #16
    add     x6, x1, w12, uxtw #1
    add     x7, x2, w12, uxtw #1
    ldr     d12, [x6]
    ldr     d13, [x7]
    CT_BFLY2 v0, v1, v2, v3, v12, v13, 0, 1
    CT_BFLY2 v4, v5, v6, v7, v12, v13, 2, 3

    // Layer 6 (len = 4): zetas[32 + 8*b .. +7] — pure zip1/zip2 4x broadcast (saves 12 uops/block!)
    lsl     w12, w11, #3
    add     w12, w12, #32
    add     x6, x1, w12, uxtw #1
    add     x7, x2, w12, uxtw #1
    ldr     q12, [x6]
    ldr     q13, [x7]
    zip1    v14.8h, v12.8h, v12.8h
    zip2    v15.8h, v12.8h, v12.8h
    zip1    v20.8h, v13.8h, v13.8h
    zip2    v21.8h, v13.8h, v13.8h

    .macro KEM_NTT_L6_Z va, vb, zpair, zqpair, is_hi
        trn1    v8.2d,  \va\().2d, \vb\().2d
        trn2    v9.2d,  \va\().2d, \vb\().2d
        .if \is_hi == 0
        zip1    v16.4s, \zpair\().4s,  \zpair\().4s
        zip1    v18.4s, \zqpair\().4s, \zqpair\().4s
        .else
        zip2    v16.4s, \zpair\().4s,  \zpair\().4s
        zip2    v18.4s, \zqpair\().4s, \zqpair\().4s
        .endif
        FQMUL_VEC v27, v9, v16, v18
        sub     v9.8h, v8.8h, v27.8h
        add     v8.8h, v8.8h, v27.8h
        trn1    \va\().2d, v8.2d, v9.2d
        trn2    \vb\().2d, v8.2d, v9.2d
    .endm

    KEM_NTT_L6_Z v0, v1, v14, v20, 0
    KEM_NTT_L6_Z v2, v3, v14, v20, 1
    KEM_NTT_L6_Z v4, v5, v15, v21, 0
    KEM_NTT_L6_Z v6, v7, v15, v21, 1

    // Layer 7 (len = 2): 16 zetas at zetas[64 + 16*b .. +15]
    lsl     w12, w11, #4
    add     w12, w12, #64
    add     x6, x1, w12, uxtw #1
    add     x7, x2, w12, uxtw #1
    ld1     {v12.8h, v13.8h}, [x6]      // zetas[0..7], zetas[8..15]
    ld1     {v14.8h, v15.8h}, [x7]      // zetas_qinv[0..7], zetas_qinv[8..15]

    .macro KEM_NTT_L7 va, vb, zdup, zqdup
        uzp1    v8.4s, \va\().4s, \vb\().4s
        uzp2    v9.4s, \va\().4s, \vb\().4s
        FQMUL_VEC v27, v9, \zdup, \zqdup
        sub     v9.8h, v8.8h, v27.8h
        add     v8.8h, v8.8h, v27.8h
        zip1    \va\().4s, v8.4s, v9.4s
        zip2    \vb\().4s, v8.4s, v9.4s
    .endm

    zip1    v16.8h, v12.8h, v12.8h
    zip1    v18.8h, v14.8h, v14.8h
    KEM_NTT_L7 v0, v1, v16, v18

    zip2    v16.8h, v12.8h, v12.8h
    zip2    v18.8h, v14.8h, v14.8h
    KEM_NTT_L7 v2, v3, v16, v18

    zip1    v16.8h, v13.8h, v13.8h
    zip1    v18.8h, v15.8h, v15.8h
    KEM_NTT_L7 v4, v5, v16, v18

    zip2    v16.8h, v13.8h, v13.8h
    zip2    v18.8h, v15.8h, v15.8h
    KEM_NTT_L7 v6, v7, v16, v18

    BARRETT_REDUCE2 v0, v1
    BARRETT_REDUCE2 v2, v3
    BARRETT_REDUCE2 v4, v5
    BARRETT_REDUCE2 v6, v7

    st1     {v0.8h, v1.8h, v2.8h, v3.8h}, [x3]
    st1     {v4.8h, v5.8h, v6.8h, v7.8h}, [x4]
    add     x3, x3, #128
    add     w11, w11, #1
    cmp     w11, #4
    b.ne    L_kem_ntt_fused

    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
    ret

// -----------------------------------------------------------------------------
// void fsus_mlkem_invntt_arm64(int16_t a[256], const int16_t* inv_zetas, const int16_t* inv_zetas_qinv)
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mlkem_invntt_arm64)
SYM(fsus_mlkem_invntt_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    mov     w9, #3329
    mov     w10, #20159
    dup     v30.8h, w9
    dup     v29.8h, w10

    mov     x3, x0
    mov     w11, #0
L_kem_intt_fused:
    ld1     {v0.8h, v1.8h, v2.8h, v3.8h}, [x3]
    add     x4, x3, #64
    ld1     {v4.8h, v5.8h, v6.8h, v7.8h}, [x4]

    // Layer len = 2: 16 zetas at inv_zetas[16*b .. +15]
    lsl     w12, w11, #4
    add     x6, x1, w12, uxtw #1
    add     x7, x2, w12, uxtw #1
    ld1     {v12.8h, v13.8h}, [x6]
    ld1     {v14.8h, v15.8h}, [x7]

    .macro KEM_INTT_L1 va, vb, zdup, zqdup
        uzp1    v8.4s, \va\().4s, \vb\().4s
        uzp2    v9.4s, \va\().4s, \vb\().4s
        sub     v28.8h, v9.8h, v8.8h
        add     v8.8h,  v8.8h, v9.8h
        FQMUL_VEC v9, v28, \zdup, \zqdup
        zip1    \va\().4s, v8.4s, v9.4s
        zip2    \vb\().4s, v8.4s, v9.4s
    .endm

    zip1    v16.8h, v12.8h, v12.8h
    zip1    v18.8h, v14.8h, v14.8h
    KEM_INTT_L1 v0, v1, v16, v18

    zip2    v16.8h, v12.8h, v12.8h
    zip2    v18.8h, v14.8h, v14.8h
    KEM_INTT_L1 v2, v3, v16, v18

    zip1    v16.8h, v13.8h, v13.8h
    zip1    v18.8h, v15.8h, v15.8h
    KEM_INTT_L1 v4, v5, v16, v18

    zip2    v16.8h, v13.8h, v13.8h
    zip2    v18.8h, v15.8h, v15.8h
    KEM_INTT_L1 v6, v7, v16, v18

    // Layer len = 4: 8 zetas at inv_zetas[64 + 8*b] — pure zip1/zip2 4x broadcast
    lsl     w12, w11, #3
    add     w12, w12, #64
    add     x6, x1, w12, uxtw #1
    add     x7, x2, w12, uxtw #1
    ldr     q12, [x6]
    ldr     q13, [x7]
    zip1    v14.8h, v12.8h, v12.8h
    zip2    v15.8h, v12.8h, v12.8h
    zip1    v20.8h, v13.8h, v13.8h
    zip2    v21.8h, v13.8h, v13.8h

    .macro KEM_INTT_L2_Z va, vb, zpair, zqpair, is_hi
        trn1    v8.2d,  \va\().2d, \vb\().2d
        trn2    v9.2d,  \va\().2d, \vb\().2d
        .if \is_hi == 0
        zip1    v16.4s, \zpair\().4s,  \zpair\().4s
        zip1    v18.4s, \zqpair\().4s, \zqpair\().4s
        .else
        zip2    v16.4s, \zpair\().4s,  \zpair\().4s
        zip2    v18.4s, \zqpair\().4s, \zqpair\().4s
        .endif
        sub     v28.8h, v9.8h, v8.8h
        add     v8.8h,  v8.8h, v9.8h
        FQMUL_VEC v9, v28, v16, v18
        trn1    \va\().2d, v8.2d, v9.2d
        trn2    \vb\().2d, v8.2d, v9.2d
    .endm

    KEM_INTT_L2_Z v0, v1, v14, v20, 0
    KEM_INTT_L2_Z v2, v3, v14, v20, 1
    KEM_INTT_L2_Z v4, v5, v15, v21, 0
    KEM_INTT_L2_Z v6, v7, v15, v21, 1

    // Layer len = 8: 4 zetas at inv_zetas[96 + 4*b]
    lsl     w12, w11, #2
    add     w12, w12, #96
    add     x6, x1, w12, uxtw #1
    add     x7, x2, w12, uxtw #1
    ldr     d12, [x6]
    ldr     d13, [x7]
    GS_BFLY2 v0, v1, v2, v3, v12, v13, 0, 1
    GS_BFLY2 v4, v5, v6, v7, v12, v13, 2, 3

    BARRETT_REDUCE2 v0, v2
    BARRETT_REDUCE2 v4, v6

    // Layer len = 16: 2 zetas at inv_zetas[112 + 2*b]
    lsl     w12, w11, #1
    add     w12, w12, #112
    add     x6, x1, w12, uxtw #1
    add     x7, x2, w12, uxtw #1
    ldr     s12, [x6]
    ldr     s13, [x7]
    GS_BFLY2 v0, v2, v1, v3, v12, v13, 0, 0
    GS_BFLY2 v4, v6, v5, v7, v12, v13, 1, 1

    // Layer len = 32: 1 zeta at inv_zetas[120 + b]
    add     w12, w11, #120
    ldr     h12, [x1, w12, uxtw #1]
    ldr     h13, [x2, w12, uxtw #1]
    GS_BFLY2 v0, v4, v1, v5, v12, v13, 0, 0
    GS_BFLY2 v2, v6, v3, v7, v12, v13, 0, 0

    BARRETT_REDUCE2 v0, v1
    BARRETT_REDUCE2 v2, v3

    st1     {v0.8h, v1.8h, v2.8h, v3.8h}, [x3]
    st1     {v4.8h, v5.8h, v6.8h, v7.8h}, [x4]
    add     x3, x3, #128
    add     w11, w11, #1
    cmp     w11, #4
    b.ne    L_kem_intt_fused

    // Fused Layers 6 + 7 (len=64 + len=128 + final Montgomery scale by f = inv_zetas[127]).
    // Eliminates 512 B intermediate store+reload!
    // inv_zetas[124..127] = {z64_0, z64_1, f_z1, f} in v12.h[0..3]; *_qinv in v13.h[0..3].
    ldr     d12, [x1, #248]
    ldr     d13, [x2, #248]
    mov     x3, x0
    add     x4, x0, #128
    add     x5, x0, #256
    add     x6, x0, #384
    mov     w7, #4
    .p2align 4
L_kem_intt_l67:
    ld1     {v0.8h, v1.8h}, [x3]
    ld1     {v2.8h, v3.8h}, [x4]
    ld1     {v4.8h, v5.8h}, [x5]
    ld1     {v6.8h, v7.8h}, [x6]

    // Layer 6 (len = 64): (q0,q1) with lane 0, (q2,q3) with lane 1 + Barrett on sum halves
    GS_BFLY2 v0, v2, v1, v3, v12, v13, 0, 0
    GS_BFLY2 v4, v6, v5, v7, v12, v13, 1, 1
    BARRETT_REDUCE2 v0, v1
    BARRETT_REDUCE2 v4, v5

    // Layer 7 (len = 128) + fused final scale: Pair A = (v0,v4) & (v1,v5)
    sub     v16.8h, v4.8h, v0.8h
    sub     v18.8h, v5.8h, v1.8h
    add     v0.8h,  v0.8h, v4.8h
    add     v1.8h,  v1.8h, v5.8h
    mul     v24.8h, v0.8h,  v13.h[3]
    mul     v20.8h, v1.8h,  v13.h[3]
    mul     v26.8h, v16.8h, v13.h[2]
    mul     v22.8h, v18.8h, v13.h[2]
    sqdmulh v25.8h, v0.8h,  v12.h[3]
    sqdmulh v21.8h, v1.8h,  v12.h[3]
    sqdmulh v17.8h, v16.8h, v12.h[2]
    sqdmulh v19.8h, v18.8h, v12.h[2]
    sqdmulh v24.8h, v24.8h, v30.8h
    sqdmulh v20.8h, v20.8h, v30.8h
    sqdmulh v26.8h, v26.8h, v30.8h
    sqdmulh v22.8h, v22.8h, v30.8h
    shsub   v0.8h,  v25.8h, v24.8h
    shsub   v1.8h,  v21.8h, v20.8h
    shsub   v4.8h,  v17.8h, v26.8h
    shsub   v5.8h,  v19.8h, v22.8h

    // Pair B = (v2,v6) & (v3,v7)
    sub     v16.8h, v6.8h, v2.8h
    sub     v18.8h, v7.8h, v3.8h
    add     v2.8h,  v2.8h, v6.8h
    add     v3.8h,  v3.8h, v7.8h
    mul     v24.8h, v2.8h,  v13.h[3]
    mul     v20.8h, v3.8h,  v13.h[3]
    mul     v26.8h, v16.8h, v13.h[2]
    mul     v22.8h, v18.8h, v13.h[2]
    sqdmulh v25.8h, v2.8h,  v12.h[3]
    sqdmulh v21.8h, v3.8h,  v12.h[3]
    sqdmulh v17.8h, v16.8h, v12.h[2]
    sqdmulh v19.8h, v18.8h, v12.h[2]
    sqdmulh v24.8h, v24.8h, v30.8h
    sqdmulh v20.8h, v20.8h, v30.8h
    sqdmulh v26.8h, v26.8h, v30.8h
    sqdmulh v22.8h, v22.8h, v30.8h
    shsub   v2.8h,  v25.8h, v24.8h
    shsub   v3.8h,  v21.8h, v20.8h
    shsub   v6.8h,  v17.8h, v26.8h
    shsub   v7.8h,  v19.8h, v22.8h

    st1     {v0.8h, v1.8h}, [x3], #32
    st1     {v2.8h, v3.8h}, [x4], #32
    st1     {v4.8h, v5.8h}, [x5], #32
    st1     {v6.8h, v7.8h}, [x6], #32
    subs    w7, w7, #1
    b.ne    L_kem_intt_l67

    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
    ret

// -----------------------------------------------------------------------------
// void fsus_mlkem_basemul_acc_arm64(
//     int16_t r[256], const int16_t a[256], const int16_t b[256],
//     const int16_t* bm_zetas, const int16_t* bm_zetas_qinv, int accumulate)
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mlkem_basemul_acc_arm64)
SYM(fsus_mlkem_basemul_acc_arm64):
    stp     d8,  d9,  [sp, #-32]!
    stp     d10, d11, [sp, #16]

    mov     w9, #3329
    mov     w10, #-3327
    dup     v30.8h, w9
    dup     v31.8h, w10
    mov     w11, #16

    .p2align 4
L_kem_bm_loop:
    ld1     {v0.8h, v1.8h}, [x1], #32
    ld1     {v2.8h, v3.8h}, [x2], #32
    ld1     {v20.8h}, [x3], #16
    ld1     {v21.8h}, [x4], #16

    uzp1    v4.8h, v0.8h, v1.8h         // a0[0..7]
    uzp2    v5.8h, v0.8h, v1.8h         // a1[0..7]
    uzp1    v6.8h, v2.8h, v3.8h         // b0[0..7]
    uzp2    v7.8h, v2.8h, v3.8h         // b1[0..7]

    mul     v8.8h, v6.8h, v31.8h        // b0_qinv
    mul     v9.8h, v7.8h, v31.8h        // b1_qinv

    FQMUL_VEC v10, v5, v7, v9           // fqmul(a1, b1)
    FQMUL_VEC v10, v10, v20, v21        // * zeta
    FQMUL_VEC v11, v4, v6, v8           // + fqmul(a0, b0)
    add     v10.8h, v10.8h, v11.8h

    FQMUL_VEC v11, v4, v7, v9           // fqmul(a0, b1)
    FQMUL_VEC v22, v5, v6, v8           // + fqmul(a1, b0)
    add     v11.8h, v11.8h, v22.8h

    zip1    v0.8h, v10.8h, v11.8h
    zip2    v1.8h, v10.8h, v11.8h

    cbz     w5, L_kem_bm_store
    ld1     {v2.8h, v3.8h}, [x0]
    add     v0.8h, v0.8h, v2.8h
    add     v1.8h, v1.8h, v3.8h
L_kem_bm_store:
    st1     {v0.8h, v1.8h}, [x0], #32
    subs    w11, w11, #1
    b.ne    L_kem_bm_loop

    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #32
    ret

// -----------------------------------------------------------------------------
// void fsus_mlkem_polyvec_dot3_arm64(
//     int16_t r[256], const int16_t a[3][256], const int16_t b[3][256],
//     const int16_t* bm_zetas)
//   Fused 3-way lazy 32-bit basemul dot product: only 3 Montgomery reductions per 3-term pair
//   (vs 15 in 3x basemul_acc!), zero intermediate loads/stores, zero callee-saved spills!
//   Output coefficients are strictly in (-q, q).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mlkem_polyvec_dot3_arm64)
SYM(fsus_mlkem_polyvec_dot3_arm64):
    mov     w9, #3329
    mov     w10, #-3327
    dup     v30.8h, w9                  // q = 3329
    dup     v31.8h, w10                 // qinv = -3327

    add     x4, x1, #512                // a[1]
    add     x5, x1, #1024               // a[2]
    add     x6, x2, #512                // b[1]
    add     x7, x2, #1024               // b[2]
    mov     w11, #16                    // 16 * 8 pairs = 128 pairs (256 coeffs)

    .p2align 4
L_kem_dot3_loop:
    // k = 0
    ld1     {v6.8h,  v7.8h},  [x1], #32
    ld1     {v16.8h, v17.8h}, [x2], #32
    uzp1    v18.8h, v6.8h,  v7.8h       // a0
    uzp2    v19.8h, v6.8h,  v7.8h       // a1
    uzp1    v20.8h, v16.8h, v17.8h      // b0
    uzp2    v21.8h, v16.8h, v17.8h      // b1
    smull   v0.4s,  v18.4h, v20.4h      // a0 * b0 (lo)
    smull2  v1.4s,  v18.8h, v20.8h      // a0 * b0 (hi)
    smull   v2.4s,  v19.4h, v21.4h      // a1 * b1 (lo)
    smull2  v3.4s,  v19.8h, v21.8h      // a1 * b1 (hi)
    smull   v4.4s,  v18.4h, v21.4h      // a0 * b1 (lo)
    smull2  v5.4s,  v18.8h, v21.8h      // a0 * b1 (hi)
    smlal   v4.4s,  v19.4h, v20.4h      // + a1 * b0 (lo)
    smlal2  v5.4s,  v19.8h, v20.8h      // + a1 * b0 (hi)

    // k = 1
    ld1     {v6.8h,  v7.8h},  [x4], #32
    ld1     {v16.8h, v17.8h}, [x6], #32
    uzp1    v18.8h, v6.8h,  v7.8h
    uzp2    v19.8h, v6.8h,  v7.8h
    uzp1    v20.8h, v16.8h, v17.8h
    uzp2    v21.8h, v16.8h, v17.8h
    smlal   v0.4s,  v18.4h, v20.4h
    smlal2  v1.4s,  v18.8h, v20.8h
    smlal   v2.4s,  v19.4h, v21.4h
    smlal2  v3.4s,  v19.8h, v21.8h
    smlal   v4.4s,  v18.4h, v21.4h
    smlal2  v5.4s,  v18.8h, v21.8h
    smlal   v4.4s,  v19.4h, v20.4h
    smlal2  v5.4s,  v19.8h, v20.8h

    // k = 2
    ld1     {v6.8h,  v7.8h},  [x5], #32
    ld1     {v16.8h, v17.8h}, [x7], #32
    uzp1    v18.8h, v6.8h,  v7.8h
    uzp2    v19.8h, v6.8h,  v7.8h
    uzp1    v20.8h, v16.8h, v17.8h
    uzp2    v21.8h, v16.8h, v17.8h
    smlal   v0.4s,  v18.4h, v20.4h
    smlal2  v1.4s,  v18.8h, v20.8h
    smlal   v2.4s,  v19.4h, v21.4h
    smlal2  v3.4s,  v19.8h, v21.8h
    smlal   v4.4s,  v18.4h, v21.4h
    smlal2  v5.4s,  v18.8h, v21.8h
    smlal   v4.4s,  v19.4h, v20.4h
    smlal2  v5.4s,  v19.8h, v20.8h

    // 1. Reduce sum(a1*b1) -> t1, then accumulate t1 * bm_zetas into sum(a0*b0)
    uzp1    v23.8h, v2.8h, v3.8h
    ld1     {v22.8h}, [x3], #16
    mul     v23.8h, v23.8h, v31.8h
    smlsl   v2.4s,  v23.4h, v30.4h
    smlsl2  v3.4s,  v23.8h, v30.8h
    uzp2    v23.8h, v2.8h, v3.8h
    smlal   v0.4s,  v23.4h, v22.4h
    smlal2  v1.4s,  v23.8h, v22.8h

    // 2. Parallel Montgomery reduction of c0 = (v0,v1) and c1 = (v4,v5)
    uzp1    v23.8h, v0.8h, v1.8h
    uzp1    v24.8h, v4.8h, v5.8h
    mul     v23.8h, v23.8h, v31.8h
    mul     v24.8h, v24.8h, v31.8h
    smlsl   v0.4s,  v23.4h, v30.4h
    smlsl2  v1.4s,  v23.8h, v30.8h
    smlsl   v4.4s,  v24.4h, v30.4h
    smlsl2  v5.4s,  v24.8h, v30.8h
    uzp2    v23.8h, v0.8h, v1.8h
    uzp2    v24.8h, v4.8h, v5.8h

    zip1    v0.8h,  v23.8h, v24.8h
    zip2    v1.8h,  v23.8h, v24.8h
    st1     {v0.8h, v1.8h}, [x0], #32

    subs    w11, w11, #1
    b.ne    L_kem_dot3_loop
    ret

// -----------------------------------------------------------------------------
// void fsus_mlkem_polyvec_dot3_x3_arm64(
//     int16_t r[3][256], const int16_t a[3][3][256], const int16_t b[3][256],
//     const int16_t* bm_zetas)
//   Computes all 3 rows r[row] = sum_{k=0..2} basemul(a[row][k], b[k]) in ONE pass
//   over b[0..2] and bm_zetas (3x fewer loads & uzps of b and bm_zetas!).
//   Zero x18 usage, strictly constant-time.
// -----------------------------------------------------------------------------
.macro KEM_DOT3_ROW_INIT c0l, c0h, c1l, c1h, c2l, c2h, aptr
    ld1     {v20.8h, v21.8h}, [\aptr], #32
    uzp1    v22.8h, v20.8h, v21.8h
    uzp2    v23.8h, v20.8h, v21.8h
    smull   \c0l\().4s, v22.4h, v18.4h
    smull2  \c0h\().4s, v22.8h, v18.8h
    smull   \c1l\().4s, v23.4h, v19.4h
    smull2  \c1h\().4s, v23.8h, v19.8h
    smull   \c2l\().4s, v22.4h, v19.4h
    smull2  \c2h\().4s, v22.8h, v19.8h
    smlal   \c2l\().4s, v23.4h, v18.4h
    smlal2  \c2h\().4s, v23.8h, v18.8h
.endm

.macro KEM_DOT3_ROW_ACC c0l, c0h, c1l, c1h, c2l, c2h, aptr
    ld1     {v20.8h, v21.8h}, [\aptr], #32
    uzp1    v22.8h, v20.8h, v21.8h
    uzp2    v23.8h, v20.8h, v21.8h
    smlal   \c0l\().4s, v22.4h, v18.4h
    smlal2  \c0h\().4s, v22.8h, v18.8h
    smlal   \c1l\().4s, v23.4h, v19.4h
    smlal2  \c1h\().4s, v23.8h, v19.8h
    smlal   \c2l\().4s, v22.4h, v19.4h
    smlal2  \c2h\().4s, v22.8h, v19.8h
    smlal   \c2l\().4s, v23.4h, v18.4h
    smlal2  \c2h\().4s, v23.8h, v18.8h
.endm

.macro KEM_DOT3_ROW_FINISH c0l, c0h, c1l, c1h, c2l, c2h, rptr
    uzp1    v23.8h, \c1l\().8h, \c1h\().8h
    mul     v23.8h, v23.8h, v31.8h
    smlsl   \c1l\().4s, v23.4h, v30.4h
    smlsl2  \c1h\().4s, v23.8h, v30.8h
    uzp2    v23.8h, \c1l\().8h, \c1h\().8h
    smlal   \c0l\().4s, v23.4h, v22.4h
    smlal2  \c0h\().4s, v23.8h, v22.8h

    uzp1    v23.8h, \c0l\().8h, \c0h\().8h
    uzp1    v24.8h, \c2l\().8h, \c2h\().8h
    mul     v23.8h, v23.8h, v31.8h
    mul     v24.8h, v24.8h, v31.8h
    smlsl   \c0l\().4s, v23.4h, v30.4h
    smlsl2  \c0h\().4s, v23.8h, v30.8h
    smlsl   \c2l\().4s, v24.4h, v30.4h
    smlsl2  \c2h\().4s, v24.8h, v30.8h
    uzp2    v23.8h, \c0l\().8h, \c0h\().8h
    uzp2    v24.8h, \c2l\().8h, \c2h\().8h

    zip1    v25.8h, v23.8h, v24.8h
    zip2    v26.8h, v23.8h, v24.8h
    st1     {v25.8h, v26.8h}, [\rptr], #32
.endm

    .p2align 4
    .globl SYM(fsus_mlkem_polyvec_dot3_x3_arm64)
SYM(fsus_mlkem_polyvec_dot3_x3_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    mov     w9,  #3329
    mov     w10, #-3327
    dup     v30.8h, w9                  // q = 3329
    dup     v31.8h, w10                 // qinv = -3327

    add     x4,  x2,  #512              // b[1]
    add     x5,  x2,  #1024             // b[2]
    add     x8,  x0,  #512              // r[1]
    add     x9,  x0,  #1024             // r[2]
    add     x10, x1,  #512              // a[0][1]
    add     x11, x1,  #1024             // a[0][2]
    add     x12, x1,  #1536             // a[1][0]
    add     x13, x1,  #2048             // a[1][1]
    add     x14, x1,  #2560             // a[1][2]
    add     x15, x1,  #3072             // a[2][0]
    add     x16, x1,  #3584             // a[2][1]
    add     x17, x1,  #4096             // a[2][2]
    mov     w6,  #16

    .p2align 4
L_kem_dot3_x3_loop:
    // k = 0: load b[0] once for all 3 rows
    ld1     {v20.8h, v21.8h}, [x2], #32
    uzp1    v18.8h, v20.8h, v21.8h
    uzp2    v19.8h, v20.8h, v21.8h
    KEM_DOT3_ROW_INIT v0,  v1,  v2,  v3,  v4,  v5,  x1
    KEM_DOT3_ROW_INIT v6,  v7,  v8,  v9,  v10, v11, x12
    KEM_DOT3_ROW_INIT v12, v13, v14, v15, v16, v17, x15

    // k = 1: load b[1] once for all 3 rows
    ld1     {v20.8h, v21.8h}, [x4], #32
    uzp1    v18.8h, v20.8h, v21.8h
    uzp2    v19.8h, v20.8h, v21.8h
    KEM_DOT3_ROW_ACC  v0,  v1,  v2,  v3,  v4,  v5,  x10
    KEM_DOT3_ROW_ACC  v6,  v7,  v8,  v9,  v10, v11, x13
    KEM_DOT3_ROW_ACC  v12, v13, v14, v15, v16, v17, x16

    // k = 2: load b[2] once for all 3 rows
    ld1     {v20.8h, v21.8h}, [x5], #32
    uzp1    v18.8h, v20.8h, v21.8h
    uzp2    v19.8h, v20.8h, v21.8h
    KEM_DOT3_ROW_ACC  v0,  v1,  v2,  v3,  v4,  v5,  x11
    KEM_DOT3_ROW_ACC  v6,  v7,  v8,  v9,  v10, v11, x14
    KEM_DOT3_ROW_ACC  v12, v13, v14, v15, v16, v17, x17

    // Load bm_zetas once for all 3 rows and reduce
    ld1     {v22.8h}, [x3], #16
    KEM_DOT3_ROW_FINISH v0,  v1,  v2,  v3,  v4,  v5,  x0
    KEM_DOT3_ROW_FINISH v6,  v7,  v8,  v9,  v10, v11, x8
    KEM_DOT3_ROW_FINISH v12, v13, v14, v15, v16, v17, x9

    subs    w6, w6, #1
    b.ne    L_kem_dot3_x3_loop

    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
    ret

#endif // __aarch64__

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
