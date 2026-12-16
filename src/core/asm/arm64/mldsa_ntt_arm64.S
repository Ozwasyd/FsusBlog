// Hand-written ARM64 NEON ML-DSA-65 (FIPS 204, q=8380417, n=256) NTT, InvNTT, and PointwiseMul kernels.
// Uses 4-instruction 32-bit signed Montgomery multiplication (mul/sqdmulh/sqdmulh/shsub).
// Fuses layers len=32..1 in NEON registers v0..v15 (64 int32_t per block = zero memory traffic across 6 layers!).
// Strictly constant-time (zero secret-dependent branches or memory accesses).

#if defined(__aarch64__)

#if defined(__APPLE__)
#define SYM(name) _##name
#else
#define SYM(name) name
#endif

    .text
    .p2align 4

// 32-bit signed Montgomery multiply: dst.4s = (va.4s * z) * 2^-32 mod q (q = 8380417 in v30.s[0])
.macro DSA_MONT_LANE dst, va, z_reg, zq_reg, lane
    mul     v24.4s, \va\().4s, \zq_reg\().s[\lane]
    sqdmulh v25.4s, \va\().4s, \z_reg\().s[\lane]
    sqdmulh v26.4s, v24.4s, v30.s[0]
    shsub   \dst\().4s, v25.4s, v26.4s
.endm

// 32-bit signed Montgomery multiply by vector vb.4s with pre-twisted vb_qinv.4s
.macro DSA_MONT_VEC dst, va, vb, vb_qinv
    mul     v24.4s, \va\().4s, \vb_qinv\().4s
    sqdmulh v25.4s, \va\().4s, \vb\().4s
    sqdmulh v26.4s, v24.4s, v30.s[0]
    shsub   \dst\().4s, v25.4s, v26.4s
.endm

.macro DSA_CT_BFLY a, b, z_reg, zq_reg, lane
    DSA_MONT_LANE v27, \b, \z_reg, \zq_reg, \lane
    sub     \b\().4s, \a\().4s, v27.4s
    add     \a\().4s, \a\().4s, v27.4s
.endm

// Pipelined 2-butterfly CT macro: saturates 4-wide NEON mul/sqdmulh pipes (clobbers v16, v24..v29, v31)
.macro DSA_CT_BFLY2 a0, b0, a1, b1, z_reg, zq_reg, lane0, lane1
    mul     v24.4s, \b0\().4s, \zq_reg\().s[\lane0]
    mul     v28.4s, \b1\().4s, \zq_reg\().s[\lane1]
    sqdmulh v25.4s, \b0\().4s, \z_reg\().s[\lane0]
    sqdmulh v29.4s, \b1\().4s, \z_reg\().s[\lane1]
    sqdmulh v26.4s, v24.4s, v30.s[0]
    sqdmulh v31.4s, v28.4s, v30.s[0]
    shsub   v27.4s, v25.4s, v26.4s
    shsub   v16.4s, v29.4s, v31.4s
    sub     \b0\().4s, \a0\().4s, v27.4s
    add     \a0\().4s, \a0\().4s, v27.4s
    sub     \b1\().4s, \a1\().4s, v16.4s
    add     \a1\().4s, \a1\().4s, v16.4s
.endm

.macro DSA_GS_BFLY a, b, z_reg, zq_reg, lane
    sub     v28.4s, \a\().4s, \b\().4s
    add     \a\().4s, \a\().4s, \b\().4s
    DSA_MONT_LANE \b, v28, \z_reg, \zq_reg, \lane
.endm

// Pipelined 2-butterfly GS macro: saturates 4-wide NEON mul/sqdmulh pipes (clobbers v16, v17, v24..v29, v31)
.macro DSA_GS_BFLY2 a0, b0, a1, b1, z_reg, zq_reg, lane0, lane1
    sub     v16.4s, \a0\().4s, \b0\().4s
    sub     v17.4s, \a1\().4s, \b1\().4s
    add     \a0\().4s, \a0\().4s, \b0\().4s
    add     \a1\().4s, \a1\().4s, \b1\().4s
    mul     v24.4s, v16.4s, \zq_reg\().s[\lane0]
    mul     v28.4s, v17.4s, \zq_reg\().s[\lane1]
    sqdmulh v25.4s, v16.4s, \z_reg\().s[\lane0]
    sqdmulh v29.4s, v17.4s, \z_reg\().s[\lane1]
    sqdmulh v26.4s, v24.4s, v30.s[0]
    sqdmulh v31.4s, v28.4s, v30.s[0]
    shsub   \b0\().4s, v25.4s, v26.4s
    shsub   \b1\().4s, v29.4s, v31.4s
.endm

// Shared macro: NTT layers 3..8 (len=32..1) in registers v0..v15 for block b=w11.
// Reads x1=zetas, x2=zetas_qinv, v30=q. Clobbers x6, x7, w12, v16..v29, v31. Preserves x0, x3, x11, x14, x15.
.macro DSA_NTT_L7_PAIR2 va, vb, vc, vd, zvec, zqvec
    trn1    v16.2d, \va\().2d, \vb\().2d
    trn2    v17.2d, \va\().2d, \vb\().2d
    trn1    v18.2d, \vc\().2d, \vd\().2d
    trn2    v19.2d, \vc\().2d, \vd\().2d
    zip1    v24.4s, \zvec\().4s, \zvec\().4s
    zip2    v25.4s, \zvec\().4s, \zvec\().4s
    zip1    v26.4s, \zqvec\().4s, \zqvec\().4s
    zip2    v27.4s, \zqvec\().4s, \zqvec\().4s
    mul     v28.4s, v17.4s, v26.4s
    mul     v29.4s, v19.4s, v27.4s
    sqdmulh v24.4s, v17.4s, v24.4s
    sqdmulh v25.4s, v19.4s, v25.4s
    sqdmulh v26.4s, v28.4s, v30.s[0]
    sqdmulh v27.4s, v29.4s, v30.s[0]
    shsub   v28.4s, v24.4s, v26.4s
    shsub   v29.4s, v25.4s, v27.4s
    sub     v17.4s, v16.4s, v28.4s
    add     v16.4s, v16.4s, v28.4s
    sub     v19.4s, v18.4s, v29.4s
    add     v18.4s, v18.4s, v29.4s
    trn1    \va\().2d, v16.2d, v17.2d
    trn2    \vb\().2d, v16.2d, v17.2d
    trn1    \vc\().2d, v18.2d, v19.2d
    trn2    \vd\().2d, v18.2d, v19.2d
.endm

.macro DSA_NTT_L8_PAIR2 va, vb, vc, vd
    ld1     {v20.4s, v21.4s}, [x6], #32
    ld1     {v22.4s, v23.4s}, [x7], #32
    uzp1    v16.4s, \va\().4s, \vb\().4s
    uzp2    v17.4s, \va\().4s, \vb\().4s
    uzp1    v18.4s, \vc\().4s, \vd\().4s
    uzp2    v19.4s, \vc\().4s, \vd\().4s
    mul     v24.4s, v17.4s, v22.4s
    mul     v28.4s, v19.4s, v23.4s
    sqdmulh v25.4s, v17.4s, v20.4s
    sqdmulh v29.4s, v19.4s, v21.4s
    sqdmulh v26.4s, v24.4s, v30.s[0]
    sqdmulh v31.4s, v28.4s, v30.s[0]
    shsub   v27.4s, v25.4s, v26.4s
    shsub   v24.4s, v29.4s, v31.4s
    sub     v17.4s, v16.4s, v27.4s
    add     v16.4s, v16.4s, v27.4s
    sub     v19.4s, v18.4s, v24.4s
    add     v18.4s, v18.4s, v24.4s
    zip1    \va\().4s, v16.4s, v17.4s
    zip2    \vb\().4s, v16.4s, v17.4s
    zip1    \vc\().4s, v18.4s, v19.4s
    zip2    \vd\().4s, v18.4s, v19.4s
.endm

.macro DSA_NTT_BLOCK_BODY
    // Layer 3 (len = 32): zetas[4 + b]
    add     w12, w11, #4
    ldr     s20, [x1, w12, uxtw #2]
    ldr     s21, [x2, w12, uxtw #2]
    DSA_CT_BFLY2 v0, v8,  v1, v9,  v20, v21, 0, 0
    DSA_CT_BFLY2 v2, v10, v3, v11, v20, v21, 0, 0
    DSA_CT_BFLY2 v4, v12, v5, v13, v20, v21, 0, 0
    DSA_CT_BFLY2 v6, v14, v7, v15, v20, v21, 0, 0

    // Layer 4 (len = 16): zetas[8 + 2*b .. +1]
    lsl     w12, w11, #1
    add     w12, w12, #8
    add     x6, x1, w12, uxtw #2
    add     x7, x2, w12, uxtw #2
    ldr     d20, [x6]
    ldr     d21, [x7]
    DSA_CT_BFLY2 v0, v4,  v1, v5,  v20, v21, 0, 0
    DSA_CT_BFLY2 v2, v6,  v3, v7,  v20, v21, 0, 0
    DSA_CT_BFLY2 v8, v12, v9, v13, v20, v21, 1, 1
    DSA_CT_BFLY2 v10, v14, v11, v15, v20, v21, 1, 1

    // Layer 5 (len = 8): zetas[16 + 4*b .. +3]
    lsl     w12, w11, #2
    add     w12, w12, #16
    add     x6, x1, w12, uxtw #2
    add     x7, x2, w12, uxtw #2
    ldr     q20, [x6]
    ldr     q21, [x7]
    DSA_CT_BFLY2 v0, v2,   v1, v3,   v20, v21, 0, 0
    DSA_CT_BFLY2 v4, v6,   v5, v7,   v20, v21, 1, 1
    DSA_CT_BFLY2 v8, v10,  v9, v11,  v20, v21, 2, 2
    DSA_CT_BFLY2 v12, v14, v13, v15, v20, v21, 3, 3

    // Layer 6 (len = 4): zetas[32 + 8*b .. +7]
    lsl     w12, w11, #3
    add     w12, w12, #32
    add     x6, x1, w12, uxtw #2
    add     x7, x2, w12, uxtw #2
    ld1     {v20.4s, v21.4s}, [x6]
    ld1     {v22.4s, v23.4s}, [x7]
    DSA_CT_BFLY2 v0,  v1,  v2,  v3,  v20, v22, 0, 1
    DSA_CT_BFLY2 v4,  v5,  v6,  v7,  v20, v22, 2, 3
    DSA_CT_BFLY2 v8,  v9,  v10, v11, v21, v23, 0, 1
    DSA_CT_BFLY2 v12, v13, v14, v15, v21, v23, 2, 3

    // Layer 7 (len = 2): 2-way pipelined pairs saturate all 4 NEON pipes!
    lsl     w12, w11, #4
    add     w12, w12, #64
    add     x6, x1, w12, uxtw #2
    add     x7, x2, w12, uxtw #2
    ld1     {v20.4s, v21.4s}, [x6], #32
    ld1     {v22.4s, v23.4s}, [x7], #32
    DSA_NTT_L7_PAIR2 v0,  v1,  v2,  v3,  v20, v22
    DSA_NTT_L7_PAIR2 v4,  v5,  v6,  v7,  v21, v23
    ld1     {v20.4s, v21.4s}, [x6]
    ld1     {v22.4s, v23.4s}, [x7]
    DSA_NTT_L7_PAIR2 v8,  v9,  v10, v11, v20, v22
    DSA_NTT_L7_PAIR2 v12, v13, v14, v15, v21, v23

    // Layer 8 (len = 1): 2-way pipelined pairs + ld1 pair zeta loads!
    lsl     w12, w11, #5
    add     w12, w12, #128
    add     x6, x1, w12, uxtw #2
    add     x7, x2, w12, uxtw #2
    DSA_NTT_L8_PAIR2 v0,  v1,  v2,  v3
    DSA_NTT_L8_PAIR2 v4,  v5,  v6,  v7
    DSA_NTT_L8_PAIR2 v8,  v9,  v10, v11
    DSA_NTT_L8_PAIR2 v12, v13, v14, v15
.endm

// -----------------------------------------------------------------------------
// void fsus_mldsa_ntt_arm64(int32_t a[256], const int32_t* zetas, const int32_t* zetas_qinv)
// void fsus_mldsa_ntt_out_arm64(int32_t dst[256], const int32_t src[256],
//                               const int32_t* zetas, const int32_t* zetas_qinv)
//   Out-of-place NTT eliminates duplicate y->y_hat writes in ML-DSA Sign!
//   Supports dst == src safely (all 4 quarters read before written).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_ntt_arm64)
SYM(fsus_mldsa_ntt_arm64):
    mov     x3, x2
    mov     x2, x1
    mov     x1, x0
    .globl SYM(fsus_mldsa_ntt_out_arm64)
SYM(fsus_mldsa_ntt_out_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    // Load q = 8380417 = 0x7FE001 into v30.4s
    movz    w13, #0xE001
    movk    w13, #0x007F, lsl #16
    dup     v30.4s, w13

    // Fused Layers 1 + 2 (len=128 + len=64) reading from src (x1) -> dst (x0)!
    ldr     q20, [x2, #0]
    ldr     q21, [x3, #0]
    mov     x8,  x1
    add     x9,  x1, #256
    add     x10, x1, #512
    add     x11, x1, #768
    mov     x4,  x0
    add     x5,  x0, #256
    add     x6,  x0, #512
    add     x7,  x0, #768
    mov     w12, #8                     // 8 * 8 = 64 int32_t per quarter = 256 total
    .p2align 4
L_dsa_ntt_l12:
    ld1     {v0.4s, v1.4s}, [x8], #32
    ld1     {v2.4s, v3.4s}, [x9], #32
    ld1     {v4.4s, v5.4s}, [x10], #32
    ld1     {v6.4s, v7.4s}, [x11], #32
    // Layer 1 (len = 128): zeta = zetas[1] (lane 1)
    DSA_CT_BFLY2 v0, v4, v1, v5, v20, v21, 1, 1
    DSA_CT_BFLY2 v2, v6, v3, v7, v20, v21, 1, 1
    // Layer 2 (len = 64): zetas[2] (lane 2) & zetas[3] (lane 3)
    DSA_CT_BFLY2 v0, v2, v1, v3, v20, v21, 2, 2
    DSA_CT_BFLY2 v4, v6, v5, v7, v20, v21, 3, 3
    st1     {v0.4s, v1.4s}, [x4], #32
    st1     {v2.4s, v3.4s}, [x5], #32
    st1     {v4.4s, v5.4s}, [x6], #32
    st1     {v6.4s, v7.4s}, [x7], #32
    subs    w12, w12, #1
    b.ne    L_dsa_ntt_l12

    // Layers 3..8 (len = 32..1) fused IN-REGISTERS v0..v15 per 64-coeff block (4 blocks) on dst (x0)!
    mov     x1, x2                      // zetas
    mov     x2, x3                      // zetas_qinv
    mov     x3, x0
    mov     w11, #0
    .p2align 4
L_dsa_ntt_fused:
    mov     x4, x3
    ld1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x4], #64
    ld1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x4], #64
    ld1     {v8.4s,  v9.4s,  v10.4s, v11.4s}, [x4], #64
    ld1     {v12.4s, v13.4s, v14.4s, v15.4s}, [x4]
    DSA_NTT_BLOCK_BODY
    mov     x4, x3
    st1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x4], #64
    st1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x4], #64
    st1     {v8.4s,  v9.4s,  v10.4s, v11.4s}, [x4], #64
    st1     {v12.4s, v13.4s, v14.4s, v15.4s}, [x4]
    add     x3, x3, #256
    add     w11, w11, #1
    cmp     w11, #4
    b.ne    L_dsa_ntt_fused

    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_ntt_with_qinv_arm64(int32_t a[256], int32_t a_qinv[256],
//                                     const int32_t* zetas, const int32_t* zetas_qinv)
//   Fuses NTT(a) with a_qinv[i] = a[i] * qinv (eliminates 1 KiB reload of c_poly in Sign!).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_ntt_with_qinv_arm64)
SYM(fsus_mldsa_ntt_with_qinv_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    mov     x15, x1                     // a_qinv (preserved across DSA_NTT_BLOCK_BODY)
    movz    w13, #0xE001
    movk    w13, #0x007F, lsl #16
    dup     v30.4s, w13                 // q = 8380417
    movz    w14, #0x2001
    movk    w14, #0x0380, lsl #16       // qinv = 58728449 (preserved across DSA_NTT_BLOCK_BODY)

    ldr     q20, [x2, #0]
    ldr     q21, [x3, #0]
    mov     x4,  x0
    add     x5,  x0, #256
    add     x6,  x0, #512
    add     x7,  x0, #768
    mov     w12, #8
    .p2align 4
L_dsa_ntt_qinv_l12:
    ld1     {v0.4s, v1.4s}, [x4]
    ld1     {v2.4s, v3.4s}, [x5]
    ld1     {v4.4s, v5.4s}, [x6]
    ld1     {v6.4s, v7.4s}, [x7]
    DSA_CT_BFLY2 v0, v4, v1, v5, v20, v21, 1, 1
    DSA_CT_BFLY2 v2, v6, v3, v7, v20, v21, 1, 1
    DSA_CT_BFLY2 v0, v2, v1, v3, v20, v21, 2, 2
    DSA_CT_BFLY2 v4, v6, v5, v7, v20, v21, 3, 3
    st1     {v0.4s, v1.4s}, [x4], #32
    st1     {v2.4s, v3.4s}, [x5], #32
    st1     {v4.4s, v5.4s}, [x6], #32
    st1     {v6.4s, v7.4s}, [x7], #32
    subs    w12, w12, #1
    b.ne    L_dsa_ntt_qinv_l12

    mov     x1, x2                      // zetas
    mov     x2, x3                      // zetas_qinv
    mov     x3, x0
    mov     w11, #0
    .p2align 4
L_dsa_ntt_qinv_fused:
    mov     x4, x3
    ld1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x4], #64
    ld1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x4], #64
    ld1     {v8.4s,  v9.4s,  v10.4s, v11.4s}, [x4], #64
    ld1     {v12.4s, v13.4s, v14.4s, v15.4s}, [x4]
    DSA_NTT_BLOCK_BODY
    mov     x4, x3
    st1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x4], #64
    st1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x4], #64
    st1     {v8.4s,  v9.4s,  v10.4s, v11.4s}, [x4], #64
    st1     {v12.4s, v13.4s, v14.4s, v15.4s}, [x4]
    dup     v28.4s, w14
    mul     v0.4s,  v0.4s,  v28.4s
    mul     v1.4s,  v1.4s,  v28.4s
    mul     v2.4s,  v2.4s,  v28.4s
    mul     v3.4s,  v3.4s,  v28.4s
    mul     v4.4s,  v4.4s,  v28.4s
    mul     v5.4s,  v5.4s,  v28.4s
    mul     v6.4s,  v6.4s,  v28.4s
    mul     v7.4s,  v7.4s,  v28.4s
    st1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x15], #64
    st1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x15], #64
    mul     v8.4s,  v8.4s,  v28.4s
    mul     v9.4s,  v9.4s,  v28.4s
    mul     v10.4s, v10.4s, v28.4s
    mul     v11.4s, v11.4s, v28.4s
    mul     v12.4s, v12.4s, v28.4s
    mul     v13.4s, v13.4s, v28.4s
    mul     v14.4s, v14.4s, v28.4s
    mul     v15.4s, v15.4s, v28.4s
    st1     {v8.4s,  v9.4s,  v10.4s, v11.4s}, [x15], #64
    st1     {v12.4s, v13.4s, v14.4s, v15.4s}, [x15], #64
    add     x3, x3, #256
    add     w11, w11, #1
    cmp     w11, #4
    b.ne    L_dsa_ntt_qinv_fused

    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_invntt_arm64(int32_t a[256], const int32_t* inv_zetas, const int32_t* inv_zetas_qinv)
//   inv_zetas[256] holds FIPS 204 InvNTT negated zetas (-zetas[255..1]) in sequential layer order:
//     [0..127]   = len=1  (-zetas[255..128], 32 per 64-coeff block)
//     [128..191] = len=2  (-zetas[127..64],  16 per block)
//     [192..223] = len=4  (-zetas[63..32],   8 per block)
//     [224..239] = len=8  (-zetas[31..16],   4 per block)
//     [240..247] = len=16 (-zetas[15..8],    2 per block)
//     [248..251] = len=32 (-zetas[7..4],     1 per block)
//     [252..253] = len=64 (-zetas[3..2])
//     [254]      = len=128(-zetas[1])
//     [255]      = f = 41978 (256^-1 * R^2 mod 8380417)
// -----------------------------------------------------------------------------
// Shared macro: InvNTT layers len=1..32 in registers v0..v15 for block b=w11.
// Reads x1=inv_zetas, x2=inv_zetas_qinv, v30=q. Clobbers x6, x7, w12, v16..v29, v31. Preserves x0, x3, x8..x10, w11.
.macro DSA_INTT_L1_PAIR2 va, vb, vc, vd
    ld1     {v20.4s, v21.4s}, [x6], #32
    ld1     {v22.4s, v23.4s}, [x7], #32
    uzp1    v16.4s, \va\().4s, \vb\().4s
    uzp2    v17.4s, \va\().4s, \vb\().4s
    uzp1    v18.4s, \vc\().4s, \vd\().4s
    uzp2    v19.4s, \vc\().4s, \vd\().4s
    sub     v24.4s, v16.4s, v17.4s
    add     v16.4s, v16.4s, v17.4s
    sub     v28.4s, v18.4s, v19.4s
    add     v18.4s, v18.4s, v19.4s
    mul     v25.4s, v24.4s, v22.4s
    mul     v29.4s, v28.4s, v23.4s
    sqdmulh v26.4s, v24.4s, v20.4s
    sqdmulh v31.4s, v28.4s, v21.4s
    sqdmulh v25.4s, v25.4s, v30.s[0]
    sqdmulh v29.4s, v29.4s, v30.s[0]
    shsub   v17.4s, v26.4s, v25.4s
    shsub   v19.4s, v31.4s, v29.4s
    zip1    \va\().4s, v16.4s, v17.4s
    zip2    \vb\().4s, v16.4s, v17.4s
    zip1    \vc\().4s, v18.4s, v19.4s
    zip2    \vd\().4s, v18.4s, v19.4s
.endm

.macro DSA_INTT_L2_PAIR2 va, vb, vc, vd, zvec, zqvec
    trn1    v16.2d, \va\().2d, \vb\().2d
    trn2    v17.2d, \va\().2d, \vb\().2d
    trn1    v18.2d, \vc\().2d, \vd\().2d
    trn2    v19.2d, \vc\().2d, \vd\().2d
    zip1    v24.4s, \zvec\().4s, \zvec\().4s
    zip2    v25.4s, \zvec\().4s, \zvec\().4s
    zip1    v26.4s, \zqvec\().4s, \zqvec\().4s
    zip2    v27.4s, \zqvec\().4s, \zqvec\().4s
    sub     v28.4s, v16.4s, v17.4s
    add     v16.4s, v16.4s, v17.4s
    sub     v29.4s, v18.4s, v19.4s
    add     v18.4s, v18.4s, v19.4s
    mul     v17.4s, v28.4s, v26.4s
    mul     v19.4s, v29.4s, v27.4s
    sqdmulh v24.4s, v28.4s, v24.4s
    sqdmulh v25.4s, v29.4s, v25.4s
    sqdmulh v17.4s, v17.4s, v30.s[0]
    sqdmulh v19.4s, v19.4s, v30.s[0]
    shsub   v17.4s, v24.4s, v17.4s
    shsub   v19.4s, v25.4s, v19.4s
    trn1    \va\().2d, v16.2d, v17.2d
    trn2    \vb\().2d, v16.2d, v17.2d
    trn1    \vc\().2d, v18.2d, v19.2d
    trn2    \vd\().2d, v18.2d, v19.2d
.endm

.macro DSA_INTT_BLOCK_BODY
    // Layer len = 1: 32 zetas at [32*b .. 32*b+31] (2-way pipelined!)
    lsl     w12, w11, #5
    add     x6, x1, w12, uxtw #2
    add     x7, x2, w12, uxtw #2
    DSA_INTT_L1_PAIR2 v0,  v1,  v2,  v3
    DSA_INTT_L1_PAIR2 v4,  v5,  v6,  v7
    DSA_INTT_L1_PAIR2 v8,  v9,  v10, v11
    DSA_INTT_L1_PAIR2 v12, v13, v14, v15

    // Layer len = 2: 16 zetas at [128 + 16*b] (2-way pipelined!)
    lsl     w12, w11, #4
    add     w12, w12, #128
    add     x6, x1, w12, uxtw #2
    add     x7, x2, w12, uxtw #2
    ld1     {v20.4s, v21.4s}, [x6], #32
    ld1     {v22.4s, v23.4s}, [x7], #32
    DSA_INTT_L2_PAIR2 v0,  v1,  v2,  v3,  v20, v22
    DSA_INTT_L2_PAIR2 v4,  v5,  v6,  v7,  v21, v23
    ld1     {v20.4s, v21.4s}, [x6]
    ld1     {v22.4s, v23.4s}, [x7]
    DSA_INTT_L2_PAIR2 v8,  v9,  v10, v11, v20, v22
    DSA_INTT_L2_PAIR2 v12, v13, v14, v15, v21, v23

    // Layer len = 4: 8 zetas at [192 + 8*b]
    lsl     w12, w11, #3
    add     w12, w12, #192
    add     x6, x1, w12, uxtw #2
    add     x7, x2, w12, uxtw #2
    ld1     {v20.4s, v21.4s}, [x6]
    ld1     {v22.4s, v23.4s}, [x7]
    DSA_GS_BFLY2 v0,  v1,  v2,  v3,  v20, v22, 0, 1
    DSA_GS_BFLY2 v4,  v5,  v6,  v7,  v20, v22, 2, 3
    DSA_GS_BFLY2 v8,  v9,  v10, v11, v21, v23, 0, 1
    DSA_GS_BFLY2 v12, v13, v14, v15, v21, v23, 2, 3

    // Layer len = 8: 4 zetas at [224 + 4*b]
    lsl     w12, w11, #2
    add     w12, w12, #224
    add     x6, x1, w12, uxtw #2
    add     x7, x2, w12, uxtw #2
    ldr     q20, [x6]
    ldr     q21, [x7]
    DSA_GS_BFLY2 v0, v2,   v1, v3,   v20, v21, 0, 0
    DSA_GS_BFLY2 v4, v6,   v5, v7,   v20, v21, 1, 1
    DSA_GS_BFLY2 v8, v10,  v9, v11,  v20, v21, 2, 2
    DSA_GS_BFLY2 v12, v14, v13, v15, v20, v21, 3, 3

    // Layer len = 16: 2 zetas at [240 + 2*b]
    lsl     w12, w11, #1
    add     w12, w12, #240
    add     x6, x1, w12, uxtw #2
    add     x7, x2, w12, uxtw #2
    ldr     d20, [x6]
    ldr     d21, [x7]
    DSA_GS_BFLY2 v0, v4,   v1, v5,   v20, v21, 0, 0
    DSA_GS_BFLY2 v2, v6,   v3, v7,   v20, v21, 0, 0
    DSA_GS_BFLY2 v8, v12,  v9, v13,  v20, v21, 1, 1
    DSA_GS_BFLY2 v10, v14, v11, v15, v20, v21, 1, 1

    // Layer len = 32: 1 zeta at [248 + b]
    add     w12, w11, #248
    ldr     s20, [x1, w12, uxtw #2]
    ldr     s21, [x2, w12, uxtw #2]
    DSA_GS_BFLY2 v0, v8,  v1, v9,  v20, v21, 0, 0
    DSA_GS_BFLY2 v2, v10, v3, v11, v20, v21, 0, 0
    DSA_GS_BFLY2 v4, v12, v5, v13, v20, v21, 0, 0
    DSA_GS_BFLY2 v6, v14, v7, v15, v20, v21, 0, 0
.endm

    .p2align 4
    .globl SYM(fsus_mldsa_invntt_arm64)
SYM(fsus_mldsa_invntt_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    movz    w9, #0xE001
    movk    w9, #0x007F, lsl #16
    dup     v30.4s, w9

    // Fused layers len=1..32 in v0..v15 per 64-coeff block
    mov     x3, x0
    mov     w11, #0
    .p2align 4
L_dsa_intt_fused:
    mov     x4, x3
    ld1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x4], #64
    ld1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x4], #64
    ld1     {v8.4s,  v9.4s,  v10.4s, v11.4s}, [x4], #64
    ld1     {v12.4s, v13.4s, v14.4s, v15.4s}, [x4]

    DSA_INTT_BLOCK_BODY

    mov     x4, x3
    st1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x4], #64
    st1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x4], #64
    st1     {v8.4s,  v9.4s,  v10.4s, v11.4s}, [x4], #64
    st1     {v12.4s, v13.4s, v14.4s, v15.4s}, [x4]
    add     x3, x3, #256
    add     w11, w11, #1
    cmp     w11, #4
    b.ne    L_dsa_intt_fused

// Shared tail: Fused L7 (len=64) + L8 (len=128 + scale f) in ONE 4-quarter sweep!
L_dsa_intt_l78:
    // v20 = [inv[252]=-z3, inv[253]=-z2, inv[254]=f_z1, inv[255]=f]
    ldr     q20, [x1, #1008]
    ldr     q21, [x2, #1008]
    mov     x3, x0
    add     x4, x0, #256
    add     x5, x0, #512
    add     x6, x0, #768
    mov     w7, #8
    .p2align 4
L_dsa_intt_l78_loop:
    ld1     {v0.4s, v1.4s}, [x3]
    ld1     {v2.4s, v3.4s}, [x4]
    ld1     {v4.4s, v5.4s}, [x5]
    ld1     {v6.4s, v7.4s}, [x6]

    // Layer 7 (len = 64): (v0,v2),(v1,v3) with lane 0; (v4,v6),(v5,v7) with lane 1
    DSA_GS_BFLY2 v0, v2, v1, v3, v20, v21, 0, 0
    DSA_GS_BFLY2 v4, v6, v5, v7, v20, v21, 1, 1

    // Layer 8 (len = 128) + final scale by f (lane 3) & f_z1 (lane 2)
    // First pair: (v0,v4) and (v1,v5)
    sub     v16.4s, v0.4s, v4.4s
    sub     v18.4s, v1.4s, v5.4s
    add     v0.4s,  v0.4s, v4.4s
    add     v1.4s,  v1.4s, v5.4s
    mul     v24.4s, v0.4s,  v21.s[3]
    mul     v28.4s, v1.4s,  v21.s[3]
    mul     v26.4s, v16.4s, v21.s[2]
    mul     v31.4s, v18.4s, v21.s[2]
    sqdmulh v25.4s, v0.4s,  v20.s[3]
    sqdmulh v29.4s, v1.4s,  v20.s[3]
    sqdmulh v17.4s, v16.4s, v20.s[2]
    sqdmulh v19.4s, v18.4s, v20.s[2]
    sqdmulh v24.4s, v24.4s, v30.s[0]
    sqdmulh v28.4s, v28.4s, v30.s[0]
    sqdmulh v26.4s, v26.4s, v30.s[0]
    sqdmulh v31.4s, v31.4s, v30.s[0]
    shsub   v0.4s,  v25.4s, v24.4s
    shsub   v1.4s,  v29.4s, v28.4s
    shsub   v4.4s,  v17.4s, v26.4s
    shsub   v5.4s,  v19.4s, v31.4s

    // Second pair: (v2,v6) and (v3,v7)
    sub     v16.4s, v2.4s, v6.4s
    sub     v18.4s, v3.4s, v7.4s
    add     v2.4s,  v2.4s, v6.4s
    add     v3.4s,  v3.4s, v7.4s
    mul     v24.4s, v2.4s,  v21.s[3]
    mul     v28.4s, v3.4s,  v21.s[3]
    mul     v26.4s, v16.4s, v21.s[2]
    mul     v31.4s, v18.4s, v21.s[2]
    sqdmulh v25.4s, v2.4s,  v20.s[3]
    sqdmulh v29.4s, v3.4s,  v20.s[3]
    sqdmulh v17.4s, v16.4s, v20.s[2]
    sqdmulh v19.4s, v18.4s, v20.s[2]
    sqdmulh v24.4s, v24.4s, v30.s[0]
    sqdmulh v28.4s, v28.4s, v30.s[0]
    sqdmulh v26.4s, v26.4s, v30.s[0]
    sqdmulh v31.4s, v31.4s, v30.s[0]
    shsub   v2.4s,  v25.4s, v24.4s
    shsub   v3.4s,  v29.4s, v28.4s
    shsub   v6.4s,  v17.4s, v26.4s
    shsub   v7.4s,  v19.4s, v31.4s

    st1     {v0.4s, v1.4s}, [x3], #32
    st1     {v2.4s, v3.4s}, [x4], #32
    st1     {v4.4s, v5.4s}, [x5], #32
    st1     {v6.4s, v7.4s}, [x6], #32
    subs    w7, w7, #1
    b.ne    L_dsa_intt_l78_loop

    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_pointwise_c_invntt_arm64(
//     int32_t out[256], const int32_t a[256], const int32_t c[256],
//     const int32_t c_qinv[256], const int32_t* inv_zetas, const int32_t* inv_zetas_qinv)
//   Fuses pointwise_premul(a, c, c_qinv) directly into the 64-coeff register blocks
//   of InvNTT! Eliminates 1 KiB intermediate write+read & 1 call per poly (17x in Sign!).
// -----------------------------------------------------------------------------
.macro DSA_PW4_LOAD d0, d1, d2, d3
    ld1     {\d0\().4s, \d1\().4s, \d2\().4s, \d3\().4s}, [x8], #64
    ld1     {v16.4s, v17.4s, v18.4s, v19.4s}, [x9],  #64
    ld1     {v20.4s, v21.4s, v22.4s, v23.4s}, [x10], #64
    mul     v24.4s, \d0\().4s, v20.4s
    mul     v25.4s, \d1\().4s, v21.4s
    mul     v26.4s, \d2\().4s, v22.4s
    mul     v27.4s, \d3\().4s, v23.4s
    sqdmulh v16.4s, \d0\().4s, v16.4s
    sqdmulh v17.4s, \d1\().4s, v17.4s
    sqdmulh v18.4s, \d2\().4s, v18.4s
    sqdmulh v19.4s, \d3\().4s, v19.4s
    sqdmulh v24.4s, v24.4s, v30.s[0]
    sqdmulh v25.4s, v25.4s, v30.s[0]
    sqdmulh v26.4s, v26.4s, v30.s[0]
    sqdmulh v27.4s, v27.4s, v30.s[0]
    shsub   \d0\().4s, v16.4s, v24.4s
    shsub   \d1\().4s, v17.4s, v25.4s
    shsub   \d2\().4s, v18.4s, v26.4s
    shsub   \d3\().4s, v19.4s, v27.4s
.endm

    .p2align 4
    .globl SYM(fsus_mldsa_pointwise_c_invntt_arm64)
SYM(fsus_mldsa_pointwise_c_invntt_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    mov     x8,  x1                     // a
    mov     x9,  x2                     // c
    mov     x10, x3                     // c_qinv
    mov     x1,  x4                     // inv_zetas
    mov     x2,  x5                     // inv_zetas_qinv

    movz    w12, #0xE001
    movk    w12, #0x007F, lsl #16
    dup     v30.4s, w12

    mov     x3, x0
    mov     w11, #0
    .p2align 4
L_dsa_pw_intt_fused:
    DSA_PW4_LOAD v0,  v1,  v2,  v3
    DSA_PW4_LOAD v4,  v5,  v6,  v7
    DSA_PW4_LOAD v8,  v9,  v10, v11
    DSA_PW4_LOAD v12, v13, v14, v15

    DSA_INTT_BLOCK_BODY

    mov     x4, x3
    st1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x4], #64
    st1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x4], #64
    st1     {v8.4s,  v9.4s,  v10.4s, v11.4s}, [x4], #64
    st1     {v12.4s, v13.4s, v14.4s, v15.4s}, [x4]
    add     x3, x3, #256
    add     w11, w11, #1
    cmp     w11, #4
    b.ne    L_dsa_pw_intt_fused
    b       L_dsa_intt_l78

// -----------------------------------------------------------------------------
// Shared L7+L8 butterfly core macro (operates on v0..v7 from [x3..x6] using v20, v21, v30)
// -----------------------------------------------------------------------------
.macro DSA_INTT_L78_CORE
    ld1     {v0.4s, v1.4s}, [x3]
    ld1     {v2.4s, v3.4s}, [x4]
    ld1     {v4.4s, v5.4s}, [x5]
    ld1     {v6.4s, v7.4s}, [x6]

    DSA_GS_BFLY2 v0, v2, v1, v3, v20, v21, 0, 0
    DSA_GS_BFLY2 v4, v6, v5, v7, v20, v21, 1, 1

    sub     v16.4s, v0.4s, v4.4s
    sub     v18.4s, v1.4s, v5.4s
    add     v0.4s,  v0.4s, v4.4s
    add     v1.4s,  v1.4s, v5.4s
    mul     v24.4s, v0.4s,  v21.s[3]
    mul     v28.4s, v1.4s,  v21.s[3]
    mul     v26.4s, v16.4s, v21.s[2]
    mul     v31.4s, v18.4s, v21.s[2]
    sqdmulh v25.4s, v0.4s,  v20.s[3]
    sqdmulh v29.4s, v1.4s,  v20.s[3]
    sqdmulh v17.4s, v16.4s, v20.s[2]
    sqdmulh v19.4s, v18.4s, v20.s[2]
    sqdmulh v24.4s, v24.4s, v30.s[0]
    sqdmulh v28.4s, v28.4s, v30.s[0]
    sqdmulh v26.4s, v26.4s, v30.s[0]
    sqdmulh v31.4s, v31.4s, v30.s[0]
    shsub   v0.4s,  v25.4s, v24.4s
    shsub   v1.4s,  v29.4s, v28.4s
    shsub   v4.4s,  v17.4s, v26.4s
    shsub   v5.4s,  v19.4s, v31.4s

    sub     v16.4s, v2.4s, v6.4s
    sub     v18.4s, v3.4s, v7.4s
    add     v2.4s,  v2.4s, v6.4s
    add     v3.4s,  v3.4s, v7.4s
    mul     v24.4s, v2.4s,  v21.s[3]
    mul     v28.4s, v3.4s,  v21.s[3]
    mul     v26.4s, v16.4s, v21.s[2]
    mul     v31.4s, v18.4s, v21.s[2]
    sqdmulh v25.4s, v2.4s,  v20.s[3]
    sqdmulh v29.4s, v3.4s,  v20.s[3]
    sqdmulh v17.4s, v16.4s, v20.s[2]
    sqdmulh v19.4s, v18.4s, v20.s[2]
    sqdmulh v24.4s, v24.4s, v30.s[0]
    sqdmulh v28.4s, v28.4s, v30.s[0]
    sqdmulh v26.4s, v26.4s, v30.s[0]
    sqdmulh v31.4s, v31.4s, v30.s[0]
    shsub   v2.4s,  v25.4s, v24.4s
    shsub   v3.4s,  v29.4s, v28.4s
    shsub   v6.4s,  v17.4s, v26.4s
    shsub   v7.4s,  v19.4s, v31.4s
.endm

.macro DSA_CHKNORM_ACC8 vbound, vacc0, vacc1
    abs     v16.4s, v0.4s
    abs     v17.4s, v1.4s
    abs     v18.4s, v2.4s
    abs     v19.4s, v3.4s
    cmge    v16.4s, v16.4s, \vbound\().4s
    cmge    v17.4s, v17.4s, \vbound\().4s
    cmge    v18.4s, v18.4s, \vbound\().4s
    cmge    v19.4s, v19.4s, \vbound\().4s
    orr     \vacc0\().16b, \vacc0\().16b, v16.16b
    orr     \vacc1\().16b, \vacc1\().16b, v17.16b
    orr     \vacc0\().16b, \vacc0\().16b, v18.16b
    orr     \vacc1\().16b, \vacc1\().16b, v19.16b
    abs     v16.4s, v4.4s
    abs     v17.4s, v5.4s
    abs     v18.4s, v6.4s
    abs     v19.4s, v7.4s
    cmge    v16.4s, v16.4s, \vbound\().4s
    cmge    v17.4s, v17.4s, \vbound\().4s
    cmge    v18.4s, v18.4s, \vbound\().4s
    cmge    v19.4s, v19.4s, \vbound\().4s
    orr     \vacc0\().16b, \vacc0\().16b, v16.16b
    orr     \vacc1\().16b, \vacc1\().16b, v17.16b
    orr     \vacc0\().16b, \vacc0\().16b, v18.16b
    orr     \vacc1\().16b, \vacc1\().16b, v19.16b
.endm

// -----------------------------------------------------------------------------
// int fsus_mldsa_pointwise_c_invntt_chknorm_arm64(
//     int32_t out[256], const int32_t a[256], const int32_t c[256],
//     const int32_t c_qinv[256], const int32_t* inv_zetas,
//     const int32_t* inv_zetas_qinv, int32_t bound)
//   Fused pointwise + InvNTT + CT chknorm (zero extra pass, zero redundant reduce32!).
//   Returns non-zero iff any |out[i]| >= bound.
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_pointwise_c_invntt_chknorm_arm64)
SYM(fsus_mldsa_pointwise_c_invntt_chknorm_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    mov     x8,  x1
    mov     x9,  x2
    mov     x10, x3
    mov     x1,  x4
    mov     x2,  x5
    mov     w13, w6                     // bound

    movz    w12, #0xE001
    movk    w12, #0x007F, lsl #16
    dup     v30.4s, w12

    mov     x3, x0
    mov     w11, #0
    .p2align 4
L_dsa_pw_chk_fused:
    DSA_PW4_LOAD v0,  v1,  v2,  v3
    DSA_PW4_LOAD v4,  v5,  v6,  v7
    DSA_PW4_LOAD v8,  v9,  v10, v11
    DSA_PW4_LOAD v12, v13, v14, v15
    DSA_INTT_BLOCK_BODY
    mov     x4, x3
    st1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x4], #64
    st1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x4], #64
    st1     {v8.4s,  v9.4s,  v10.4s, v11.4s}, [x4], #64
    st1     {v12.4s, v13.4s, v14.4s, v15.4s}, [x4]
    add     x3, x3, #256
    add     w11, w11, #1
    cmp     w11, #4
    b.ne    L_dsa_pw_chk_fused

    ldr     q20, [x1, #1008]
    ldr     q21, [x2, #1008]
    dup     v8.4s, w13                  // vbound
    movi    v9.16b,  #0                 // vacc0
    movi    v10.16b, #0                 // vacc1
    mov     x3, x0
    add     x4, x0, #256
    add     x5, x0, #512
    add     x6, x0, #768
    mov     w7, #8
    .p2align 4
L_dsa_pw_chk_l78:
    DSA_INTT_L78_CORE
    st1     {v0.4s, v1.4s}, [x3], #32
    st1     {v2.4s, v3.4s}, [x4], #32
    st1     {v4.4s, v5.4s}, [x5], #32
    st1     {v6.4s, v7.4s}, [x6], #32
    DSA_CHKNORM_ACC8 v8, v9, v10
    subs    w7, w7, #1
    b.ne    L_dsa_pw_chk_l78

    orr     v9.16b, v9.16b, v10.16b
    umaxv   s9, v9.4s
    fmov    w0, s9
    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
    ret

// -----------------------------------------------------------------------------
// int fsus_mldsa_pointwise_c_invntt_add_chknorm_arm64(
//     int32_t out[256], const int32_t a[256], const int32_t c[256],
//     const int32_t c_qinv[256], const int32_t add_src[256], int32_t bound,
//     const int32_t* inv_zetas, const int32_t* inv_zetas_qinv)
//   Computes out = add_src + InvNTT(a * c) with fused CT chknorm!
//   Caller guarantees out != add_src (e.g. out = y_hat[j], add_src = y[j]).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_pointwise_c_invntt_add_chknorm_arm64)
SYM(fsus_mldsa_pointwise_c_invntt_add_chknorm_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    mov     x8,  x1                     // a
    mov     x9,  x2                     // c
    mov     x10, x3                     // c_qinv
    mov     x15, x4                     // add_src (preserved across DSA_INTT_BLOCK_BODY!)
    mov     w13, w5                     // bound (preserved across DSA_INTT_BLOCK_BODY!)
    mov     x1,  x6                     // inv_zetas
    mov     x2,  x7                     // inv_zetas_qinv

    movz    w14, #0xE001
    movk    w14, #0x007F, lsl #16
    dup     v30.4s, w14

    mov     x3, x0
    mov     w11, #0
    .p2align 4
L_dsa_pw_add_fused:
    DSA_PW4_LOAD v0,  v1,  v2,  v3
    DSA_PW4_LOAD v4,  v5,  v6,  v7
    DSA_PW4_LOAD v8,  v9,  v10, v11
    DSA_PW4_LOAD v12, v13, v14, v15
    DSA_INTT_BLOCK_BODY
    mov     x4, x3
    st1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x4], #64
    st1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x4], #64
    st1     {v8.4s,  v9.4s,  v10.4s, v11.4s}, [x4], #64
    st1     {v12.4s, v13.4s, v14.4s, v15.4s}, [x4]
    add     x3, x3, #256
    add     w11, w11, #1
    cmp     w11, #4
    b.ne    L_dsa_pw_add_fused

    ldr     q20, [x1, #1008]
    ldr     q21, [x2, #1008]
    dup     v8.4s, w13                  // vbound
    movi    v9.16b,  #0                 // vacc0
    movi    v10.16b, #0                 // vacc1
    mov     x3,  x0
    add     x4,  x0,  #256
    add     x5,  x0,  #512
    add     x6,  x0,  #768
    mov     x14, x15
    add     x15, x14, #256
    add     x16, x14, #512
    add     x17, x14, #768
    mov     w7,  #8
    .p2align 4
L_dsa_pw_add_l78:
    DSA_INTT_L78_CORE
    ld1     {v16.4s, v17.4s}, [x14], #32
    ld1     {v18.4s, v19.4s}, [x15], #32
    ld1     {v24.4s, v25.4s}, [x16], #32
    ld1     {v26.4s, v27.4s}, [x17], #32
    add     v0.4s, v0.4s, v16.4s
    add     v1.4s, v1.4s, v17.4s
    add     v2.4s, v2.4s, v18.4s
    add     v3.4s, v3.4s, v19.4s
    add     v4.4s, v4.4s, v24.4s
    add     v5.4s, v5.4s, v25.4s
    add     v6.4s, v6.4s, v26.4s
    add     v7.4s, v7.4s, v27.4s
    st1     {v0.4s, v1.4s}, [x3], #32
    st1     {v2.4s, v3.4s}, [x4], #32
    st1     {v4.4s, v5.4s}, [x5], #32
    st1     {v6.4s, v7.4s}, [x6], #32
    DSA_CHKNORM_ACC8 v8, v9, v10
    subs    w7, w7, #1
    b.ne    L_dsa_pw_add_l78

    orr     v9.16b, v9.16b, v10.16b
    umaxv   s9, v9.4s
    fmov    w0, s9
    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
    ret

// -----------------------------------------------------------------------------
// int fsus_mldsa_pointwise_c_invntt_sub_chknorm_arm64(
//     int32_t out_sub_lhs[256], int32_t scratch[256], const int32_t a[256],
//     const int32_t c[256], const int32_t c_qinv[256], int32_t bound,
//     const int32_t* inv_zetas, const int32_t* inv_zetas_qinv)
//   Computes out_sub_lhs = out_sub_lhs - InvNTT(a * c) in-place with fused CT chknorm!
//   Uses scratch[256] for L1..L6 so out_sub_lhs is untouched until L7+L8 subtracts & stores!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_pointwise_c_invntt_sub_chknorm_arm64)
SYM(fsus_mldsa_pointwise_c_invntt_sub_chknorm_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    mov     x15, x0                     // out_sub_lhs (preserved across DSA_INTT_BLOCK_BODY!)
    mov     x0,  x1                     // scratch
    mov     x8,  x2                     // a
    mov     x9,  x3                     // c
    mov     x10, x4                     // c_qinv
    mov     w13, w5                     // bound (preserved across DSA_INTT_BLOCK_BODY!)
    mov     x1,  x6                     // inv_zetas
    mov     x2,  x7                     // inv_zetas_qinv

    movz    w14, #0xE001
    movk    w14, #0x007F, lsl #16
    dup     v30.4s, w14

    mov     x3, x0
    mov     w11, #0
    .p2align 4
L_dsa_pw_sub_fused:
    DSA_PW4_LOAD v0,  v1,  v2,  v3
    DSA_PW4_LOAD v4,  v5,  v6,  v7
    DSA_PW4_LOAD v8,  v9,  v10, v11
    DSA_PW4_LOAD v12, v13, v14, v15
    DSA_INTT_BLOCK_BODY
    mov     x4, x3
    st1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x4], #64
    st1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x4], #64
    st1     {v8.4s,  v9.4s,  v10.4s, v11.4s}, [x4], #64
    st1     {v12.4s, v13.4s, v14.4s, v15.4s}, [x4]
    add     x3, x3, #256
    add     w11, w11, #1
    cmp     w11, #4
    b.ne    L_dsa_pw_sub_fused

    ldr     q20, [x1, #1008]
    ldr     q21, [x2, #1008]
    dup     v8.4s, w13                  // vbound
    movi    v9.16b,  #0                 // vacc0
    movi    v10.16b, #0                 // vacc1
    mov     x3,  x0                     // scratch quarters
    add     x4,  x0,  #256
    add     x5,  x0,  #512
    add     x6,  x0,  #768
    mov     x14, x15                    // out_sub_lhs quarters (read + write back!)
    add     x15, x14, #256
    add     x16, x14, #512
    add     x17, x14, #768
    mov     w7,  #8
    .p2align 4
L_dsa_pw_sub_l78:
    DSA_INTT_L78_CORE
    add     x3, x3, #32
    add     x4, x4, #32
    add     x5, x5, #32
    add     x6, x6, #32
    ld1     {v16.4s, v17.4s}, [x14]
    ld1     {v18.4s, v19.4s}, [x15]
    ld1     {v24.4s, v25.4s}, [x16]
    ld1     {v26.4s, v27.4s}, [x17]
    sub     v0.4s, v16.4s, v0.4s
    sub     v1.4s, v17.4s, v1.4s
    sub     v2.4s, v18.4s, v2.4s
    sub     v3.4s, v19.4s, v3.4s
    sub     v4.4s, v24.4s, v4.4s
    sub     v5.4s, v25.4s, v5.4s
    sub     v6.4s, v26.4s, v6.4s
    sub     v7.4s, v27.4s, v7.4s
    st1     {v0.4s, v1.4s}, [x14], #32
    st1     {v2.4s, v3.4s}, [x15], #32
    st1     {v4.4s, v5.4s}, [x16], #32
    st1     {v6.4s, v7.4s}, [x17], #32
    DSA_CHKNORM_ACC8 v8, v9, v10
    subs    w7, w7, #1
    b.ne    L_dsa_pw_sub_l78

    orr     v9.16b, v9.16b, v10.16b
    umaxv   s9, v9.4s
    fmov    w0, s9
    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_invntt_decompose_pack_w1_arm64(
//     int32_t w[256], int32_t w0[256], uint8_t out_w1_128[128],
//     const int32_t* inv_zetas, const int32_t* inv_zetas_qinv)
//   Fuses InvNTT L7+L8 directly into freeze + FIPS 204 Decompose + 4-bit w1 packing!
//   Eliminates 6 KiB w1[6][256] stack array + 288 st1 stores/attempt + x19/x20 spills!
//   Zero x18 accesses; preserves d8..d15.
// -----------------------------------------------------------------------------
.macro DSA_DECOMPOSE_PAIR va, vb, pw0, ppack
    sshr    v16.4s, \va\().4s, #31
    sshr    v17.4s, \vb\().4s, #31
    and     v16.16b, v16.16b, v30.16b
    and     v17.16b, v17.16b, v30.16b
    add     v16.4s, \va\().4s, v16.4s
    add     v17.4s, \vb\().4s, v17.4s
    add     v18.4s, v16.4s, v8.4s
    add     v19.4s, v17.4s, v8.4s
    sshr    v18.4s, v18.4s, #7
    sshr    v19.4s, v19.4s, #7
    mov     v24.16b, v10.16b
    mov     v25.16b, v10.16b
    mla     v24.4s, v18.4s, v9.4s
    mla     v25.4s, v19.4s, v9.4s
    sshr    v24.4s, v24.4s, #22
    sshr    v25.4s, v25.4s, #22
    and     v24.16b, v24.16b, v11.16b
    and     v25.16b, v25.16b, v11.16b
    mls     v16.4s, v24.4s, v12.4s
    mls     v17.4s, v25.4s, v12.4s
    sub     v18.4s, v13.4s, v16.4s
    sub     v19.4s, v13.4s, v17.4s
    sshr    v18.4s, v18.4s, #31
    sshr    v19.4s, v19.4s, #31
    and     v18.16b, v18.16b, v30.16b
    and     v19.16b, v19.16b, v30.16b
    sub     v16.4s, v16.4s, v18.4s
    sub     v17.4s, v17.4s, v19.4s
    st1     {v16.4s, v17.4s}, [\pw0], #32
    uzp1    v26.4s, v24.4s, v25.4s
    uzp2    v27.4s, v24.4s, v25.4s
    shl     v27.4s, v27.4s, #4
    orr     v26.16b, v26.16b, v27.16b
    tbl     v26.8b, {v26.16b}, v14.8b
    str     s26, [\ppack], #4
.endm

    .p2align 4
    .globl SYM(fsus_mldsa_invntt_decompose_pack_w1_arm64)
SYM(fsus_mldsa_invntt_decompose_pack_w1_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    mov     x15, x1                     // w0 (preserved across DSA_INTT_BLOCK_BODY!)
    mov     x8,  x2                     // out_w1_128 (preserved across DSA_INTT_BLOCK_BODY!)
    mov     x1,  x3                     // inv_zetas
    mov     x2,  x4                     // inv_zetas_qinv

    movz    w10, #0xE001
    movk    w10, #0x007F, lsl #16
    dup     v30.4s, w10

    mov     x3, x0
    mov     w11, #0
    .p2align 4
L_dsa_intt_dec_fused:
    mov     x4, x3
    ld1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x4], #64
    ld1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x4], #64
    ld1     {v8.4s,  v9.4s,  v10.4s, v11.4s}, [x4], #64
    ld1     {v12.4s, v13.4s, v14.4s, v15.4s}, [x4]
    DSA_INTT_BLOCK_BODY
    mov     x4, x3
    st1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x4], #64
    st1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x4], #64
    st1     {v8.4s,  v9.4s,  v10.4s, v11.4s}, [x4], #64
    st1     {v12.4s, v13.4s, v14.4s, v15.4s}, [x4]
    add     x3, x3, #256
    add     w11, w11, #1
    cmp     w11, #4
    b.ne    L_dsa_intt_dec_fused

    // Load L7+L8 zetas + Decompose constants into unused v8..v14
    ldr     q20, [x1, #1008]
    ldr     q21, [x2, #1008]
    mov     w9,  #127
    dup     v8.4s,  w9
    mov     w9,  #1025
    dup     v9.4s,  w9
    movz    w9,  #0x0020, lsl #16       // 1 << 21
    dup     v10.4s, w9
    mov     w9,  #15
    dup     v11.4s, w9
    movz    w9,  #0xFE00
    movk    w9,  #0x0007, lsl #16       // 2 * gamma2 = 523776
    dup     v12.4s, w9
    movz    w9,  #0xF000
    movk    w9,  #0x003F, lsl #16       // (q - 1) / 2 = 4190208
    dup     v13.4s, w9
    movz    w9,  #0x0400
    movk    w9,  #0x0C08, lsl #16       // {0, 4, 8, 12}
    fmov    s14, w9

    mov     x3,  x0                     // w quarters
    add     x4,  x0,  #256
    add     x5,  x0,  #512
    add     x6,  x0,  #768
    add     x9,  x8,  #32               // out_w1_128 quarters (x8, x9, x10, x11)
    add     x10, x8,  #64
    add     x11, x8,  #96
    mov     x12, x15                    // w0 quarters (x12, x13, x14, x15)
    add     x13, x12, #256
    add     x14, x12, #512
    add     x15, x12, #768
    mov     w7,  #8
    .p2align 4
L_dsa_intt_dec_l78:
    DSA_INTT_L78_CORE
    add     x3, x3, #32
    add     x4, x4, #32
    add     x5, x5, #32
    add     x6, x6, #32
    DSA_DECOMPOSE_PAIR v0, v1, x12, x8
    DSA_DECOMPOSE_PAIR v2, v3, x13, x9
    DSA_DECOMPOSE_PAIR v4, v5, x14, x10
    DSA_DECOMPOSE_PAIR v6, v7, x15, x11
    subs    w7, w7, #1
    b.ne    L_dsa_intt_dec_l78

    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_invntt_use_hint_pack_w1_arm64(
//     int32_t w[256], const uint8_t hints[256], uint8_t out_w1_128[128],
//     const int32_t* inv_zetas, const int32_t* inv_zetas_qinv)
//   Fuses Verify InvNTT L7+L8 directly into freeze + Decompose + UseHint + 4-bit pack_w1!
//   Eliminates 12 KiB L1d traffic (6 x 1 KiB store+reload) + 6 calls per Verify!
// -----------------------------------------------------------------------------
.macro DSA_USE_HINT_PAIR va, vb, phint, ppack
    sshr    v16.4s, \va\().4s, #31
    sshr    v17.4s, \vb\().4s, #31
    and     v16.16b, v16.16b, v30.16b
    and     v17.16b, v17.16b, v30.16b
    add     v16.4s, \va\().4s, v16.4s
    add     v17.4s, \vb\().4s, v17.4s
    add     v18.4s, v16.4s, v8.4s
    add     v19.4s, v17.4s, v8.4s
    sshr    v18.4s, v18.4s, #7
    sshr    v19.4s, v19.4s, #7
    mov     v24.16b, v10.16b
    mov     v25.16b, v10.16b
    mla     v24.4s, v18.4s, v9.4s
    mla     v25.4s, v19.4s, v9.4s
    sshr    v24.4s, v24.4s, #22
    sshr    v25.4s, v25.4s, #22
    and     v24.16b, v24.16b, v11.16b
    and     v25.16b, v25.16b, v11.16b
    mls     v16.4s, v24.4s, v12.4s
    mls     v17.4s, v25.4s, v12.4s
    sub     v18.4s, v13.4s, v16.4s
    sub     v19.4s, v13.4s, v17.4s
    sshr    v18.4s, v18.4s, #31
    sshr    v19.4s, v19.4s, #31
    and     v18.16b, v18.16b, v30.16b
    and     v19.16b, v19.16b, v30.16b
    sub     v16.4s, v16.4s, v18.4s      // lo0
    sub     v17.4s, v17.4s, v19.4s      // lo1
    // UseHint: delta = (lo > 0 ? +1 : -1) = cmle(lo, #0) | 1; res = (h + (delta & hint_mask)) & 15
    ldr     d26, [\phint], #8
    cmtst   v26.8b, v26.8b, v26.8b
    sxtl    v26.8h, v26.8b
    sxtl    v28.4s, v26.4h              // hint_mask0
    sxtl2   v29.4s, v26.8h              // hint_mask1
    cmle    v16.4s, v16.4s, #0
    cmle    v17.4s, v17.4s, #0
    orr     v16.16b, v16.16b, v15.16b   // +1 if lo0 > 0 else -1
    orr     v17.16b, v17.16b, v15.16b   // +1 if lo1 > 0 else -1
    and     v16.16b, v16.16b, v28.16b
    and     v17.16b, v17.16b, v29.16b
    add     v24.4s, v24.4s, v16.4s
    add     v25.4s, v25.4s, v17.4s
    and     v24.16b, v24.16b, v11.16b
    and     v25.16b, v25.16b, v11.16b
    uzp1    v26.4s, v24.4s, v25.4s
    uzp2    v27.4s, v24.4s, v25.4s
    shl     v27.4s, v27.4s, #4
    orr     v26.16b, v26.16b, v27.16b
    tbl     v26.8b, {v26.16b}, v14.8b
    str     s26, [\ppack], #4
.endm

    .p2align 4
    .globl SYM(fsus_mldsa_invntt_use_hint_pack_w1_arm64)
SYM(fsus_mldsa_invntt_use_hint_pack_w1_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    mov     x15, x1                     // hints (preserved across DSA_INTT_BLOCK_BODY!)
    mov     x8,  x2                     // out_w1_128 (preserved across DSA_INTT_BLOCK_BODY!)
    mov     x1,  x3                     // inv_zetas
    mov     x2,  x4                     // inv_zetas_qinv

    movz    w10, #0xE001
    movk    w10, #0x007F, lsl #16
    dup     v30.4s, w10

    mov     x3, x0
    mov     w11, #0
    .p2align 4
L_dsa_intt_uh_fused:
    mov     x4, x3
    ld1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x4], #64
    ld1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x4], #64
    ld1     {v8.4s,  v9.4s,  v10.4s, v11.4s}, [x4], #64
    ld1     {v12.4s, v13.4s, v14.4s, v15.4s}, [x4]
    DSA_INTT_BLOCK_BODY
    mov     x4, x3
    st1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x4], #64
    st1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x4], #64
    st1     {v8.4s,  v9.4s,  v10.4s, v11.4s}, [x4], #64
    st1     {v12.4s, v13.4s, v14.4s, v15.4s}, [x4]
    add     x3, x3, #256
    add     w11, w11, #1
    cmp     w11, #4
    b.ne    L_dsa_intt_uh_fused

    ldr     q20, [x1, #1008]
    ldr     q21, [x2, #1008]
    mov     w9,  #127
    dup     v8.4s,  w9
    mov     w9,  #1025
    dup     v9.4s,  w9
    movz    w9,  #0x0020, lsl #16       // 1 << 21
    dup     v10.4s, w9
    mov     w9,  #15
    dup     v11.4s, w9
    movz    w9,  #0xFE00
    movk    w9,  #0x0007, lsl #16       // 2 * gamma2 = 523776
    dup     v12.4s, w9
    movz    w9,  #0xF000
    movk    w9,  #0x003F, lsl #16       // (q - 1) / 2 = 4190208
    dup     v13.4s, w9
    movz    w9,  #0x0400
    movk    w9,  #0x0C08, lsl #16       // {0, 4, 8, 12}
    fmov    s14, w9
    mov     w9,  #1
    dup     v15.4s, w9                  // 1 for delta = cmle(lo, 0) | 1

    mov     x3,  x0                     // w quarters
    add     x4,  x0,  #256
    add     x5,  x0,  #512
    add     x6,  x0,  #768
    add     x9,  x8,  #32               // out_w1_128 quarters (x8, x9, x10, x11)
    add     x10, x8,  #64
    add     x11, x8,  #96
    mov     x12, x15                    // hints quarters (x12, x13, x14, x15)
    add     x13, x12, #64
    add     x14, x12, #128
    add     x15, x12, #192
    mov     w7,  #8
    .p2align 4
L_dsa_intt_uh_l78:
    DSA_INTT_L78_CORE
    add     x3, x3, #32
    add     x4, x4, #32
    add     x5, x5, #32
    add     x6, x6, #32
    DSA_USE_HINT_PAIR v0, v1, x12, x8
    DSA_USE_HINT_PAIR v2, v3, x13, x9
    DSA_USE_HINT_PAIR v4, v5, x14, x10
    DSA_USE_HINT_PAIR v6, v7, x15, x11
    subs    w7, w7, #1
    b.ne    L_dsa_intt_uh_l78

    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_pointwise_acc_arm64(int32_t r[256], const int32_t a[256], const int32_t b[256], int accumulate)
//   Computes r[i] = (accumulate ? r[i] : 0) + mont_mul(a[i], b[i]), 16 coeffs/iter!
//   Zero callee-saved spills!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_pointwise_acc_arm64)
SYM(fsus_mldsa_pointwise_acc_arm64):
    movz    w9, #0xE001
    movk    w9, #0x007F, lsl #16
    dup     v30.4s, w9                  // q = 8380417
    movz    w10, #0x2001
    movk    w10, #0x0380, lsl #16       // qinv = 58728449 = 0x03802001
    dup     v31.4s, w10
    mov     w11, #16                    // 16 * 16 = 256 coeffs

    .p2align 4
L_dsa_pw_loop:
    ld1     {v0.4s, v1.4s, v2.4s, v3.4s}, [x1], #64
    ld1     {v4.4s, v5.4s, v6.4s, v7.4s}, [x2], #64

    mul     v16.4s, v4.4s, v31.4s
    mul     v17.4s, v5.4s, v31.4s
    mul     v18.4s, v6.4s, v31.4s
    mul     v19.4s, v7.4s, v31.4s

    DSA_MONT_VEC v0, v0, v4, v16
    DSA_MONT_VEC v1, v1, v5, v17
    DSA_MONT_VEC v2, v2, v6, v18
    DSA_MONT_VEC v3, v3, v7, v19

    cbz     w3, L_dsa_pw_store
    ld1     {v20.4s, v21.4s, v22.4s, v23.4s}, [x0]
    add     v0.4s, v0.4s, v20.4s
    add     v1.4s, v1.4s, v21.4s
    add     v2.4s, v2.4s, v22.4s
    add     v3.4s, v3.4s, v23.4s
L_dsa_pw_store:
    st1     {v0.4s, v1.4s, v2.4s, v3.4s}, [x0], #64
    subs    w11, w11, #1
    b.ne    L_dsa_pw_loop
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_pointwise_premul_arm64(int32_t r[256], const int32_t a[256],
//                                        const int32_t c[256], const int32_t c_qinv[256])
//   Computes r[i] = mont_mul(a[i], c[i]) using pre-twisted c_qinv[i] = c[i] * qinv!
//   Eliminates 64 NEON mul(..., qinv) + branch per polynomial across all c*s1, c*s2, c*t0!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_pointwise_premul_arm64)
SYM(fsus_mldsa_pointwise_premul_arm64):
    movz    w9, #0xE001
    movk    w9, #0x007F, lsl #16
    dup     v30.4s, w9                  // q = 8380417
    mov     w11, #16                    // 16 * 16 = 256 coeffs

    .p2align 4
L_dsa_pw_pre_loop:
    ld1     {v0.4s,  v1.4s,  v2.4s,  v3.4s},  [x1], #64
    ld1     {v4.4s,  v5.4s,  v6.4s,  v7.4s},  [x2], #64
    ld1     {v16.4s, v17.4s, v18.4s, v19.4s}, [x3], #64

    mul     v20.4s, v0.4s, v16.4s
    mul     v21.4s, v1.4s, v17.4s
    mul     v22.4s, v2.4s, v18.4s
    mul     v23.4s, v3.4s, v19.4s
    sqdmulh v24.4s, v0.4s, v4.4s
    sqdmulh v25.4s, v1.4s, v5.4s
    sqdmulh v26.4s, v2.4s, v6.4s
    sqdmulh v27.4s, v3.4s, v7.4s
    sqdmulh v20.4s, v20.4s, v30.s[0]
    sqdmulh v21.4s, v21.4s, v30.s[0]
    sqdmulh v22.4s, v22.4s, v30.s[0]
    sqdmulh v23.4s, v23.4s, v30.s[0]
    shsub   v0.4s,  v24.4s, v20.4s
    shsub   v1.4s,  v25.4s, v21.4s
    shsub   v2.4s,  v26.4s, v22.4s
    shsub   v3.4s,  v27.4s, v23.4s

    st1     {v0.4s, v1.4s, v2.4s, v3.4s}, [x0], #64
    subs    w11, w11, #1
    b.ne    L_dsa_pw_pre_loop
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_polyvec_dot5_arm64(int32_t r[256], const int32_t a[5][256], const int32_t b[5][256])
//   Fused 5-way lazy 64-bit dot product: r[i] = mont_reduce(sum_{j=0..4} (int64)a[j][i] * b[j][i]).
//   Only 1 Montgomery reduction per coeff (5x reduction vs pointwise_acc!), 0 intermediate r load/stores,
//   output strictly in (-q, q) -> eliminates post-dot dsa_poly_reduce()! Zero callee-saved spills!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_polyvec_dot5_arm64)
SYM(fsus_mldsa_polyvec_dot5_arm64):
    movz    w9, #0xE001
    movk    w9, #0x007F, lsl #16
    dup     v30.4s, w9                  // q = 8380417
    movz    w10, #0x2001
    movk    w10, #0x0380, lsl #16       // qinv = 58728449
    dup     v31.4s, w10

    add     x3,  x1, #1024              // a[1]
    add     x4,  x1, #2048              // a[2]
    add     x5,  x1, #3072              // a[3]
    add     x6,  x1, #4096              // a[4]
    add     x7,  x2, #1024              // b[1]
    add     x8,  x2, #2048              // b[2]
    add     x9,  x2, #3072              // b[3]
    add     x10, x2, #4096              // b[4]
    mov     w11, #32                    // 32 * 8 = 256 coeffs

    .p2align 4
L_dsa_dot5_loop:
    ld1     {v4.4s, v5.4s}, [x1], #32
    ld1     {v6.4s, v7.4s}, [x2], #32
    smull   v0.2d,  v4.2s, v6.2s
    smull2  v1.2d,  v4.4s, v6.4s
    smull   v2.2d,  v5.2s, v7.2s
    smull2  v3.2d,  v5.4s, v7.4s

    ld1     {v4.4s, v5.4s}, [x3], #32
    ld1     {v6.4s, v7.4s}, [x7], #32
    smlal   v0.2d,  v4.2s, v6.2s
    smlal2  v1.2d,  v4.4s, v6.4s
    smlal   v2.2d,  v5.2s, v7.2s
    smlal2  v3.2d,  v5.4s, v7.4s

    ld1     {v4.4s, v5.4s}, [x4], #32
    ld1     {v6.4s, v7.4s}, [x8], #32
    smlal   v0.2d,  v4.2s, v6.2s
    smlal2  v1.2d,  v4.4s, v6.4s
    smlal   v2.2d,  v5.2s, v7.2s
    smlal2  v3.2d,  v5.4s, v7.4s

    ld1     {v4.4s, v5.4s}, [x5], #32
    ld1     {v6.4s, v7.4s}, [x9], #32
    smlal   v0.2d,  v4.2s, v6.2s
    smlal2  v1.2d,  v4.4s, v6.4s
    smlal   v2.2d,  v5.2s, v7.2s
    smlal2  v3.2d,  v5.4s, v7.4s

    ld1     {v4.4s, v5.4s}, [x6], #32
    ld1     {v6.4s, v7.4s}, [x10], #32
    smlal   v0.2d,  v4.2s, v6.2s
    smlal2  v1.2d,  v4.4s, v6.4s
    smlal   v2.2d,  v5.2s, v7.2s
    smlal2  v3.2d,  v5.4s, v7.4s

    // Exact 64-bit signed Montgomery reduction across all 8 lanes
    uzp1    v16.4s, v0.4s, v1.4s
    uzp1    v17.4s, v2.4s, v3.4s
    mul     v16.4s, v16.4s, v31.4s
    mul     v17.4s, v17.4s, v31.4s
    smlsl   v0.2d,  v16.2s, v30.2s
    smlsl2  v1.2d,  v16.4s, v30.4s
    smlsl   v2.2d,  v17.2s, v30.2s
    smlsl2  v3.2d,  v17.4s, v30.4s
    uzp2    v0.4s,  v0.4s, v1.4s
    uzp2    v1.4s,  v2.4s, v3.4s
    st1     {v0.4s, v1.4s}, [x0], #32

    subs    w11, w11, #1
    b.ne    L_dsa_dot5_loop
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_polyvec_dot5_sub_arm64(
//     int32_t r[256], const int32_t a[5][256], const int32_t b[5][256],
//     const int32_t c[256], const int32_t t1[256])
//   Fused 6-term verify row: r[i] = mont_reduce(sum_{j=0..4} a[j][i]*b[j][i] - c[i]*t1[i]).
//   Zero callee-saved spills; output strictly in (-q, q)!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_polyvec_dot5_sub_arm64)
SYM(fsus_mldsa_polyvec_dot5_sub_arm64):
    mov     x12, x3                     // c[256]
    mov     x13, x4                     // t1[256]
    movz    w9, #0xE001
    movk    w9, #0x007F, lsl #16
    dup     v30.4s, w9                  // q = 8380417
    movz    w10, #0x2001
    movk    w10, #0x0380, lsl #16       // qinv = 58728449
    dup     v31.4s, w10

    add     x3,  x1, #1024
    add     x4,  x1, #2048
    add     x5,  x1, #3072
    add     x6,  x1, #4096
    add     x7,  x2, #1024
    add     x8,  x2, #2048
    add     x9,  x2, #3072
    add     x10, x2, #4096
    mov     w11, #32

    .p2align 4
L_dsa_dot5s_loop:
    ld1     {v4.4s, v5.4s}, [x1], #32
    ld1     {v6.4s, v7.4s}, [x2], #32
    smull   v0.2d,  v4.2s, v6.2s
    smull2  v1.2d,  v4.4s, v6.4s
    smull   v2.2d,  v5.2s, v7.2s
    smull2  v3.2d,  v5.4s, v7.4s

    ld1     {v4.4s, v5.4s}, [x3], #32
    ld1     {v6.4s, v7.4s}, [x7], #32
    smlal   v0.2d,  v4.2s, v6.2s
    smlal2  v1.2d,  v4.4s, v6.4s
    smlal   v2.2d,  v5.2s, v7.2s
    smlal2  v3.2d,  v5.4s, v7.4s

    ld1     {v4.4s, v5.4s}, [x4], #32
    ld1     {v6.4s, v7.4s}, [x8], #32
    smlal   v0.2d,  v4.2s, v6.2s
    smlal2  v1.2d,  v4.4s, v6.4s
    smlal   v2.2d,  v5.2s, v7.2s
    smlal2  v3.2d,  v5.4s, v7.4s

    ld1     {v4.4s, v5.4s}, [x5], #32
    ld1     {v6.4s, v7.4s}, [x9], #32
    smlal   v0.2d,  v4.2s, v6.2s
    smlal2  v1.2d,  v4.4s, v6.4s
    smlal   v2.2d,  v5.2s, v7.2s
    smlal2  v3.2d,  v5.4s, v7.4s

    ld1     {v4.4s, v5.4s}, [x6], #32
    ld1     {v6.4s, v7.4s}, [x10], #32
    smlal   v0.2d,  v4.2s, v6.2s
    smlal2  v1.2d,  v4.4s, v6.4s
    smlal   v2.2d,  v5.2s, v7.2s
    smlal2  v3.2d,  v5.4s, v7.4s

    ld1     {v4.4s, v5.4s}, [x12], #32
    ld1     {v6.4s, v7.4s}, [x13], #32
    smlsl   v0.2d,  v4.2s, v6.2s
    smlsl2  v1.2d,  v4.4s, v6.4s
    smlsl   v2.2d,  v5.2s, v7.2s
    smlsl2  v3.2d,  v5.4s, v7.4s

    uzp1    v16.4s, v0.4s, v1.4s
    uzp1    v17.4s, v2.4s, v3.4s
    mul     v16.4s, v16.4s, v31.4s
    mul     v17.4s, v17.4s, v31.4s
    smlsl   v0.2d,  v16.2s, v30.2s
    smlsl2  v1.2d,  v16.4s, v30.4s
    smlsl   v2.2d,  v17.2s, v30.2s
    smlsl2  v3.2d,  v17.4s, v30.4s
    uzp2    v0.4s,  v0.4s, v1.4s
    uzp2    v1.4s,  v2.4s, v3.4s
    st1     {v0.4s, v1.4s}, [x0], #32

    subs    w11, w11, #1
    b.ne    L_dsa_dot5s_loop
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_polyvec_dot5_x2_arm64(
//     int32_t r0[256], int32_t r1[256],
//     const int32_t a0[5][256], const int32_t a1[5][256], const int32_t b[5][256])
//   2-row batched 5-way lazy 64-bit dot product: loads b[0..4] ONCE for BOTH rows!
//   Halves y_hat memory traffic and doubles smull/smlal NEON pipe ILP. Zero GPR spills!
// -----------------------------------------------------------------------------
.macro DSA_DOT5_X2_STEP a_reg, b_reg, first
    add     x4, \a_reg, x2
    ld1     {v4.4s, v5.4s},   [\b_reg], #32
    ld1     {v6.4s, v7.4s},   [\a_reg], #32
    ld1     {v12.4s, v13.4s}, [x4]
    .if \first
    smull   v0.2d,  v6.2s,  v4.2s
    smull2  v1.2d,  v6.4s,  v4.4s
    smull   v2.2d,  v7.2s,  v5.2s
    smull2  v3.2d,  v7.4s,  v5.4s
    smull   v8.2d,  v12.2s, v4.2s
    smull2  v9.2d,  v12.4s, v4.4s
    smull   v10.2d, v13.2s, v5.2s
    smull2  v11.2d, v13.4s, v5.4s
    .else
    smlal   v0.2d,  v6.2s,  v4.2s
    smlal2  v1.2d,  v6.4s,  v4.4s
    smlal   v2.2d,  v7.2s,  v5.2s
    smlal2  v3.2d,  v7.4s,  v5.4s
    smlal   v8.2d,  v12.2s, v4.2s
    smlal2  v9.2d,  v12.4s, v4.4s
    smlal   v10.2d, v13.2s, v5.2s
    smlal2  v11.2d, v13.4s, v5.4s
    .endif
.endm

    .p2align 4
    .globl SYM(fsus_mldsa_polyvec_dot5_x2_arm64)
SYM(fsus_mldsa_polyvec_dot5_x2_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    mov     x8,  x2                     // a0[0]
    sub     x2,  x3,  x2                // delta = a1 - a0
    add     x9,  x8,  #1024
    add     x10, x8,  #2048
    add     x11, x8,  #3072
    add     x12, x8,  #4096
    mov     x13, x4                     // b[0]
    add     x14, x13, #1024
    add     x15, x13, #2048
    add     x16, x13, #3072
    add     x17, x13, #4096

    movz    w3, #0xE001
    movk    w3, #0x007F, lsl #16
    dup     v30.4s, w3
    movz    w3, #0x2001
    movk    w3, #0x0380, lsl #16
    dup     v31.4s, w3
    mov     w3, #32

    .p2align 4
L_dsa_dot5x2_loop:
    DSA_DOT5_X2_STEP x8,  x13, 1
    DSA_DOT5_X2_STEP x9,  x14, 0
    DSA_DOT5_X2_STEP x10, x15, 0
    DSA_DOT5_X2_STEP x11, x16, 0
    DSA_DOT5_X2_STEP x12, x17, 0

    uzp1    v16.4s, v0.4s,  v1.4s
    uzp1    v17.4s, v2.4s,  v3.4s
    uzp1    v18.4s, v8.4s,  v9.4s
    uzp1    v19.4s, v10.4s, v11.4s
    mul     v16.4s, v16.4s, v31.4s
    mul     v17.4s, v17.4s, v31.4s
    mul     v18.4s, v18.4s, v31.4s
    mul     v19.4s, v19.4s, v31.4s
    smlsl   v0.2d,  v16.2s, v30.2s
    smlsl2  v1.2d,  v16.4s, v30.4s
    smlsl   v2.2d,  v17.2s, v30.2s
    smlsl2  v3.2d,  v17.4s, v30.4s
    smlsl   v8.2d,  v18.2s, v30.2s
    smlsl2  v9.2d,  v18.4s, v30.4s
    smlsl   v10.2d, v19.2s, v30.2s
    smlsl2  v11.2d, v19.4s, v30.4s
    uzp2    v0.4s,  v0.4s,  v1.4s
    uzp2    v1.4s,  v2.4s,  v3.4s
    uzp2    v8.4s,  v8.4s,  v9.4s
    uzp2    v9.4s,  v10.4s, v11.4s
    st1     {v0.4s, v1.4s}, [x0], #32
    st1     {v8.4s, v9.4s}, [x1], #32

    subs    w3, w3, #1
    b.ne    L_dsa_dot5x2_loop

    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_polyvec_dot5_sub_x2_arm64(
//     int32_t r0[256], int32_t r1[256],
//     const int32_t a0[5][256], const int32_t a1[5][256], const int32_t b[5][256],
//     const int32_t c[256], const int32_t t1_0[256], const int32_t t1_1[256])
//   2-row batched 6-term Verify row: loads b[0..4] & c ONCE for BOTH rows! Zero GPR spills!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_polyvec_dot5_sub_x2_arm64)
SYM(fsus_mldsa_polyvec_dot5_sub_x2_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    mov     x8,  x2                     // a0[0]
    sub     x2,  x3,  x2                // delta = a1 - a0
    add     x9,  x8,  #1024
    add     x10, x8,  #2048
    add     x11, x8,  #3072
    add     x12, x8,  #4096
    mov     x13, x4                     // b[0]
    add     x14, x13, #1024
    add     x15, x13, #2048
    add     x16, x13, #3072
    add     x17, x13, #4096

    movz    w3, #0xE001
    movk    w3, #0x007F, lsl #16
    dup     v30.4s, w3
    movz    w3, #0x2001
    movk    w3, #0x0380, lsl #16
    dup     v31.4s, w3
    mov     w3, #32

    .p2align 4
L_dsa_dot5sx2_loop:
    DSA_DOT5_X2_STEP x8,  x13, 1
    DSA_DOT5_X2_STEP x9,  x14, 0
    DSA_DOT5_X2_STEP x10, x15, 0
    DSA_DOT5_X2_STEP x11, x16, 0
    DSA_DOT5_X2_STEP x12, x17, 0

    ld1     {v4.4s, v5.4s},   [x5], #32 // c loaded ONCE!
    ld1     {v6.4s, v7.4s},   [x6], #32 // t1_0
    ld1     {v12.4s, v13.4s}, [x7], #32 // t1_1
    smlsl   v0.2d,  v6.2s,  v4.2s
    smlsl2  v1.2d,  v6.4s,  v4.4s
    smlsl   v2.2d,  v7.2s,  v5.2s
    smlsl2  v3.2d,  v7.4s,  v5.4s
    smlsl   v8.2d,  v12.2s, v4.2s
    smlsl2  v9.2d,  v12.4s, v4.4s
    smlsl   v10.2d, v13.2s, v5.2s
    smlsl2  v11.2d, v13.4s, v5.4s

    uzp1    v16.4s, v0.4s,  v1.4s
    uzp1    v17.4s, v2.4s,  v3.4s
    uzp1    v18.4s, v8.4s,  v9.4s
    uzp1    v19.4s, v10.4s, v11.4s
    mul     v16.4s, v16.4s, v31.4s
    mul     v17.4s, v17.4s, v31.4s
    mul     v18.4s, v18.4s, v31.4s
    mul     v19.4s, v19.4s, v31.4s
    smlsl   v0.2d,  v16.2s, v30.2s
    smlsl2  v1.2d,  v16.4s, v30.4s
    smlsl   v2.2d,  v17.2s, v30.2s
    smlsl2  v3.2d,  v17.4s, v30.4s
    smlsl   v8.2d,  v18.2s, v30.2s
    smlsl2  v9.2d,  v18.4s, v30.4s
    smlsl   v10.2d, v19.2s, v30.2s
    smlsl2  v11.2d, v19.4s, v30.4s
    uzp2    v0.4s,  v0.4s,  v1.4s
    uzp2    v1.4s,  v2.4s,  v3.4s
    uzp2    v8.4s,  v8.4s,  v9.4s
    uzp2    v9.4s,  v10.4s, v11.4s
    st1     {v0.4s, v1.4s}, [x0], #32
    st1     {v8.4s, v9.4s}, [x1], #32

    subs    w3, w3, #1
    b.ne    L_dsa_dot5sx2_loop

    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
    ret

#endif // __aarch64__

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
