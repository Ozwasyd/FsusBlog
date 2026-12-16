// Hand-written ARM64 (Apple Silicon / ARMv8-A+crypto) 16-way AES-GCM & AES-GCM-SIV kernels.
// - 16-way AES-CTR saturates all 4 AES pipes at 4-cycle fused aese+aesmc latency (0 bubbles)
// - 16-way Karatsuba GHASH/POLYVAL with packed Hxp[0..7] pairs and eor3 accumulation (FEAT_SHA3)
// - Zero-rev32 big-endian counter fast path on 93.75% of 256B chunks (byte-15 no-carry check)
// - Zero stack spills, zero GPR<->SIMD transfers in hot loops, zero x18 usage, strictly constant-time
// - Supports both native FEAT_SHA3 (eor3) and portable ARMv8-A+crypto (eor+eor) builds

#if defined(__aarch64__)

#if defined(__ARM_FEATURE_SHA3)
.arch armv8.2-a+crypto+sha3
#else
.arch armv8-a+crypto
#endif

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

// =============================================================================
// Shared Macros
// =============================================================================

.macro XOR3_OUT dst, a, b, c
#if defined(__ARM_FEATURE_SHA3)
    eor3    \dst\().16b, \a\().16b, \b\().16b, \c\().16b
#else
    eor     \dst\().16b, \a\().16b, \b\().16b
    eor     \dst\().16b, \dst\().16b, \c\().16b
#endif
.endm

.macro AES_FUSED_ROUND8_LO kr
    aese    v0.16b,  \kr\().16b
    aesmc   v0.16b,  v0.16b
    aese    v1.16b,  \kr\().16b
    aesmc   v1.16b,  v1.16b
    aese    v2.16b,  \kr\().16b
    aesmc   v2.16b,  v2.16b
    aese    v3.16b,  \kr\().16b
    aesmc   v3.16b,  v3.16b
    aese    v4.16b,  \kr\().16b
    aesmc   v4.16b,  v4.16b
    aese    v5.16b,  \kr\().16b
    aesmc   v5.16b,  v5.16b
    aese    v6.16b,  \kr\().16b
    aesmc   v6.16b,  v6.16b
    aese    v7.16b,  \kr\().16b
    aesmc   v7.16b,  v7.16b
.endm

.macro AES_FUSED_ROUND8_HI kr
    aese    v8.16b,  \kr\().16b
    aesmc   v8.16b,  v8.16b
    aese    v9.16b,  \kr\().16b
    aesmc   v9.16b,  v9.16b
    aese    v10.16b, \kr\().16b
    aesmc   v10.16b, v10.16b
    aese    v11.16b, \kr\().16b
    aesmc   v11.16b, v11.16b
    aese    v12.16b, \kr\().16b
    aesmc   v12.16b, v12.16b
    aese    v13.16b, \kr\().16b
    aesmc   v13.16b, v13.16b
    aese    v14.16b, \kr\().16b
    aesmc   v14.16b, v14.16b
    aese    v15.16b, \kr\().16b
    aesmc   v15.16b, v15.16b
.endm

.macro AES_FUSED_ROUND16 kr
    AES_FUSED_ROUND8_LO \kr
    AES_FUSED_ROUND8_HI \kr
.endm

// Final AES round (aese kp + xor kl + xor src) and store 16 blocks (256 B).
// Uses v26=kp, v27=kl, v28..v31 as plaintext/ciphertext load scratch.
.macro AES_FINAL16_XOR_STORE rk_base, kp_off, src_reg, dst_reg
    ldp     q26, q27, [\rk_base, #\kp_off]
    ldp     q28, q29, [\src_reg, #0]
    ldp     q30, q31, [\src_reg, #32]
    aese    v0.16b,  v26.16b
    aese    v1.16b,  v26.16b
    aese    v2.16b,  v26.16b
    aese    v3.16b,  v26.16b
    XOR3_OUT v0, v0, v27, v28
    XOR3_OUT v1, v1, v27, v29
    XOR3_OUT v2, v2, v27, v30
    XOR3_OUT v3, v3, v27, v31
    stp     q0,  q1,  [\dst_reg, #0]
    stp     q2,  q3,  [\dst_reg, #32]

    ldp     q28, q29, [\src_reg, #64]
    ldp     q30, q31, [\src_reg, #96]
    aese    v4.16b,  v26.16b
    aese    v5.16b,  v26.16b
    aese    v6.16b,  v26.16b
    aese    v7.16b,  v26.16b
    XOR3_OUT v4, v4, v27, v28
    XOR3_OUT v5, v5, v27, v29
    XOR3_OUT v6, v6, v27, v30
    XOR3_OUT v7, v7, v27, v31
    stp     q4,  q5,  [\dst_reg, #64]
    stp     q6,  q7,  [\dst_reg, #96]

    ldp     q28, q29, [\src_reg, #128]
    ldp     q30, q31, [\src_reg, #160]
    aese    v8.16b,  v26.16b
    aese    v9.16b,  v26.16b
    aese    v10.16b, v26.16b
    aese    v11.16b, v26.16b
    XOR3_OUT v8,  v8,  v27, v28
    XOR3_OUT v9,  v9,  v27, v29
    XOR3_OUT v10, v10, v27, v30
    XOR3_OUT v11, v11, v27, v31
    stp     q8,  q9,  [\dst_reg, #128]
    stp     q10, q11, [\dst_reg, #160]

    ldp     q28, q29, [\src_reg, #192]
    ldp     q30, q31, [\src_reg, #224]
    aese    v12.16b, v26.16b
    aese    v13.16b, v26.16b
    aese    v14.16b, v26.16b
    aese    v15.16b, v26.16b
    XOR3_OUT v12, v12, v27, v28
    XOR3_OUT v13, v13, v27, v29
    XOR3_OUT v14, v14, v27, v30
    XOR3_OUT v15, v15, v27, v31
    stp     q12, q13, [\dst_reg, #192]
    stp     q14, q15, [\dst_reg, #224]
.endm

// Karatsuba pair init into (v17=lo, v18=hi, v19=mid).
// Inputs: v24=blk_lo (paired with v26=H_lo & v28.d0), v25=blk_hi (paired with v27=H_hi & v28.d1).
.macro PMUL_PAIR_INIT16
    uzp1    v29.2d, v24.2d, v25.2d
    uzp2    v30.2d, v24.2d, v25.2d
    eor     v29.16b, v29.16b, v30.16b
    pmull   v17.1q, v24.1d, v26.1d
    pmull   v30.1q, v25.1d, v27.1d
    eor     v17.16b, v17.16b, v30.16b
    pmull2  v18.1q, v24.2d, v26.2d
    pmull2  v31.1q, v25.2d, v27.2d
    eor     v18.16b, v18.16b, v31.16b
    pmull   v19.1q, v29.1d, v28.1d
    pmull2  v30.1q, v29.2d, v28.2d
    eor     v19.16b, v19.16b, v30.16b
.endm

// Karatsuba pair accumulate into (v17=lo, v18=hi, v19=mid) with 3-input eor3 (12 uops / 2 blocks!).
.macro PMUL_PAIR_ADD16
    uzp1    v29.2d, v24.2d, v25.2d
    uzp2    v30.2d, v24.2d, v25.2d
    eor     v29.16b, v29.16b, v30.16b
    pmull   v30.1q, v24.1d, v26.1d
    pmull   v31.1q, v25.1d, v27.1d
    XOR3_OUT v17, v17, v30, v31
    pmull2  v30.1q, v24.2d, v26.2d
    pmull2  v31.1q, v25.2d, v27.2d
    XOR3_OUT v18, v18, v30, v31
    pmull   v30.1q, v29.1d, v28.1d
    pmull2  v31.1q, v29.2d, v28.2d
    XOR3_OUT v19, v19, v30, v31
.endm

// GHASH reduction (poly 0x87 loaded from [x9, #48]) -> v16 (split across 2 rounds)
.macro GHASH_REDUCE16_PART1
    ldr     q26, [x9, #48]                 // kpoly = {0x87, 0x87}
    movi    v27.16b, #0                    // zero
    XOR3_OUT v19, v19, v17, v18            // mid = mid_raw ^ lo ^ hi
    ext     v30.16b, v27.16b, v19.16b, #8
    ext     v31.16b, v19.16b, v27.16b, #8
    eor     v17.16b, v17.16b, v30.16b
    eor     v18.16b, v18.16b, v31.16b
    pmull2  v29.1q,  v18.2d,  v26.2d
.endm

.macro GHASH_REDUCE16_PART2
    ext     v30.16b, v27.16b, v29.16b, #8
    ext     v31.16b, v29.16b, v27.16b, #8
    eor     v17.16b, v17.16b, v30.16b
    eor     v18.16b, v18.16b, v31.16b
    pmull   v29.1q,  v18.1d,  v26.1d
    eor     v16.16b, v17.16b, v29.16b
.endm

// POLYVAL Montgomery reduction (poly 0xC200000000000000 loaded from [x9, #48]) -> v16
.macro POLYVAL_REDUCE16_PART1
    ldr     q26, [x9, #48]                 // kpoly = 0xC200000000000000
    movi    v27.16b, #0                    // zero
    XOR3_OUT v19, v19, v17, v18            // mid
    ext     v30.16b, v27.16b, v19.16b, #8
    ext     v31.16b, v19.16b, v27.16b, #8
    eor     v17.16b, v17.16b, v30.16b      // l128
    eor     v18.16b, v18.16b, v31.16b      // h128
    pmull   v29.1q,  v17.1d,  v26.1d       // t1
    ext     v17.16b, v17.16b, v17.16b, #8
    eor     v17.16b, v17.16b, v29.16b      // l128'
.endm

.macro POLYVAL_REDUCE16_PART2
    pmull   v29.1q,  v17.1d,  v26.1d       // t2
    ext     v17.16b, v17.16b, v17.16b, #8
    XOR3_OUT v16, v18, v17, v29            // cur = h128 ^ ext(l128') ^ t2
.endm

// Generate 16 GCM-SIV LE32 lane-0 counter blocks in v0..v15 from ctr_reg and advance ctr_reg += 16.
.macro SIV_GEN_CTRS16 ctr_reg, inc1_reg, inc4_reg, inc8_reg
    mov     v0.16b, \ctr_reg\().16b
    add     v1.4s,  \ctr_reg\().4s, \inc1_reg\().4s
    add     v2.4s,  v1.4s,          \inc1_reg\().4s
    add     v3.4s,  v2.4s,          \inc1_reg\().4s
    add     v4.4s,  v0.4s,          \inc4_reg\().4s
    add     v5.4s,  v1.4s,          \inc4_reg\().4s
    add     v6.4s,  v2.4s,          \inc4_reg\().4s
    add     v7.4s,  v3.4s,          \inc4_reg\().4s
    add     v8.4s,  v0.4s,          \inc8_reg\().4s
    add     v9.4s,  v1.4s,          \inc8_reg\().4s
    add     v10.4s, v2.4s,          \inc8_reg\().4s
    add     v11.4s, v3.4s,          \inc8_reg\().4s
    add     v12.4s, v4.4s,          \inc8_reg\().4s
    add     v13.4s, v5.4s,          \inc8_reg\().4s
    add     v14.4s, v6.4s,          \inc8_reg\().4s
    add     v15.4s, v7.4s,          \inc8_reg\().4s
    add     \ctr_reg\().4s, v8.4s,  \inc8_reg\().4s
.endm

// Generate 16 GCM big-endian counter blocks in v0..v15.
// Uses v20=cur BE ctr, v21=BE byte15 +1, v22=BE byte15 +4, v23=BE byte15 +8,
// w11=host-endian 32-bit next counter, x9=&L_gcm_inc_consts, scratch w12, v24..v27.
// Fast path (93.75% of chunks): zero rev32! Slow path handles byte-15 carry & 32-bit wrap.
.macro GCM_GEN_CTRS16
    and     w12, w11, #0xff
    cmp     w12, #0xf0
    b.hi    1f
    mov     v0.16b,  v20.16b
    add     v1.16b,  v20.16b, v21.16b
    add     v2.16b,  v1.16b,  v21.16b
    add     v3.16b,  v2.16b,  v21.16b
    add     v4.16b,  v0.16b,  v22.16b
    add     v5.16b,  v1.16b,  v22.16b
    add     v6.16b,  v2.16b,  v22.16b
    add     v7.16b,  v3.16b,  v22.16b
    add     v8.16b,  v0.16b,  v23.16b
    add     v9.16b,  v1.16b,  v23.16b
    add     v10.16b, v2.16b,  v23.16b
    add     v11.16b, v3.16b,  v23.16b
    add     v12.16b, v4.16b,  v23.16b
    add     v13.16b, v5.16b,  v23.16b
    add     v14.16b, v6.16b,  v23.16b
    add     v15.16b, v7.16b,  v23.16b
    add     w11, w11, #16
    add     v20.16b, v8.16b,  v23.16b
    tst     w11, #0xff
    b.ne    2f
    rev     w12, w11
    ins     v20.s[3], w12
    b       2f
1:
    rev32   v24.16b, v20.16b
    ldp     q25, q26, [x9, #64]            // inc1_le32, inc4_le32
    ldr     q27, [x9, #96]                 // inc8_le32
    mov     v0.16b,  v24.16b
    add     v1.4s,   v24.4s, v25.4s
    add     v2.4s,   v1.4s,  v25.4s
    add     v3.4s,   v2.4s,  v25.4s
    add     v4.4s,   v0.4s,  v26.4s
    add     v5.4s,   v1.4s,  v26.4s
    add     v6.4s,   v2.4s,  v26.4s
    add     v7.4s,   v3.4s,  v26.4s
    add     v8.4s,   v0.4s,  v27.4s
    add     v9.4s,   v1.4s,  v27.4s
    add     v10.4s,  v2.4s,  v27.4s
    add     v11.4s,  v3.4s,  v27.4s
    add     v12.4s,  v4.4s,  v27.4s
    add     v13.4s,  v5.4s,  v27.4s
    add     v14.4s,  v6.4s,  v27.4s
    add     v15.4s,  v7.4s,  v27.4s
    rev32   v0.16b,  v0.16b
    rev32   v1.16b,  v1.16b
    rev32   v2.16b,  v2.16b
    rev32   v3.16b,  v3.16b
    rev32   v4.16b,  v4.16b
    rev32   v5.16b,  v5.16b
    rev32   v6.16b,  v6.16b
    rev32   v7.16b,  v7.16b
    rev32   v8.16b,  v8.16b
    rev32   v9.16b,  v9.16b
    rev32   v10.16b, v10.16b
    rev32   v11.16b, v11.16b
    rev32   v12.16b, v12.16b
    rev32   v13.16b, v13.16b
    rev32   v14.16b, v14.16b
    rev32   v15.16b, v15.16b
    add     w11, w11, #16
    rev     w12, w11
    ins     v20.s[3], w12
2:
.endm

.macro GHASH_LOAD_PAIR16 ptr_reg, blk_off, hp_reg, h_off, hxp_off
    ldp     q25, q24, [\ptr_reg, #\blk_off]
    ldp     q26, q27, [\hp_reg, #\h_off]
    ldr     q28, [\hp_reg, #\hxp_off]
    rbit    v25.16b, v25.16b
    rbit    v24.16b, v24.16b
.endm

.macro GHASH_LOAD_PAIR16_LAST ptr_reg, hp_reg, h_off, hxp_off
    ldp     q25, q24, [\ptr_reg, #0]
    ldp     q26, q27, [\hp_reg, #\h_off]
    ldr     q28, [\hp_reg, #\hxp_off]
    rbit    v25.16b, v25.16b
    rbit    v24.16b, v24.16b
    eor     v25.16b, v25.16b, v16.16b
.endm

.macro POLYVAL_LOAD_PAIR16 ptr_reg, blk_off, hp_reg, h_off, hxp_off
    ldp     q25, q24, [\ptr_reg, #\blk_off]
    ldp     q26, q27, [\hp_reg, #\h_off]
    ldr     q28, [\hp_reg, #\hxp_off]
.endm

.macro POLYVAL_LOAD_PAIR16_LAST ptr_reg, hp_reg, h_off, hxp_off
    ldp     q25, q24, [\ptr_reg, #0]
    ldp     q26, q27, [\hp_reg, #\h_off]
    ldr     q28, [\hp_reg, #\hxp_off]
    eor     v25.16b, v25.16b, v16.16b
.endm

.macro SCRUB_CALLER_NEON
    movi    v0.16b,  #0
    movi    v1.16b,  #0
    movi    v2.16b,  #0
    movi    v3.16b,  #0
    movi    v4.16b,  #0
    movi    v5.16b,  #0
    movi    v6.16b,  #0
    movi    v7.16b,  #0
    movi    v16.16b, #0
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0
    movi    v25.16b, #0
    movi    v26.16b, #0
    movi    v27.16b, #0
    movi    v28.16b, #0
    movi    v29.16b, #0
    movi    v30.16b, #0
    movi    v31.16b, #0
.endm

    .text

// =============================================================================
// 1. void fsus_aes256_ctr_le32_arm64(const uint8_t* rk, uint8_t ctr_inout[16],
//        const uint8_t* src, uint8_t* dst, size_t n_chunks_256)
//    16-way AES-256-CTR (256 B/iter) with pre-loaded rk[0..5] in v20..v25.
// =============================================================================
    .p2align 6
    .globl SYM(fsus_aes256_ctr_le32_arm64)
SYM(fsus_aes256_ctr_le32_arm64):
    cbz     x4, L_ctr256_ret
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    load_sym_addr x9, L_siv_inc_consts
    ldp     q17, q18, [x9, #0]             // inc1={1,0,0,0}, inc4={4,0,0,0}
    ldr     q19, [x9, #32]                 // inc8={8,0,0,0}
    ldr     q16, [x1]                      // base LE32 counter
    // Pre-load rk[0..5] once outside the loop
    ldp     q20, q21, [x0, #0]
    ldp     q22, q23, [x0, #32]
    ldp     q24, q25, [x0, #64]

    .p2align 4
L_ctr256_loop:
    SIV_GEN_CTRS16 v16, v17, v18, v19
    AES_FUSED_ROUND16 v20
    AES_FUSED_ROUND16 v21
    AES_FUSED_ROUND16 v22
    AES_FUSED_ROUND16 v23
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldp     q26, q27, [x0, #96]
    AES_FUSED_ROUND16 v26
    AES_FUSED_ROUND16 v27
    ldp     q26, q27, [x0, #128]
    AES_FUSED_ROUND16 v26
    AES_FUSED_ROUND16 v27
    ldp     q26, q27, [x0, #160]
    AES_FUSED_ROUND16 v26
    AES_FUSED_ROUND16 v27
    ldr     q26, [x0, #192]
    AES_FUSED_ROUND16 v26
    AES_FINAL16_XOR_STORE x0, 208, x2, x3
    add     x2, x2, #256
    add     x3, x3, #256
    subs    x4, x4, #1
    b.ne    L_ctr256_loop

    str     q16, [x1]
    SCRUB_CALLER_NEON
    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
L_ctr256_ret:
    ret

// =============================================================================
// 2. void fsus_polyval_16way_arm64(uint8_t s_inout[16], const uint8_t* hp16_hxp8,
//        const uint8_t* data, size_t n_chunks_256)
//    Zero callee-saved register usage (0 stack frame, 2 accumulator trees, eor3).
// =============================================================================
.macro PV16_PAIR_INIT lo, hi, mid, ptr_reg, blk_off, hp_reg, h_off, hxp_off
    ldp     q17, q16, [\ptr_reg, #\blk_off]
    ldp     q18, q19, [\hp_reg, #\h_off]
    ldr     q20, [\hp_reg, #\hxp_off]
    uzp1    v21.2d, v16.2d, v17.2d
    uzp2    v22.2d, v16.2d, v17.2d
    eor     v21.16b, v21.16b, v22.16b
    pmull   \lo\().1q,  v16.1d, v18.1d
    pmull   v23.1q,     v17.1d, v19.1d
    eor     \lo\().16b, \lo\().16b, v23.16b
    pmull2  \hi\().1q,  v16.2d, v18.2d
    pmull2  v24.1q,     v17.2d, v19.2d
    eor     \hi\().16b, \hi\().16b, v24.16b
    pmull   \mid\().1q, v21.1d, v20.1d
    pmull2  v23.1q,     v21.2d, v20.2d
    eor     \mid\().16b, \mid\().16b, v23.16b
.endm

.macro PV16_PAIR_ADD lo, hi, mid, ptr_reg, blk_off, hp_reg, h_off, hxp_off
    ldp     q17, q16, [\ptr_reg, #\blk_off]
    ldp     q18, q19, [\hp_reg, #\h_off]
    ldr     q20, [\hp_reg, #\hxp_off]
    uzp1    v21.2d, v16.2d, v17.2d
    uzp2    v22.2d, v16.2d, v17.2d
    eor     v21.16b, v21.16b, v22.16b
    pmull   v23.1q, v16.1d, v18.1d
    pmull   v24.1q, v17.1d, v19.1d
    XOR3_OUT \lo, \lo, v23, v24
    pmull2  v23.1q, v16.2d, v18.2d
    pmull2  v24.1q, v17.2d, v19.2d
    XOR3_OUT \hi, \hi, v23, v24
    pmull   v23.1q, v21.1d, v20.1d
    pmull2  v24.1q, v21.2d, v20.2d
    XOR3_OUT \mid, \mid, v23, v24
.endm

    .p2align 6
    .globl SYM(fsus_polyval_16way_arm64)
SYM(fsus_polyval_16way_arm64):
    cbz     x3, L_pv16_ret
    load_sym_addr x9, L_polyval_kpoly
    ldr     q1,  [x9]                      // kpoly = 0xC200000000000000
    movi    v27.16b, #0                    // zero
    ldr     q0,  [x0]                      // cur = s_inout

    .p2align 4
L_pv16_loop:
    PV16_PAIR_INIT v2, v3, v4, x2, 224, x1,   0, 256
    PV16_PAIR_INIT v5, v6, v7, x2, 192, x1,  32, 272
    PV16_PAIR_ADD  v2, v3, v4, x2, 160, x1,  64, 288
    PV16_PAIR_ADD  v5, v6, v7, x2, 128, x1,  96, 304
    PV16_PAIR_ADD  v2, v3, v4, x2,  96, x1, 128, 320
    PV16_PAIR_ADD  v5, v6, v7, x2,  64, x1, 160, 336
    PV16_PAIR_ADD  v2, v3, v4, x2,  32, x1, 192, 352

    // Pair 0 (blocks 0,1): XOR cur into block 0 last to hide prior reduction latency
    ldp     q17, q16, [x2, #0]
    ldp     q18, q19, [x1, #224]
    ldr     q20, [x1, #368]
    eor     v17.16b, v17.16b, v0.16b
    uzp1    v21.2d, v16.2d, v17.2d
    uzp2    v22.2d, v16.2d, v17.2d
    eor     v21.16b, v21.16b, v22.16b
    pmull   v23.1q, v16.1d, v18.1d
    pmull   v24.1q, v17.1d, v19.1d
    XOR3_OUT v5, v5, v23, v24
    pmull2  v23.1q, v16.2d, v18.2d
    pmull2  v24.1q, v17.2d, v19.2d
    XOR3_OUT v6, v6, v23, v24
    pmull   v23.1q, v21.1d, v20.1d
    pmull2  v24.1q, v21.2d, v20.2d
    XOR3_OUT v7, v7, v23, v24

    // Combine dual accumulators & Montgomery reduce
    eor     v2.16b, v2.16b, v5.16b         // lo
    eor     v3.16b, v3.16b, v6.16b         // hi
    XOR3_OUT v4, v4, v7, v2
    eor     v4.16b, v4.16b, v3.16b         // mid = mid_raw ^ lo ^ hi
    ext     v22.16b, v27.16b, v4.16b, #8
    ext     v23.16b, v4.16b, v27.16b, #8
    eor     v2.16b, v2.16b, v22.16b        // l128
    eor     v3.16b, v3.16b, v23.16b        // h128
    pmull   v24.1q, v2.1d,  v1.1d
    ext     v2.16b, v2.16b, v2.16b, #8
    eor     v2.16b, v2.16b, v24.16b
    pmull   v25.1q, v2.1d,  v1.1d
    ext     v2.16b, v2.16b, v2.16b, #8
    XOR3_OUT v0, v3, v2, v25               // cur = h128 ^ ext(l128') ^ t2

    add     x2, x2, #256
    subs    x3, x3, #1
    b.ne    L_pv16_loop

    str     q0, [x0]
L_pv16_ret:
    ret

// =============================================================================
// 3. void fsus_aes256_ctr_le32_polyval_16way_arm64(const uint8_t* rk,
//        uint8_t ctr_inout[16], const uint8_t* src, uint8_t* dst,
//        size_t n_chunks_256, const uint8_t* hp16_hxp8, uint8_t s_inout[16])
// =============================================================================
    .p2align 6
    .globl SYM(fsus_aes256_ctr_le32_polyval_16way_arm64)
SYM(fsus_aes256_ctr_le32_polyval_16way_arm64):
    cbz     x4, L_siv_open_ret
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    load_sym_addr x9, L_siv_inc_consts
    ldp     q21, q22, [x9, #0]             // inc1, inc4
    ldr     q23, [x9, #32]                 // inc8
    ldr     q20, [x1]                      // base LE32 counter
    ldr     q16, [x6]                      // cur = s_inout

    // Prologue: decrypt first 256 B (16 blocks)
    SIV_GEN_CTRS16 v20, v21, v22, v23
    ldp     q24, q25, [x0, #0]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldp     q24, q25, [x0, #32]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldp     q24, q25, [x0, #64]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldp     q24, q25, [x0, #96]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldp     q24, q25, [x0, #128]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldp     q24, q25, [x0, #160]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldr     q24, [x0, #192]
    AES_FUSED_ROUND16 v24
    AES_FINAL16_XOR_STORE x0, 208, x2, x3
    mov     x10, x3                        // x10 = dst_prev
    add     x2, x2, #256
    add     x3, x3, #256
    subs    x4, x4, #1
    b.eq    L_siv_open_epilogue

    .p2align 4
L_siv_open_loop:
    SIV_GEN_CTRS16 v20, v21, v22, v23
    ldr     q24, [x0, #0]
    AES_FUSED_ROUND16 v24
    POLYVAL_LOAD_PAIR16 x10, 224, x5, 0, 256
    PMUL_PAIR_INIT16

    ldr     q24, [x0, #16]
    AES_FUSED_ROUND16 v24
    POLYVAL_LOAD_PAIR16 x10, 192, x5, 32, 272
    PMUL_PAIR_ADD16

    ldp     q24, q25, [x0, #32]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    POLYVAL_LOAD_PAIR16 x10, 160, x5, 64, 288
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #64]
    AES_FUSED_ROUND16 v24
    POLYVAL_LOAD_PAIR16 x10, 128, x5, 96, 304
    PMUL_PAIR_ADD16

    ldp     q24, q25, [x0, #80]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    POLYVAL_LOAD_PAIR16 x10, 96, x5, 128, 320
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #112]
    AES_FUSED_ROUND16 v24
    POLYVAL_LOAD_PAIR16 x10, 64, x5, 160, 336
    PMUL_PAIR_ADD16

    ldp     q24, q25, [x0, #128]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    POLYVAL_LOAD_PAIR16 x10, 32, x5, 192, 352
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #160]
    AES_FUSED_ROUND16 v24
    POLYVAL_LOAD_PAIR16_LAST x10, x5, 224, 368
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #176]
    AES_FUSED_ROUND16 v24
    POLYVAL_REDUCE16_PART1

    ldr     q24, [x0, #192]
    AES_FUSED_ROUND16 v24
    POLYVAL_REDUCE16_PART2

    AES_FINAL16_XOR_STORE x0, 208, x2, x3
    mov     x10, x3
    add     x2, x2, #256
    add     x3, x3, #256
    subs    x4, x4, #1
    b.ne    L_siv_open_loop

L_siv_open_epilogue:
    POLYVAL_LOAD_PAIR16 x10, 224, x5,   0, 256
    PMUL_PAIR_INIT16
    POLYVAL_LOAD_PAIR16 x10, 192, x5,  32, 272
    PMUL_PAIR_ADD16
    POLYVAL_LOAD_PAIR16 x10, 160, x5,  64, 288
    PMUL_PAIR_ADD16
    POLYVAL_LOAD_PAIR16 x10, 128, x5,  96, 304
    PMUL_PAIR_ADD16
    POLYVAL_LOAD_PAIR16 x10,  96, x5, 128, 320
    PMUL_PAIR_ADD16
    POLYVAL_LOAD_PAIR16 x10,  64, x5, 160, 336
    PMUL_PAIR_ADD16
    POLYVAL_LOAD_PAIR16 x10,  32, x5, 192, 352
    PMUL_PAIR_ADD16
    POLYVAL_LOAD_PAIR16_LAST x10, x5, 224, 368
    PMUL_PAIR_ADD16
    POLYVAL_REDUCE16_PART1
    POLYVAL_REDUCE16_PART2

    str     q20, [x1]
    str     q16, [x6]
    SCRUB_CALLER_NEON
    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
L_siv_open_ret:
    ret

// =============================================================================
// 4. void fsus_aes256_gcm_seal_16way_arm64(const uint8_t* rk,
//        const uint8_t* hp16_hxp8, uint8_t ctr_be_inout[16], uint8_t y_inout[16],
//        const uint8_t* src, uint8_t* dst, size_t n_chunks_256, uint8_t* ej0_inout)
// =============================================================================
    .p2align 6
    .globl SYM(fsus_aes256_gcm_seal_16way_arm64)
SYM(fsus_aes256_gcm_seal_16way_arm64):
    cbz     x6, L_gcm256_seal_ret
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    load_sym_addr x9, L_gcm_inc_consts
    ldp     q21, q22, [x9, #0]             // BE byte15 +1, +4
    ldr     q23, [x9, #32]                 // BE byte15 +8
    ldr     q20, [x2]                      // ctr_be_inout (last used counter)
    ldr     w11, [x2, #12]
    rev     w11, w11
    add     w11, w11, #1                   // host-endian first block counter = prev + 1
    rev     w12, w11
    ins     v20.s[3], w12
    ldr     q16, [x3]                      // y

    // Prologue: encrypt first 256 B
    GCM_GEN_CTRS16
    ldp     q24, q25, [x0, #0]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldp     q24, q25, [x0, #32]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldp     q24, q25, [x0, #64]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldp     q24, q25, [x0, #96]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldp     q24, q25, [x0, #128]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldp     q24, q25, [x0, #160]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldr     q24, [x0, #192]
    AES_FUSED_ROUND16 v24
    AES_FINAL16_XOR_STORE x0, 208, x4, x5
    mov     x10, x5                        // dst_prev
    add     x4, x4, #256
    add     x5, x5, #256
    subs    x6, x6, #1
    b.eq    L_gcm256_seal_epilogue

    .p2align 4
L_gcm256_seal_loop:
    GCM_GEN_CTRS16
    ldr     q24, [x0, #0]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x10, 224, x1, 0, 256
    PMUL_PAIR_INIT16

    ldr     q24, [x0, #16]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x10, 192, x1, 32, 272
    PMUL_PAIR_ADD16

    ldp     q24, q25, [x0, #32]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    GHASH_LOAD_PAIR16 x10, 160, x1, 64, 288
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #64]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x10, 128, x1, 96, 304
    PMUL_PAIR_ADD16

    ldp     q24, q25, [x0, #80]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    GHASH_LOAD_PAIR16 x10, 96, x1, 128, 320
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #112]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x10, 64, x1, 160, 336
    PMUL_PAIR_ADD16

    ldp     q24, q25, [x0, #128]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    GHASH_LOAD_PAIR16 x10, 32, x1, 192, 352
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #160]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16_LAST x10, x1, 224, 368
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #176]
    AES_FUSED_ROUND16 v24
    GHASH_REDUCE16_PART1

    ldr     q24, [x0, #192]
    AES_FUSED_ROUND16 v24
    GHASH_REDUCE16_PART2

    AES_FINAL16_XOR_STORE x0, 208, x4, x5
    mov     x10, x5
    add     x4, x4, #256
    add     x5, x5, #256
    subs    x6, x6, #1
    b.ne    L_gcm256_seal_loop

L_gcm256_seal_epilogue:
    cbz     x7, L_gcm256_seal_epilogue_no_j0
    // Interleave E(J0) across the final 16-block GHASH (0-cycle J0 for 256B multiples!)
    ldr     q0, [x7]
    ldr     q24, [x0, #0]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16 x10, 224, x1, 0, 256
    PMUL_PAIR_INIT16

    ldr     q24, [x0, #16]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16 x10, 192, x1, 32, 272
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #32]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16 x10, 160, x1, 64, 288
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #48]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16 x10, 128, x1, 96, 304
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #64]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16 x10, 96, x1, 128, 320
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #80]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16 x10, 64, x1, 160, 336
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #96]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16 x10, 32, x1, 192, 352
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #112]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16_LAST x10, x1, 224, 368
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #128]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_REDUCE16_PART1

    ldr     q24, [x0, #144]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_REDUCE16_PART2

    ldp     q24, q25, [x0, #160]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    aese    v0.16b, v25.16b
    aesmc   v0.16b, v0.16b
    ldr     q24, [x0, #192]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    ldp     q24, q25, [x0, #208]
    aese    v0.16b, v24.16b
    eor     v0.16b, v0.16b, v25.16b
    str     q0, [x7]
    b       L_gcm256_seal_finish

L_gcm256_seal_epilogue_no_j0:
    GHASH_LOAD_PAIR16 x10, 224, x1,   0, 256
    PMUL_PAIR_INIT16
    GHASH_LOAD_PAIR16 x10, 192, x1,  32, 272
    PMUL_PAIR_ADD16
    GHASH_LOAD_PAIR16 x10, 160, x1,  64, 288
    PMUL_PAIR_ADD16
    GHASH_LOAD_PAIR16 x10, 128, x1,  96, 304
    PMUL_PAIR_ADD16
    GHASH_LOAD_PAIR16 x10,  96, x1, 128, 320
    PMUL_PAIR_ADD16
    GHASH_LOAD_PAIR16 x10,  64, x1, 160, 336
    PMUL_PAIR_ADD16
    GHASH_LOAD_PAIR16 x10,  32, x1, 192, 352
    PMUL_PAIR_ADD16
    GHASH_LOAD_PAIR16_LAST x10, x1, 224, 368
    PMUL_PAIR_ADD16
    GHASH_REDUCE16_PART1
    GHASH_REDUCE16_PART2

L_gcm256_seal_finish:
    sub     w12, w11, #1
    rev     w12, w12
    ins     v20.s[3], w12
    str     q20, [x2]
    str     q16, [x3]
    SCRUB_CALLER_NEON
    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
L_gcm256_seal_ret:
    ret

// =============================================================================
// 5. void fsus_aes128_gcm_seal_16way_arm64(const uint8_t* rk,
//        const uint8_t* hp16_hxp8, uint8_t ctr_be_inout[16], uint8_t y_inout[16],
//        const uint8_t* src, uint8_t* dst, size_t n_chunks_256, uint8_t* ej0_inout)
// =============================================================================
    .p2align 6
    .globl SYM(fsus_aes128_gcm_seal_16way_arm64)
SYM(fsus_aes128_gcm_seal_16way_arm64):
    cbz     x6, L_gcm128_seal_ret
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    load_sym_addr x9, L_gcm_inc_consts
    ldp     q21, q22, [x9, #0]
    ldr     q23, [x9, #32]
    ldr     q20, [x2]
    ldr     w11, [x2, #12]
    rev     w11, w11
    add     w11, w11, #1
    rev     w12, w11
    ins     v20.s[3], w12
    ldr     q16, [x3]

    // Prologue: 10 rounds (R0..R8 fused + R9 final)
    GCM_GEN_CTRS16
    ldp     q24, q25, [x0, #0]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldp     q24, q25, [x0, #32]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldp     q24, q25, [x0, #64]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldp     q24, q25, [x0, #96]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    ldr     q24, [x0, #128]
    AES_FUSED_ROUND16 v24
    AES_FINAL16_XOR_STORE x0, 144, x4, x5
    mov     x10, x5
    add     x4, x4, #256
    add     x5, x5, #256
    subs    x6, x6, #1
    b.eq    L_gcm128_seal_epilogue

    .p2align 4
L_gcm128_seal_loop:
    GCM_GEN_CTRS16
    ldr     q24, [x0, #0]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x10, 224, x1, 0, 256
    PMUL_PAIR_INIT16

    ldr     q24, [x0, #16]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x10, 192, x1, 32, 272
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #32]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x10, 160, x1, 64, 288
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #48]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x10, 128, x1, 96, 304
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #64]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x10, 96, x1, 128, 320
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #80]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x10, 64, x1, 160, 336
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #96]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x10, 32, x1, 192, 352
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #112]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16_LAST x10, x1, 224, 368
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #128]
    AES_FUSED_ROUND16 v24
    GHASH_REDUCE16_PART1
    GHASH_REDUCE16_PART2

    AES_FINAL16_XOR_STORE x0, 144, x4, x5
    mov     x10, x5
    add     x4, x4, #256
    add     x5, x5, #256
    subs    x6, x6, #1
    b.ne    L_gcm128_seal_loop

L_gcm128_seal_epilogue:
    cbz     x7, L_gcm128_seal_epilogue_no_j0
    ldr     q0, [x7]
    ldr     q24, [x0, #0]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16 x10, 224, x1, 0, 256
    PMUL_PAIR_INIT16

    ldr     q24, [x0, #16]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16 x10, 192, x1, 32, 272
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #32]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16 x10, 160, x1, 64, 288
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #48]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16 x10, 128, x1, 96, 304
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #64]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16 x10, 96, x1, 128, 320
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #80]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16 x10, 64, x1, 160, 336
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #96]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16 x10, 32, x1, 192, 352
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #112]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_LOAD_PAIR16_LAST x10, x1, 224, 368
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #128]
    aese    v0.16b, v24.16b
    aesmc   v0.16b, v0.16b
    GHASH_REDUCE16_PART1
    GHASH_REDUCE16_PART2

    ldp     q24, q25, [x0, #144]
    aese    v0.16b, v24.16b
    eor     v0.16b, v0.16b, v25.16b
    str     q0, [x7]
    b       L_gcm128_seal_finish

L_gcm128_seal_epilogue_no_j0:
    GHASH_LOAD_PAIR16 x10, 224, x1,   0, 256
    PMUL_PAIR_INIT16
    GHASH_LOAD_PAIR16 x10, 192, x1,  32, 272
    PMUL_PAIR_ADD16
    GHASH_LOAD_PAIR16 x10, 160, x1,  64, 288
    PMUL_PAIR_ADD16
    GHASH_LOAD_PAIR16 x10, 128, x1,  96, 304
    PMUL_PAIR_ADD16
    GHASH_LOAD_PAIR16 x10,  96, x1, 128, 320
    PMUL_PAIR_ADD16
    GHASH_LOAD_PAIR16 x10,  64, x1, 160, 336
    PMUL_PAIR_ADD16
    GHASH_LOAD_PAIR16 x10,  32, x1, 192, 352
    PMUL_PAIR_ADD16
    GHASH_LOAD_PAIR16_LAST x10, x1, 224, 368
    PMUL_PAIR_ADD16
    GHASH_REDUCE16_PART1
    GHASH_REDUCE16_PART2

L_gcm128_seal_finish:
    sub     w12, w11, #1
    rev     w12, w12
    ins     v20.s[3], w12
    str     q20, [x2]
    str     q16, [x3]
    SCRUB_CALLER_NEON
    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
L_gcm128_seal_ret:
    ret

// =============================================================================
// 6. void fsus_aes256_gcm_open_16way_arm64(const uint8_t* rk,
//        const uint8_t* hp16_hxp8, uint8_t ctr_be_inout[16], uint8_t y_inout[16],
//        const uint8_t* src, uint8_t* dst, size_t n_chunks_256)
//    Safe for both disjoint and in-place (src == dst): reads all 16 src blocks
//    into GHASH during R0..R7 before writing plaintext to dst in AES_FINAL16.
// =============================================================================
    .p2align 6
    .globl SYM(fsus_aes256_gcm_open_16way_arm64)
SYM(fsus_aes256_gcm_open_16way_arm64):
    cbz     x6, L_gcm256_open_ret
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    load_sym_addr x9, L_gcm_inc_consts
    ldp     q21, q22, [x9, #0]
    ldr     q23, [x9, #32]
    ldr     q20, [x2]
    ldr     w11, [x2, #12]
    rev     w11, w11
    add     w11, w11, #1
    rev     w12, w11
    ins     v20.s[3], w12
    ldr     q16, [x3]

    .p2align 4
L_gcm256_open_loop:
    GCM_GEN_CTRS16
    ldr     q24, [x0, #0]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x4, 224, x1, 0, 256
    PMUL_PAIR_INIT16

    ldr     q24, [x0, #16]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x4, 192, x1, 32, 272
    PMUL_PAIR_ADD16

    ldp     q24, q25, [x0, #32]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    GHASH_LOAD_PAIR16 x4, 160, x1, 64, 288
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #64]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x4, 128, x1, 96, 304
    PMUL_PAIR_ADD16

    ldp     q24, q25, [x0, #80]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    GHASH_LOAD_PAIR16 x4, 96, x1, 128, 320
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #112]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x4, 64, x1, 160, 336
    PMUL_PAIR_ADD16

    ldp     q24, q25, [x0, #128]
    AES_FUSED_ROUND16 v24
    AES_FUSED_ROUND16 v25
    GHASH_LOAD_PAIR16 x4, 32, x1, 192, 352
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #160]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16_LAST x4, x1, 224, 368
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #176]
    AES_FUSED_ROUND16 v24
    GHASH_REDUCE16_PART1

    ldr     q24, [x0, #192]
    AES_FUSED_ROUND16 v24
    GHASH_REDUCE16_PART2

    AES_FINAL16_XOR_STORE x0, 208, x4, x5
    add     x4, x4, #256
    add     x5, x5, #256
    subs    x6, x6, #1
    b.ne    L_gcm256_open_loop

    sub     w12, w11, #1
    rev     w12, w12
    ins     v20.s[3], w12
    str     q20, [x2]
    str     q16, [x3]
    SCRUB_CALLER_NEON
    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
L_gcm256_open_ret:
    ret

// =============================================================================
// 7. void fsus_aes128_gcm_open_16way_arm64(const uint8_t* rk,
//        const uint8_t* hp16_hxp8, uint8_t ctr_be_inout[16], uint8_t y_inout[16],
//        const uint8_t* src, uint8_t* dst, size_t n_chunks_256)
// =============================================================================
    .p2align 6
    .globl SYM(fsus_aes128_gcm_open_16way_arm64)
SYM(fsus_aes128_gcm_open_16way_arm64):
    cbz     x6, L_gcm128_open_ret
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    load_sym_addr x9, L_gcm_inc_consts
    ldp     q21, q22, [x9, #0]
    ldr     q23, [x9, #32]
    ldr     q20, [x2]
    ldr     w11, [x2, #12]
    rev     w11, w11
    add     w11, w11, #1
    rev     w12, w11
    ins     v20.s[3], w12
    ldr     q16, [x3]

    .p2align 4
L_gcm128_open_loop:
    GCM_GEN_CTRS16
    ldr     q24, [x0, #0]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x4, 224, x1, 0, 256
    PMUL_PAIR_INIT16

    ldr     q24, [x0, #16]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x4, 192, x1, 32, 272
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #32]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x4, 160, x1, 64, 288
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #48]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x4, 128, x1, 96, 304
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #64]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x4, 96, x1, 128, 320
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #80]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x4, 64, x1, 160, 336
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #96]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16 x4, 32, x1, 192, 352
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #112]
    AES_FUSED_ROUND16 v24
    GHASH_LOAD_PAIR16_LAST x4, x1, 224, 368
    PMUL_PAIR_ADD16

    ldr     q24, [x0, #128]
    AES_FUSED_ROUND16 v24
    GHASH_REDUCE16_PART1
    GHASH_REDUCE16_PART2

    AES_FINAL16_XOR_STORE x0, 144, x4, x5
    add     x4, x4, #256
    add     x5, x5, #256
    subs    x6, x6, #1
    b.ne    L_gcm128_open_loop

    sub     w12, w11, #1
    rev     w12, w12
    ins     v20.s[3], w12
    str     q20, [x2]
    str     q16, [x3]
    SCRUB_CALLER_NEON
    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
L_gcm128_open_ret:
    ret

// =============================================================================
// Read-Only Vector Constants (16-byte aligned)
// =============================================================================
#if defined(__APPLE__)
    .section __TEXT,__const
#else
    .section .rodata
#endif
    .p2align 4
L_siv_inc_consts:
    .word   1, 0, 0, 0                     // +0:  LE32 inc1
    .word   4, 0, 0, 0                     // +16: LE32 inc4
    .word   8, 0, 0, 0                     // +32: LE32 inc8
L_polyval_kpoly:
    .quad   0xC200000000000000, 0xC200000000000000 // +48: POLYVAL reduction poly

    .p2align 4
L_gcm_inc_consts:
    .byte   0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,1     // +0:  BE byte15 +1
    .byte   0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,4     // +16: BE byte15 +4
    .byte   0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,8     // +32: BE byte15 +8
    .quad   0x87, 0x87                             // +48: GHASH reduction poly
    .word   0, 0, 0, 1                             // +64: LE32 lane-3 +1 (slow path)
    .word   0, 0, 0, 4                             // +80: LE32 lane-3 +4 (slow path)
    .word   0, 0, 0, 8                             // +96: LE32 lane-3 +8 (slow path)

#if defined(__ELF__)
    .section .note.GNU-stack,"",%progbits
#endif
#endif // __aarch64__
