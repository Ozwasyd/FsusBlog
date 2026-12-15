// =============================================================================
// FsusBlogV3 — ARM64 Constant-Time SafeGCD + Zero-Spill NIST P-256 Curve ASM
//   - fsus_safegcd_divsteps62_arm64: 62-step branchless Bernstein-Yang divsteps
//   - fsus_p256_jac_dbl_n_arm64:     zero-spill Half-Z multi-doubling (4M + 4S)
//   - fsus_p256_jac_madd_arm64:      zero-spill 8M + 3S mixed addition (verify)
//   - fsus_p256_shamir_loop_arm64:   single-frame Shamir wNAF double scalar loop
//   - fsus_p256_jac_madd_ct_arm64:   zero-spill 100% CT 8M + 3S mixed addition
//   - Strictly avoids x18 (Apple Darwin platform register).
// =============================================================================

#if defined(__aarch64__)

#if defined(__APPLE__)
#define SYM(name) _##name
#else
#define SYM(name) name
#endif

    .text

// =============================================================================
// 1. Constant-Time 62-Step Bernstein-Yang SafeGCD Inner Loop (100% Leaf, 0 Spills)
// int64_t fsus_safegcd_divsteps62_arm64(
//     int64_t zeta, uint64_t f0, uint64_t g0, int64_t out_uvqr[4])
//   x0 = zeta (-delta), x1 = f0, x2 = g0, x3 = out_uvqr
//   Returns updated zeta in x0; stores {u, v, q, r} to out_uvqr[0..3].
// =============================================================================
    .p2align 4
    .globl SYM(fsus_safegcd_divsteps62_arm64)
SYM(fsus_safegcd_divsteps62_arm64):
    mov     x4, #1                  // u = 1
    mov     x5, #0                  // v = 0
    mov     x6, #0                  // q = 0
    mov     x7, #1                  // r = 1
    mov     w8, #62

    .p2align 4
L_divsteps62_loop:
    sbfx    x12, x2, #0, #1         // c2 = -(g & 1): -1 if g odd, 0 if g even
    tst     x2,  #1                 // ne iff g odd
    ccmp    x0,  #0, #0, ne         // lt iff (g odd && zeta < 0), i.e., swap!
    neg     x9,  x1                 // -f
    neg     x10, x4                 // -u
    neg     x11, x5                 // -v
    csel    x13, x9,  x2, lt        // g1 = swap ? -f : g
    csel    x1,  x2,  x1, lt        // f  = swap ?  g : f
    csel    x14, x10, x6, lt        // q1 = swap ? -u : q
    csel    x4,  x6,  x4, lt        // u  = swap ?  q : u
    csel    x15, x11, x7, lt        // r1 = swap ? -v : r
    csel    x5,  x7,  x5, lt        // v  = swap ?  r : v
    mvn     x16, x0                 // ~zeta = -1 - zeta
    sub     x17, x0,  #1            // zeta - 1
    csel    x0,  x16, x17, lt       // zeta = swap ? (~zeta) : (zeta - 1)
    and     x9,  x1,  x12           // c2 & f
    add     x2,  x13, x9            // g1 + (c2 & f)
    lsr     x2,  x2,  #1            // g = (g1 + (c2 & f)) >> 1
    and     x10, x4,  x12           // c2 & u
    add     x6,  x14, x10           // q = q1 + (c2 & u)
    and     x11, x5,  x12           // c2 & v
    add     x7,  x15, x11           // r = r1 + (c2 & v)
    lsl     x4,  x4,  #1            // u <<= 1
    lsl     x5,  x5,  #1            // v <<= 1
    subs    w8,  w8,  #1
    b.ne    L_divsteps62_loop

    stp     x4, x5, [x3, #0]
    stp     x6, x7, [x3, #16]
    ret

// =============================================================================
// 1b. Public-Input Variable-Time Jump-Divsteps62 (Exact Bit-Identical to CT)
//     Collapses runs of k = min(rem, ctz(g)) even steps in 5 ALU ops with ZERO
//     50/50 branches (~2x fewer iterations for ECDSA/Ed25519 verify inversions!).
//     PUBLIC INPUTS ONLY — NEVER call on secret keys or nonces!
// =============================================================================
    .p2align 4
    .globl SYM(fsus_safegcd_divsteps62_vt_arm64)
SYM(fsus_safegcd_divsteps62_vt_arm64):
    mov     x4, #1                  // u = 1
    mov     x5, #0                  // v = 0
    mov     x6, #0                  // q = 0
    mov     x7, #1                  // r = 1
    mov     x8, #62                 // rem = 62

    .p2align 4
L_divsteps62_vt_loop:
    rbit    x9,  x2
    clz     x9,  x9                 // ctz(g): 0 if odd, 1..63 if even & nz, 64 if 0
    cmp     x9,  x8
    csel    x9,  x8, x9, hi         // k = min(ctz(g), rem) in [0..62]
    sub     x0,  x0, x9             // zeta -= k
    lsr     x2,  x2, x9             // g >>= k
    lsl     x4,  x4, x9             // u <<= k
    lsl     x5,  x5, x9             // v <<= k
    subs    x8,  x8, x9             // rem -= k
    b.eq    L_divsteps62_vt_done

    // g is guaranteed odd and rem >= 1; branchless swap iff zeta < 0
    cmp     x0,  #0
    neg     x9,  x1                 // -f
    neg     x10, x4                 // -u
    neg     x11, x5                 // -v
    csel    x13, x9,  x2, lt        // g1 = swap ? -f : g
    csel    x1,  x2,  x1, lt        // f  = swap ?  g : f
    csel    x14, x10, x6, lt        // q1 = swap ? -u : q
    csel    x4,  x6,  x4, lt        // u  = swap ?  q : u
    csel    x15, x11, x7, lt        // r1 = swap ? -v : r
    csel    x5,  x7,  x5, lt        // v  = swap ?  r : v
    mvn     x16, x0                 // ~zeta = -1 - zeta
    sub     x17, x0,  #1            // zeta - 1
    csel    x0,  x16, x17, lt       // zeta = swap ? (~zeta) : (zeta - 1)
    add     x2,  x13, x1            // g1 + f (guaranteed even)
    lsr     x2,  x2,  #1            // g = (g1 + f) >> 1
    add     x6,  x14, x4            // q = q1 + u
    add     x7,  x15, x5            // r = r1 + v
    lsl     x4,  x4,  #1            // u <<= 1
    lsl     x5,  x5,  #1            // v <<= 1
    subs    x8,  x8,  #1
    b.ne    L_divsteps62_vt_loop

L_divsteps62_vt_done:
    stp     x4, x5, [x3, #0]
    stp     x6, x7, [x3, #16]
    ret

// =============================================================================
// 2. Internal Zero-Spill Register-ABI NIST P-256 Montgomery Field Subroutines
//    Permanent constants held by callers:
//      x27 = kP256P[1] = 0x00000000FFFFFFFF
//      x28 = kP256P[3] = 0xFFFFFFFF00000001
//    Preserved across calls: x21..x29, sp (clobbers x0..x3, x12..x17, x19, x20)
// =============================================================================

.macro P256_LOAD_P_CONSTS
    mov     w27, #0xFFFFFFFF        // x27 = 0x00000000FFFFFFFF
    mov     x28, #-0xFFFFFFFF       // x28 = 0xFFFFFFFF00000001
.endm

// (x4..x7) = (x4..x7) + (x8..x11) mod P
.macro P256_ADD_REGS
    adds    x4,  x4,  x8
    adcs    x5,  x5,  x9
    adcs    x6,  x6,  x10
    adcs    x7,  x7,  x11
    adc     x0,  xzr, xzr
    adds    x1,  x4,  #1
    sbcs    x2,  x5,  x27
    sbcs    x3,  x6,  xzr
    sbcs    x12, x7,  x28
    sbcs    xzr, x0,  xzr
    csel    x4,  x1,  x4,  cs
    csel    x5,  x2,  x5,  cs
    csel    x6,  x3,  x6,  cs
    csel    x7,  x12, x7,  cs
.endm

// (x4..x7) = 2 * (x4..x7) mod P
.macro P256_DBL_REGS
    adds    x4,  x4,  x4
    adcs    x5,  x5,  x5
    adcs    x6,  x6,  x6
    adcs    x7,  x7,  x7
    adc     x0,  xzr, xzr
    adds    x1,  x4,  #1
    sbcs    x2,  x5,  x27
    sbcs    x3,  x6,  xzr
    sbcs    x12, x7,  x28
    sbcs    xzr, x0,  xzr
    csel    x4,  x1,  x4,  cs
    csel    x5,  x2,  x5,  cs
    csel    x6,  x3,  x6,  cs
    csel    x7,  x12, x7,  cs
.endm

// (x4..x7) = (x4..x7) - (x8..x11) mod P
.macro P256_SUB_REGS
    subs    x4,  x4,  x8
    sbcs    x5,  x5,  x9
    sbcs    x6,  x6,  x10
    sbcs    x7,  x7,  x11
    sbc     x0,  xzr, xzr
    and     x1,  x27, x0
    and     x2,  x28, x0
    adds    x4,  x4,  x0
    adcs    x5,  x5,  x1
    adcs    x6,  x6,  xzr
    adc     x7,  x7,  x2
.endm

// (x8..x11) = (x4..x7) / 2 mod P (branchless, preserves x4..x7; clobbers x0..x3)
.macro P256_HALVE_REGS_TO_8_11
    sbfx    x0,  x4,  #0, #1        // x0 = -(x4 & 1): -1 if odd, 0 if even
    and     x1,  x27, x0            // p1 & mask
    and     x2,  x28, x0            // p3 & mask
    adds    x8,  x4,  x0            // + (p0 & mask) since p0 == -1
    adcs    x9,  x5,  x1
    adcs    x10, x6,  xzr
    adcs    x11, x7,  x2
    adc     x3,  xzr, xzr
    extr    x8,  x9,  x8,  #1
    extr    x9,  x10, x9,  #1
    extr    x10, x11, x10, #1
    extr    x11, x3,  x11, #1
.endm

// (x4..x7) = - (x4..x7) mod P (branchless, returns 0 if input == 0)
.macro P256_NEG_REGS
    subs    x4,  xzr, x4
    sbcs    x5,  xzr, x5
    sbcs    x6,  xzr, x6
    sbcs    x7,  xzr, x7
    sbc     x0,  xzr, xzr
    and     x1,  x27, x0
    and     x2,  x28, x0
    adds    x4,  x4,  x0
    adcs    x5,  x5,  x1
    adcs    x6,  x6,  xzr
    adc     x7,  x7,  x2
.endm

// Internal: (x4..x7) = mont_mul(x4..x7, x8..x11) mod P
// 100% Constant-Time Interleaved SOS P-256 Montgomery Multiplication:
//   Interleaves mul/umulh pairs within rows to saturate Firestorm multiply pipes
//   without adding CIOS carry-flag serialization, then falls into shift-only reduction!
//   Preserves x8..x11, x21..x29, sp; zero secret branches.
    .p2align 4
L_p256_mul_regs:
    // Row 0: a0 * b[0..3] -> t0..t4 (x12..x16)
    mul     x12, x4,  x8
    umulh   x0,  x4,  x8
    mul     x13, x4,  x9
    umulh   x1,  x4,  x9
    mul     x14, x4,  x10
    umulh   x2,  x4,  x10
    mul     x15, x4,  x11
    umulh   x16, x4,  x11
    adds    x13, x13, x0
    adcs    x14, x14, x1
    adcs    x15, x15, x2
    adc     x16, x16, xzr

    // Row 1: + a1 * b[0..3] -> t1..t5 (x13..x17)
    mul     x0,  x5,  x8
    umulh   x19, x5,  x8
    mul     x1,  x5,  x9
    umulh   x20, x5,  x9
    mul     x2,  x5,  x10
    umulh   x4,  x5,  x10           // x4 (a0) is dead!
    mul     x3,  x5,  x11
    adds    x13, x13, x0
    adcs    x14, x14, x1
    adcs    x15, x15, x2
    adcs    x16, x16, x3
    adc     x17, xzr, xzr
    umulh   x3,  x5,  x11
    adds    x14, x14, x19
    adcs    x15, x15, x20
    adcs    x16, x16, x4
    adc     x17, x17, x3

    // Row 2: + a2 * b[0..3] -> t2..t6 (x14..x17, x19)
    mul     x0,  x6,  x8
    umulh   x4,  x6,  x8
    mul     x1,  x6,  x9
    umulh   x5,  x6,  x9            // x5 (a1) is dead!
    mul     x2,  x6,  x10
    umulh   x20, x6,  x10
    mul     x3,  x6,  x11
    adds    x14, x14, x0
    adcs    x15, x15, x1
    adcs    x16, x16, x2
    adcs    x17, x17, x3
    adc     x19, xzr, xzr
    umulh   x3,  x6,  x11
    adds    x15, x15, x4
    adcs    x16, x16, x5
    adcs    x17, x17, x20
    adc     x19, x19, x3

    // Row 3: + a3 * b[0..3] -> t3..t7 (x15..x17, x19, x20)
    mul     x0,  x7,  x8
    umulh   x4,  x7,  x8
    mul     x1,  x7,  x9
    umulh   x5,  x7,  x9
    mul     x2,  x7,  x10
    umulh   x6,  x7,  x10           // x6 (a2) is dead!
    mul     x3,  x7,  x11
    adds    x15, x15, x0
    adcs    x16, x16, x1
    adcs    x17, x17, x2
    adcs    x19, x19, x3
    adc     x20, xzr, xzr
    umulh   x3,  x7,  x11
    lsl     x0,  x12, #32           // Overlap Round 0 shifts with Row 3 hi-adds!
    lsr     x1,  x12, #32
    adds    x16, x16, x4
    adcs    x17, x17, x5
    adcs    x19, x19, x6
    adc     x20, x20, x3

    // Shared 4-round shift-only P-256 Montgomery reduction (x0 = x12<<32, x1 = x12>>32 precomputed!)
L_p256_mont_red_regs_r0pre:
    // Round 0 (x12)
    subs    x2,  x12, x0
    sbc     x3,  x12, x1
    adds    x13, x13, x0
    adcs    x14, x14, x1
    adcs    x15, x15, x2
    adc     x12, x3,  xzr
    // Round 1 (x13)
    lsl     x0,  x13, #32
    lsr     x1,  x13, #32
    subs    x2,  x13, x0
    sbc     x3,  x13, x1
    adds    x14, x14, x0
    adcs    x15, x15, x1
    adcs    x12, x12, x2
    adc     x13, x3,  xzr
    // Round 2 (x14)
    lsl     x0,  x14, #32
    lsr     x1,  x14, #32
    subs    x2,  x14, x0
    sbc     x3,  x14, x1
    adds    x15, x15, x0
    adcs    x12, x12, x1
    adcs    x13, x13, x2
    adc     x14, x3,  xzr
    // Round 3 (x15)
    lsl     x0,  x15, #32
    lsr     x1,  x15, #32
    subs    x2,  x15, x0
    sbc     x3,  x15, x1
    adds    x12, x12, x0
    adcs    x13, x13, x1
    adcs    x14, x14, x2
    adc     x15, x3,  xzr

    // Add upper 256 bits (x16, x17, x19, x20) + branchless conditional sub P -> (x4..x7)
    adds    x4,  x12, x16
    adcs    x5,  x13, x17
    adcs    x6,  x14, x19
    adcs    x7,  x15, x20
    adc     x0,  xzr, xzr
    adds    x1,  x4,  #1
    sbcs    x2,  x5,  x27
    sbcs    x3,  x6,  xzr
    sbcs    x12, x7,  x28
    sbcs    xzr, x0,  xzr
    csel    x4,  x1,  x4,  cs
    csel    x5,  x2,  x5,  cs
    csel    x6,  x3,  x6,  cs
    csel    x7,  x12, x7,  cs
    ret

// Internal: (x4..x7) = mont_sqr(x4..x7) mod P (10-mul symmetric squaring; preserves x8..x11 too!)
// 100% Constant-Time, interleaves mul/umulh and overlaps Round 0 reduction setup with diagonals!
    .p2align 4
L_p256_sqr_regs:
    mul     x13, x4,  x5            // lo(a0*a1) -> t1
    umulh   x2,  x4,  x5
    mul     x0,  x4,  x6
    umulh   x1,  x4,  x6
    adds    x14, x0,  x2            // t2
    mul     x0,  x4,  x7
    umulh   x2,  x4,  x7
    adcs    x15, x0,  x1            // t3
    adc     x16, x2,  xzr           // t4

    mul     x0,  x5,  x6
    umulh   x2,  x5,  x6
    mul     x1,  x5,  x7
    umulh   x3,  x5,  x7
    adds    x15, x15, x0
    adcs    x16, x16, x1
    adc     x17, xzr, xzr           // t5
    mul     x0,  x6,  x7
    umulh   x1,  x6,  x7
    adds    x16, x16, x2
    adcs    x17, x17, x3
    adc     x19, xzr, xzr
    adds    x17, x17, x0
    adc     x19, x19, x1            // t6

    adds    x13, x13, x13
    adcs    x14, x14, x14
    adcs    x15, x15, x15
    adcs    x16, x16, x16
    adcs    x17, x17, x17
    adcs    x19, x19, x19
    adc     x20, xzr, xzr           // t7

    // Diagonals a[0..3]^2 + overlapped Round 0 (x0 = t0<<32, x1 = t0>>32) setup!
    mul     x12, x4,  x4            // t0
    umulh   x0,  x4,  x4
    mul     x1,  x5,  x5
    umulh   x2,  x5,  x5
    adds    x13, x13, x0
    adcs    x14, x14, x1
    mul     x0,  x6,  x6
    umulh   x1,  x6,  x6
    adcs    x15, x15, x2
    adcs    x16, x16, x0
    mul     x2,  x7,  x7
    umulh   x3,  x7,  x7
    adcs    x17, x17, x1
    adcs    x19, x19, x2
    adc     x20, x20, x3
    lsl     x0,  x12, #32
    lsr     x1,  x12, #32
    b       L_p256_mont_red_regs_r0pre

// =============================================================================
// 3. Shared Internal Point Ops (Preserve x21..x28, sp; Scratch at [sp, #0..231])
//    Callers hold: x21 = R[12], x27 = p1, x28 = p3, and >= 240 B scratch at sp.
// =============================================================================
    .equ SCR_0,     0               // 32 B (dbl: delta; madd: z1z1)
    .equ SCR_1,     32              // 32 B (dbl: gamma; madd: h)
    .equ SCR_2,     64              // 32 B (dbl: S';    madd: r)
    .equ SCR_3,     96              // 32 B (dbl: M';    madd: hhh)
    .equ SCR_4,     128             // 32 B (madd: v)
    .equ SCR_5,     160             // 32 B (madd: qy -> hh)
    .equ SCR_QPTR,  192             // 8 B  (madd: Q pointer)
    .equ SCR_HF,    200             // 8 B  (madd: h_nonzero mask)
    .equ SCR_LR,    224             // 8 B  (saved x30)
    .equ FRAME_SZ,  336             // 240 B scratch + 96 B callee-save (x19..x28, x30)

// Internal Half-Z Jacobian doubling (4M + 4S for a = -3; 7 modular add/sub vs 15!):
//   delta = Z^2, gamma = Y^2, S' = X*gamma, Z3' = Y*Z
//   t = (X - delta)*(X + delta), M' = t + halve(t) = (3/2)*t
//   X3' = M'^2 - 2*S', Y3' = M'*(S' - X3') - gamma^2
    .p2align 4
L_p256_dbl_once:
    str     x30, [sp, #SCR_LR]

    // 1. delta = Z^2
    ldp     x4,  x5,  [x21, #64]
    ldp     x6,  x7,  [x21, #80]
    bl      L_p256_sqr_regs
    stp     x4,  x5,  [sp, #SCR_0]
    stp     x6,  x7,  [sp, #SCR_0 + 16]

    // 2. gamma = Y^2
    ldp     x4,  x5,  [x21, #32]
    ldp     x6,  x7,  [x21, #48]
    bl      L_p256_sqr_regs
    stp     x4,  x5,  [sp, #SCR_1]
    stp     x6,  x7,  [sp, #SCR_1 + 16]

    // 3. S' = X * gamma (gamma still in x4..x7!)
    ldp     x8,  x9,  [x21, #0]
    ldp     x10, x11, [x21, #16]
    bl      L_p256_mul_regs
    stp     x4,  x5,  [sp, #SCR_2]
    stp     x6,  x7,  [sp, #SCR_2 + 16]

    // 4. Z3' = Y * Z (compute before overwriting Y or Z!)
    ldp     x4,  x5,  [x21, #32]
    ldp     x6,  x7,  [x21, #48]
    ldp     x8,  x9,  [x21, #64]
    ldp     x10, x11, [x21, #80]
    bl      L_p256_mul_regs
    stp     x4,  x5,  [x21, #64]
    stp     x6,  x7,  [x21, #80]

    // 5. t = (X - delta) * (X + delta); M' = t + halve(t) (P256_SUB_REGS preserves delta in x8..x11!)
    ldp     x4,  x5,  [x21, #0]
    ldp     x6,  x7,  [x21, #16]
    ldp     x8,  x9,  [sp, #SCR_0]
    ldp     x10, x11, [sp, #SCR_0 + 16]
    P256_SUB_REGS                   // X - delta (x8..x11 still = delta!)
    stp     x4,  x5,  [sp, #SCR_3]
    stp     x6,  x7,  [sp, #SCR_3 + 16]
    ldp     x4,  x5,  [x21, #0]
    ldp     x6,  x7,  [x21, #16]
    P256_ADD_REGS                   // X + delta
    ldp     x8,  x9,  [sp, #SCR_3]
    ldp     x10, x11, [sp, #SCR_3 + 16]
    bl      L_p256_mul_regs         // t in x4..x7
    P256_HALVE_REGS_TO_8_11         // halve(t) in x8..x11
    P256_ADD_REGS                   // M' in x4..x7
    stp     x4,  x5,  [sp, #SCR_3]
    stp     x6,  x7,  [sp, #SCR_3 + 16]

    // 6. X3' = M'^2 - 2*S' (L_p256_sqr_regs preserves x8..x11!)
    ldp     x4,  x5,  [sp, #SCR_2]
    ldp     x6,  x7,  [sp, #SCR_2 + 16]
    P256_DBL_REGS                   // 2*S'
    mov     x8,  x4
    mov     x9,  x5
    mov     x10, x6
    mov     x11, x7
    ldp     x4,  x5,  [sp, #SCR_3]
    ldp     x6,  x7,  [sp, #SCR_3 + 16]
    bl      L_p256_sqr_regs         // M'^2 (x8..x11 = 2*S' intact!)
    P256_SUB_REGS                   // X3' in x4..x7
    stp     x4,  x5,  [x21, #0]
    stp     x6,  x7,  [x21, #16]

    // 7. Y3' = M' * (S' - X3') - gamma^2 (X3' still in x4..x7!)
    mov     x8,  x4
    mov     x9,  x5
    mov     x10, x6
    mov     x11, x7
    ldp     x4,  x5,  [sp, #SCR_2]
    ldp     x6,  x7,  [sp, #SCR_2 + 16]
    P256_SUB_REGS                   // S' - X3'
    ldp     x8,  x9,  [sp, #SCR_3]
    ldp     x10, x11, [sp, #SCR_3 + 16]
    bl      L_p256_mul_regs         // M' * (S' - X3')
    stp     x4,  x5,  [sp, #SCR_3]
    stp     x6,  x7,  [sp, #SCR_3 + 16]
    ldp     x4,  x5,  [sp, #SCR_1]
    ldp     x6,  x7,  [sp, #SCR_1 + 16]
    bl      L_p256_sqr_regs         // gamma^2
    mov     x8,  x4
    mov     x9,  x5
    mov     x10, x6
    mov     x11, x7
    ldp     x4,  x5,  [sp, #SCR_3]
    ldp     x6,  x7,  [sp, #SCR_3 + 16]
    P256_SUB_REGS                   // Y3'
    stp     x4,  x5,  [x21, #32]
    stp     x6,  x7,  [x21, #48]

    ldr     x30, [sp, #SCR_LR]
    ret

// Internal 8M + 3S public-input mixed addition R += (neg_y ? -Q : Q)
//   Inputs: x21 = R[12], x0 = Q[8], w1 = neg_y. Preserves x21..x28, sp.
//   madd-2004-hmv (Z3 = Z*h): eliminates 4 DBLs and (Z+h)^2 - z1z1 - hh (~90 fewer insns!).
    .p2align 4
L_p256_madd_internal:
    str     x0,  [sp, #SCR_QPTR]

    // Load Q.y and conditionally negate if neg_y != 0 (note: P256_NEG_REGS clobbers x0..x2)
    ldp     x4,  x5,  [x0, #32]
    ldp     x6,  x7,  [x0, #48]
    cbz     w1,  L_mi_qy_ready
    P256_NEG_REGS
L_mi_qy_ready:
    stp     x4,  x5,  [sp, #SCR_5]
    stp     x6,  x7,  [sp, #SCR_5 + 16]

    // Check if R.Z == 0 (R == infinity -> R = {Q.x, qy, OneMont})
    ldp     x4,  x5,  [x21, #64]
    ldp     x6,  x7,  [x21, #80]
    orr     x0,  x4,  x5
    orr     x1,  x6,  x7
    orr     x0,  x0,  x1
    cbnz    x0,  L_mi_not_inf

    ldr     x0,  [sp, #SCR_QPTR]
    ldp     x8,  x9,  [x0, #0]
    ldp     x10, x11, [x0, #16]
    stp     x8,  x9,  [x21, #0]
    stp     x10, x11, [x21, #16]
    ldp     x8,  x9,  [sp, #SCR_5]
    ldp     x10, x11, [sp, #SCR_5 + 16]
    stp     x8,  x9,  [x21, #32]
    stp     x10, x11, [x21, #48]
    mov     x8,  #1
    lsl     x9,  x27, #32           // 0xFFFFFFFF00000000
    mov     x10, #-1                // 0xFFFFFFFFFFFFFFFF
    sub     x11, x27, #1            // 0x00000000FFFFFFFE
    stp     x8,  x9,  [x21, #64]
    stp     x10, x11, [x21, #80]
    ret

L_mi_not_inf:
    str     x30, [sp, #SCR_LR]

    // 1. z1z1 = Z^2 (Z already in x4..x7!)
    bl      L_p256_sqr_regs
    stp     x4,  x5,  [sp, #SCR_0]
    stp     x6,  x7,  [sp, #SCR_0 + 16]

    // 2. u2 = Q.x * z1z1; h = u2 - R.X
    ldr     x0,  [sp, #SCR_QPTR]
    ldp     x8,  x9,  [x0, #0]
    ldp     x10, x11, [x0, #16]
    bl      L_p256_mul_regs
    ldp     x8,  x9,  [x21, #0]
    ldp     x10, x11, [x21, #16]
    P256_SUB_REGS                   // h in x4..x7
    stp     x4,  x5,  [sp, #SCR_1]
    stp     x6,  x7,  [sp, #SCR_1 + 16]
    orr     x0,  x4,  x5
    orr     x1,  x6,  x7
    orr     x0,  x0,  x1
    str     x0,  [sp, #SCR_HF]      // 0 iff h == 0

    // 3. s2 = qy * (R.Z * z1z1); r = s2 - R.Y
    ldp     x4,  x5,  [x21, #64]
    ldp     x6,  x7,  [x21, #80]
    ldp     x8,  x9,  [sp, #SCR_0]
    ldp     x10, x11, [sp, #SCR_0 + 16]
    bl      L_p256_mul_regs         // R.Z * z1z1
    ldp     x8,  x9,  [sp, #SCR_5]
    ldp     x10, x11, [sp, #SCR_5 + 16]
    bl      L_p256_mul_regs         // s2
    ldp     x8,  x9,  [x21, #32]
    ldp     x10, x11, [x21, #48]
    P256_SUB_REGS                   // r = s2 - R.Y in x4..x7

    ldr     x0,  [sp, #SCR_HF]
    cbz     x0,  L_mi_h_zero

    stp     x4,  x5,  [sp, #SCR_2]
    stp     x6,  x7,  [sp, #SCR_2 + 16]

    // 4. Z3 = R.Z * h (before overwriting R.Z!)
    ldp     x4,  x5,  [x21, #64]
    ldp     x6,  x7,  [x21, #80]
    ldp     x8,  x9,  [sp, #SCR_1]
    ldp     x10, x11, [sp, #SCR_1 + 16]
    bl      L_p256_mul_regs
    stp     x4,  x5,  [x21, #64]
    stp     x6,  x7,  [x21, #80]

    // 5. hh = h^2; hhh = h * hh; v = R.X * hh
    ldp     x4,  x5,  [sp, #SCR_1]
    ldp     x6,  x7,  [sp, #SCR_1 + 16]
    bl      L_p256_sqr_regs         // hh
    stp     x4,  x5,  [sp, #SCR_5]  // reuse SCR_5 slot for hh
    stp     x6,  x7,  [sp, #SCR_5 + 16]
    ldp     x8,  x9,  [sp, #SCR_1]
    ldp     x10, x11, [sp, #SCR_1 + 16]
    bl      L_p256_mul_regs         // hhh = h * hh
    stp     x4,  x5,  [sp, #SCR_3]
    stp     x6,  x7,  [sp, #SCR_3 + 16]

    ldp     x4,  x5,  [x21, #0]
    ldp     x6,  x7,  [x21, #16]
    ldp     x8,  x9,  [sp, #SCR_5]
    ldp     x10, x11, [sp, #SCR_5 + 16]
    bl      L_p256_mul_regs         // v = R.X * hh
    stp     x4,  x5,  [sp, #SCR_4]
    stp     x6,  x7,  [sp, #SCR_4 + 16]

    // 6. X3 = r^2 - 2*v - hhh (v still in x4..x7! L_p256_sqr_regs preserves x8..x11!)
    P256_DBL_REGS                   // 2*v
    mov     x8,  x4
    mov     x9,  x5
    mov     x10, x6
    mov     x11, x7
    ldp     x4,  x5,  [sp, #SCR_2]
    ldp     x6,  x7,  [sp, #SCR_2 + 16]
    bl      L_p256_sqr_regs         // r^2 (x8..x11 = 2*v intact!)
    P256_SUB_REGS                   // r^2 - 2*v
    ldp     x8,  x9,  [sp, #SCR_3]
    ldp     x10, x11, [sp, #SCR_3 + 16]
    P256_SUB_REGS                   // X3 in x4..x7
    stp     x4,  x5,  [x21, #0]
    stp     x6,  x7,  [x21, #16]

    // 7. Y3 = r * (v - X3) - R.Y * hhh (X3 still in x4..x7!)
    mov     x8,  x4
    mov     x9,  x5
    mov     x10, x6
    mov     x11, x7
    ldp     x4,  x5,  [sp, #SCR_4]
    ldp     x6,  x7,  [sp, #SCR_4 + 16]
    P256_SUB_REGS                   // v - X3
    ldp     x8,  x9,  [sp, #SCR_2]
    ldp     x10, x11, [sp, #SCR_2 + 16]
    bl      L_p256_mul_regs         // r * (v - X3)
    stp     x4,  x5,  [sp, #SCR_2]
    stp     x6,  x7,  [sp, #SCR_2 + 16]

    ldp     x4,  x5,  [x21, #32]
    ldp     x6,  x7,  [x21, #48]
    ldp     x8,  x9,  [sp, #SCR_3]
    ldp     x10, x11, [sp, #SCR_3 + 16]
    bl      L_p256_mul_regs         // R.Y * hhh
    mov     x8,  x4
    mov     x9,  x5
    mov     x10, x6
    mov     x11, x7
    ldp     x4,  x5,  [sp, #SCR_2]
    ldp     x6,  x7,  [sp, #SCR_2 + 16]
    P256_SUB_REGS                   // Y3
    stp     x4,  x5,  [x21, #32]
    stp     x6,  x7,  [x21, #48]

    ldr     x30, [sp, #SCR_LR]
    ret

L_mi_h_zero:
    orr     x0,  x4,  x5
    orr     x1,  x6,  x7
    orr     x0,  x0,  x1
    cbnz    x0,  L_mi_set_inf
    // R == Q -> tail-call Half-Z doubling!
    ldr     x30, [sp, #SCR_LR]
    b       L_p256_dbl_once

L_mi_set_inf:
    stp     xzr, xzr, [x21, #64]
    stp     xzr, xzr, [x21, #80]
    ldr     x30, [sp, #SCR_LR]
    ret

// =============================================================================
// 4. void fsus_p256_jac_dbl_n_arm64(uint64_t R[12], uint64_t count)
// =============================================================================
    .p2align 4
    .globl SYM(fsus_p256_jac_dbl_n_arm64)
SYM(fsus_p256_jac_dbl_n_arm64):
    cbz     x1,  L_p256_dbl_early_ret
    ldp     x4,  x5,  [x0, #64]
    ldp     x6,  x7,  [x0, #80]
    orr     x2,  x4,  x5
    orr     x3,  x6,  x7
    orr     x2,  x2,  x3
    cbz     x2,  L_p256_dbl_early_ret

    sub     sp,  sp,  #FRAME_SZ
    stp     x19, x20, [sp, #240]
    stp     x21, x22, [sp, #256]
    stp     x23, x24, [sp, #272]
    stp     x25, x26, [sp, #288]
    stp     x27, x28, [sp, #304]
    str     x30,      [sp, #320]

    mov     x21, x0                 // R
    mov     x22, x1                 // count
    P256_LOAD_P_CONSTS

    .p2align 4
L_p256_dbl_loop:
    bl      L_p256_dbl_once
    subs    x22, x22, #1
    b.ne    L_p256_dbl_loop

    ldr     x30,      [sp, #320]
    ldp     x27, x28, [sp, #304]
    ldp     x25, x26, [sp, #288]
    ldp     x23, x24, [sp, #272]
    ldp     x21, x22, [sp, #256]
    ldp     x19, x20, [sp, #240]
    add     sp,  sp,  #FRAME_SZ
L_p256_dbl_early_ret:
    ret

// =============================================================================
// 5. void fsus_p256_jac_madd_arm64(uint64_t R[12], const uint64_t Q[8], int neg_y)
// =============================================================================
    .p2align 4
    .globl SYM(fsus_p256_jac_madd_arm64)
SYM(fsus_p256_jac_madd_arm64):
    sub     sp,  sp,  #FRAME_SZ
    stp     x19, x20, [sp, #240]
    stp     x21, x22, [sp, #256]
    stp     x23, x24, [sp, #272]
    stp     x25, x26, [sp, #288]
    stp     x27, x28, [sp, #304]
    str     x30,      [sp, #320]

    mov     x21, x0                 // R
    mov     x0,  x1                 // Q
    mov     w1,  w2                 // neg_y
    P256_LOAD_P_CONSTS
    bl      L_p256_madd_internal

    ldr     x30,      [sp, #320]
    ldp     x27, x28, [sp, #304]
    ldp     x25, x26, [sp, #288]
    ldp     x23, x24, [sp, #272]
    ldp     x21, x22, [sp, #256]
    ldp     x19, x20, [sp, #240]
    add     sp,  sp,  #FRAME_SZ
    ret

// =============================================================================
// 6. void fsus_p256_shamir_loop_arm64(
//        uint64_t R[12], const int8_t* naf1, const int8_t* naf2,
//        int64_t top, const uint64_t* g_tbl, const uint64_t* q_aff)
//    Runs the entire 256-bit Shamir wNAF double scalar loop inside ONE ASM
//    frame (saves/restores callee regs and loads P constants ONCE instead of
//    136+ times per ECDSA verification!).
// =============================================================================
    .p2align 4
    .globl SYM(fsus_p256_shamir_loop_arm64)
SYM(fsus_p256_shamir_loop_arm64):
    tbnz    x3,  #63, L_shamir_early_ret
    sub     sp,  sp,  #FRAME_SZ
    stp     x19, x20, [sp, #240]
    stp     x21, x22, [sp, #256]
    stp     x23, x24, [sp, #272]
    stp     x25, x26, [sp, #288]
    stp     x27, x28, [sp, #304]
    str     x30,      [sp, #320]

    mov     x21, x0                 // R
    mov     x22, x3                 // i = top
    mov     x23, x1                 // naf1
    mov     x24, x2                 // naf2
    mov     x25, x4                 // g_tbl (stride 64 B)
    mov     x26, x5                 // q_aff (stride 64 B)
    P256_LOAD_P_CONSTS

    .p2align 4
L_shamir_step:
    ldrsb   w2,  [x23, x22]         // d1 = naf1[i]
    cbz     w2,  L_shamir_d2
    cmp     w2,  #0
    cneg    w3,  w2,  lt            // abs(d1)
    cset    w1,  lt                 // neg_y = (d1 < 0)
    lsr     w3,  w3,  #1            // idx = abs(d1) >> 1
    add     x0,  x25, x3, lsl #6    // &g_tbl[idx]
    bl      L_p256_madd_internal
L_shamir_d2:
    ldrsb   w2,  [x24, x22]         // d2 = naf2[i]
    cbz     w2,  L_shamir_next
    cmp     w2,  #0
    cneg    w3,  w2,  lt
    cset    w1,  lt
    lsr     w3,  w3,  #1
    add     x0,  x26, x3, lsl #6    // &q_aff[idx]
    bl      L_p256_madd_internal
L_shamir_next:
    subs    x22, x22, #1
    b.lt    L_shamir_done
    bl      L_p256_dbl_once
    b       L_shamir_step

L_shamir_done:
    ldr     x30,      [sp, #320]
    ldp     x27, x28, [sp, #304]
    ldp     x25, x26, [sp, #288]
    ldp     x23, x24, [sp, #272]
    ldp     x21, x22, [sp, #256]
    ldp     x19, x20, [sp, #240]
    add     sp,  sp,  #FRAME_SZ
L_shamir_early_ret:
    ret

// =============================================================================
// 7. void fsus_p256_jac_madd_ct_arm64(uint64_t R[12], const uint64_t Q[8], uint64_t nz)
//    100% Constant-Time 8M + 3S in-place mixed addition (requires R != +/-Q unless R == O).
//    Zero secret-dependent branches! When nz == 0, R is unchanged (branchless csel).
//    When R.Z == 0 and nz == 1, R becomes {Q.x, Q.y, OneMont} (branchless csel).
// =============================================================================
    .equ CT_Z1Z1, 0
    .equ CT_H,    32
    .equ CT_R,    64
    .equ CT_HHH,  96
    .equ CT_V,    128
    .equ CT_TMP,  160
    .equ CT_X3,   192
    .equ CT_Z3,   224
    .equ CT_SAVE, 256               // 96 B -> total 352 B

    .p2align 4
    .globl SYM(fsus_p256_jac_madd_ct_arm64)
SYM(fsus_p256_jac_madd_ct_arm64):
    sub     sp,  sp,  #352
    stp     x19, x20, [sp, #256]
    stp     x21, x22, [sp, #272]
    stp     x23, x24, [sp, #288]
    stp     x25, x26, [sp, #304]
    stp     x27, x28, [sp, #320]
    str     x30,      [sp, #336]

    mov     x23, x0                 // R
    mov     x24, x1                 // Q
    mov     x25, x2                 // nz (0 or 1)
    P256_LOAD_P_CONSTS

    // Compute p_inf = (R.Z == 0) in x26 (1 if R.Z == 0 else 0)
    ldp     x4,  x5,  [x23, #64]
    ldp     x6,  x7,  [x23, #80]
    orr     x0,  x4,  x5
    orr     x1,  x6,  x7
    orr     x0,  x0,  x1
    cmp     x0,  #0
    cset    x26, eq                 // x26 = 1 iff R.Z == 0

    // 1. z1z1 = Z^2
    bl      L_p256_sqr_regs
    stp     x4,  x5,  [sp, #CT_Z1Z1]
    stp     x6,  x7,  [sp, #CT_Z1Z1 + 16]

    // 2. u2 = Q.x * z1z1; h = u2 - R.X
    ldp     x8,  x9,  [x24, #0]
    ldp     x10, x11, [x24, #16]
    bl      L_p256_mul_regs
    ldp     x8,  x9,  [x23, #0]
    ldp     x10, x11, [x23, #16]
    P256_SUB_REGS
    stp     x4,  x5,  [sp, #CT_H]
    stp     x6,  x7,  [sp, #CT_H + 16]

    // 3. s2 = Q.y * (R.Z * z1z1); r = s2 - R.Y
    ldp     x4,  x5,  [x23, #64]
    ldp     x6,  x7,  [x23, #80]
    ldp     x8,  x9,  [sp, #CT_Z1Z1]
    ldp     x10, x11, [sp, #CT_Z1Z1 + 16]
    bl      L_p256_mul_regs
    ldp     x8,  x9,  [x24, #32]
    ldp     x10, x11, [x24, #48]
    bl      L_p256_mul_regs
    ldp     x8,  x9,  [x23, #32]
    ldp     x10, x11, [x23, #48]
    P256_SUB_REGS
    stp     x4,  x5,  [sp, #CT_R]
    stp     x6,  x7,  [sp, #CT_R + 16]

    // 4. Z3 = R.Z * h
    ldp     x4,  x5,  [x23, #64]
    ldp     x6,  x7,  [x23, #80]
    ldp     x8,  x9,  [sp, #CT_H]
    ldp     x10, x11, [sp, #CT_H + 16]
    bl      L_p256_mul_regs
    stp     x4,  x5,  [sp, #CT_Z3]
    stp     x6,  x7,  [sp, #CT_Z3 + 16]

    // 5. hh = h^2; hhh = h * hh; v = R.X * hh
    ldp     x4,  x5,  [sp, #CT_H]
    ldp     x6,  x7,  [sp, #CT_H + 16]
    bl      L_p256_sqr_regs
    stp     x4,  x5,  [sp, #CT_TMP]
    stp     x6,  x7,  [sp, #CT_TMP + 16]
    ldp     x8,  x9,  [sp, #CT_H]
    ldp     x10, x11, [sp, #CT_H + 16]
    bl      L_p256_mul_regs
    stp     x4,  x5,  [sp, #CT_HHH]
    stp     x6,  x7,  [sp, #CT_HHH + 16]

    ldp     x4,  x5,  [x23, #0]
    ldp     x6,  x7,  [x23, #16]
    ldp     x8,  x9,  [sp, #CT_TMP]
    ldp     x10, x11, [sp, #CT_TMP + 16]
    bl      L_p256_mul_regs
    stp     x4,  x5,  [sp, #CT_V]
    stp     x6,  x7,  [sp, #CT_V + 16]

    // 6. X3 = r^2 - 2*v - hhh (v still in x4..x7! L_p256_sqr_regs preserves x8..x11!)
    P256_DBL_REGS
    mov     x8,  x4
    mov     x9,  x5
    mov     x10, x6
    mov     x11, x7
    ldp     x4,  x5,  [sp, #CT_R]
    ldp     x6,  x7,  [sp, #CT_R + 16]
    bl      L_p256_sqr_regs
    P256_SUB_REGS
    ldp     x8,  x9,  [sp, #CT_HHH]
    ldp     x10, x11, [sp, #CT_HHH + 16]
    P256_SUB_REGS
    stp     x4,  x5,  [sp, #CT_X3]
    stp     x6,  x7,  [sp, #CT_X3 + 16]

    // 7. Y3 = r * (v - X3) - R.Y * hhh (X3 still in x4..x7!)
    mov     x8,  x4
    mov     x9,  x5
    mov     x10, x6
    mov     x11, x7
    ldp     x4,  x5,  [sp, #CT_V]
    ldp     x6,  x7,  [sp, #CT_V + 16]
    P256_SUB_REGS
    ldp     x8,  x9,  [sp, #CT_R]
    ldp     x10, x11, [sp, #CT_R + 16]
    bl      L_p256_mul_regs
    stp     x4,  x5,  [sp, #CT_R]
    stp     x6,  x7,  [sp, #CT_R + 16]

    ldp     x4,  x5,  [x23, #32]
    ldp     x6,  x7,  [x23, #48]
    ldp     x8,  x9,  [sp, #CT_HHH]
    ldp     x10, x11, [sp, #CT_HHH + 16]
    bl      L_p256_mul_regs
    mov     x8,  x4
    mov     x9,  x5
    mov     x10, x6
    mov     x11, x7
    ldp     x4,  x5,  [sp, #CT_R]
    ldp     x6,  x7,  [sp, #CT_R + 16]
    P256_SUB_REGS                   // Y3 in x4..x7

    // Branchless select: first (p_inf ? Q : added), then (nz ? res : R)
    // Y3 is in x4..x7
    ldp     x8,  x9,  [x24, #32]    // Q.y
    ldp     x10, x11, [x24, #48]
    cmp     x26, #0                 // ne iff p_inf
    csel    x4,  x8,  x4,  ne
    csel    x5,  x9,  x5,  ne
    csel    x6,  x10, x6,  ne
    csel    x7,  x11, x7,  ne
    ldp     x8,  x9,  [x23, #32]    // old R.Y
    ldp     x10, x11, [x23, #48]
    cmp     x25, #0                 // ne iff nz
    csel    x4,  x4,  x8,  ne
    csel    x5,  x5,  x9,  ne
    csel    x6,  x6,  x10, ne
    csel    x7,  x7,  x11, ne
    stp     x4,  x5,  [x23, #32]
    stp     x6,  x7,  [x23, #48]

    // X3
    ldp     x4,  x5,  [sp, #CT_X3]
    ldp     x6,  x7,  [sp, #CT_X3 + 16]
    ldp     x8,  x9,  [x24, #0]     // Q.x
    ldp     x10, x11, [x24, #16]
    cmp     x26, #0
    csel    x4,  x8,  x4,  ne
    csel    x5,  x9,  x5,  ne
    csel    x6,  x10, x6,  ne
    csel    x7,  x11, x7,  ne
    ldp     x8,  x9,  [x23, #0]     // old R.X
    ldp     x10, x11, [x23, #16]
    cmp     x25, #0
    csel    x4,  x4,  x8,  ne
    csel    x5,  x5,  x9,  ne
    csel    x6,  x6,  x10, ne
    csel    x7,  x7,  x11, ne
    stp     x4,  x5,  [x23, #0]
    stp     x6,  x7,  [x23, #16]

    // Z3 (OneMont = {1, x27<<32, -1, x27-1})
    ldp     x4,  x5,  [sp, #CT_Z3]
    ldp     x6,  x7,  [sp, #CT_Z3 + 16]
    mov     x8,  #1
    lsl     x9,  x27, #32
    mov     x10, #-1
    sub     x11, x27, #1
    cmp     x26, #0
    csel    x4,  x8,  x4,  ne
    csel    x5,  x9,  x5,  ne
    csel    x6,  x10, x6,  ne
    csel    x7,  x11, x7,  ne
    ldp     x8,  x9,  [x23, #64]    // old R.Z
    ldp     x10, x11, [x23, #80]
    cmp     x25, #0
    csel    x4,  x4,  x8,  ne
    csel    x5,  x5,  x9,  ne
    csel    x6,  x6,  x10, ne
    csel    x7,  x7,  x11, ne
    stp     x4,  x5,  [x23, #64]
    stp     x6,  x7,  [x23, #80]

    ldr     x30,      [sp, #336]
    ldp     x27, x28, [sp, #320]
    ldp     x25, x26, [sp, #304]
    ldp     x23, x24, [sp, #288]
    ldp     x21, x22, [sp, #272]
    ldp     x19, x20, [sp, #256]
    add     sp,  sp,  #352
    ret

#endif // __aarch64__

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
