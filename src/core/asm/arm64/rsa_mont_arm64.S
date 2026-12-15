// =============================================================================
// FsusBlogV3 — ARM64 Constant-Time 512-Bit & 1024-Bit Montgomery Mul / Sqr / SqrN
//   - Early-q pipelined zero-load deferred-carry 8-limb Montgomery reduction
//     (computes next round's q = (r1_mid + hi(q*m0)) * inv BEFORE hi_pass!)
//   - Pure-register 4x4 schoolbook + branchless CT subtractive Karatsuba 8x8
//     (48 umulh instead of 64 umulh, zero inner-loop memory accesses)
//   - 1-level CT subtractive Karatsuba 16-limb squaring (108 umulh vs 136)
//   - 2-level CT subtractive Karatsuba 16-limb multiply (144 umulh vs 256)
//   - 2-pass 8-limb block Montgomery reduction using Karatsuba Q*mod[8..15]
//     (224 umulh vs 256) with exact top carry tracking for all 0 <= a,b < mod < 2^1024
//   - Strictly avoids x18 (Apple Darwin platform register), 100% constant-time.
// =============================================================================

#if defined(__aarch64__)

#if defined(__APPLE__)
#define SYM(name) _##name
#else
#define SYM(name) name
#endif

    .text

// -----------------------------------------------------------------------------
// Macro: 1 round of early-q pipelined zero-load deferred-carry 8-limb Mont red
//   Modulus m0..m7 in x19..x26, inv = -m^-1 mod 2^64 in x3.
//   Input:  q_cur = r0 * inv mod 2^64, (r0..r7) < 2^512
//   Output: (r1..r7, r0) = ((r0..r7) + q_cur * M) / 2^64 < 2^512
//           if compute_next != 0: q_next = r1_new * inv mod 2^64 (ready early!)
//   Clobbers: x13..x17, x27, q_next, NZCV. Preserves x0, x2, x3, x19..x26, x28.
// -----------------------------------------------------------------------------
.macro MONT_RED8_STEP_P q_cur, q_next, compute_next, r0, r1, r2, r3, r4, r5, r6, r7
    mul     x13, \q_cur, x19
    mul     x14, \q_cur, x20
    umulh   x17, \q_cur, x19        // hi(q*m0) issued early to feed r1_final!
    mul     x15, \q_cur, x21
    mul     x16, \q_cur, x22
    adds    xzr, \r0, x13
    adcs    \r1, \r1, x14
    adcs    \r2, \r2, x15
    adcs    \r3, \r3, x16
    .if \compute_next
    add     x27, \r1, x17           // x27 = r1_final (does NOT touch NZCV!)
    .endif
    mul     x13, \q_cur, x23
    mul     x14, \q_cur, x24
    mul     x15, \q_cur, x25
    mul     x16, \q_cur, x26
    .if \compute_next
    mul     \q_next, x27, x3        // precompute next round's q in parallel!
    .endif
    adcs    \r4, \r4, x13
    adcs    \r5, \r5, x14
    adcs    \r6, \r6, x15
    adcs    \r7, \r7, x16
    adc     \r0, xzr, xzr
    umulh   x14, \q_cur, x20
    umulh   x15, \q_cur, x21
    umulh   x16, \q_cur, x22
    adds    \r1, \r1, x17
    adcs    \r2, \r2, x14
    adcs    \r3, \r3, x15
    adcs    \r4, \r4, x16
    umulh   x13, \q_cur, x23
    umulh   x14, \q_cur, x24
    umulh   x15, \q_cur, x25
    umulh   x16, \q_cur, x26
    adcs    \r5, \r5, x13
    adcs    \r6, \r6, x14
    adcs    \r7, \r7, x15
    adc     \r0, \r0, x16
.endm

// Variant that also stores q_cur to [sp, #qoff] for 1024-bit 2-pass block red.
.macro MONT_RED8_STEP_QP qoff, q_cur, q_next, compute_next, r0, r1, r2, r3, r4, r5, r6, r7
    str     \q_cur, [sp, #\qoff]
    MONT_RED8_STEP_P \q_cur, \q_next, \compute_next, \r0, \r1, \r2, \r3, \r4, \r5, \r6, \r7
.endm

// -----------------------------------------------------------------------------
// Macro: Pure-register 4x4 schoolbook multiply (16 mul + 16 umulh, 0 memory ops)
//   Inputs:  A[0..3] in (x19..x22), B[0..3] in (x23..x26)
//   Outputs: A*B[0..7] in (x4..x11)
//   Clobbers: x4..x11, x13..x16, NZCV. Preserves x0..x3, x12, x17, x19..x30.
// -----------------------------------------------------------------------------
.macro MUL4x4_REGS
    // Row 0: a0 * b[0..3] -> x4..x8
    mul     x4,  x19, x23
    mul     x5,  x19, x24
    mul     x6,  x19, x25
    mul     x7,  x19, x26
    umulh   x13, x19, x23
    umulh   x14, x19, x24
    umulh   x15, x19, x25
    umulh   x16, x19, x26
    adds    x5,  x5,  x13
    adcs    x6,  x6,  x14
    adcs    x7,  x7,  x15
    adc     x8,  x16, xzr

    // Row 1: + a1 * b[0..3] -> x5..x9
    mul     x13, x20, x23
    mul     x14, x20, x24
    mul     x15, x20, x25
    mul     x16, x20, x26
    adds    x5,  x5,  x13
    adcs    x6,  x6,  x14
    adcs    x7,  x7,  x15
    adcs    x8,  x8,  x16
    adc     x9,  xzr, xzr
    umulh   x13, x20, x23
    umulh   x14, x20, x24
    umulh   x15, x20, x25
    umulh   x16, x20, x26
    adds    x6,  x6,  x13
    adcs    x7,  x7,  x14
    adcs    x8,  x8,  x15
    adc     x9,  x9,  x16

    // Row 2: + a2 * b[0..3] -> x6..x10
    mul     x13, x21, x23
    mul     x14, x21, x24
    mul     x15, x21, x25
    mul     x16, x21, x26
    adds    x6,  x6,  x13
    adcs    x7,  x7,  x14
    adcs    x8,  x8,  x15
    adcs    x9,  x9,  x16
    adc     x10, xzr, xzr
    umulh   x13, x21, x23
    umulh   x14, x21, x24
    umulh   x15, x21, x25
    umulh   x16, x21, x26
    adds    x7,  x7,  x13
    adcs    x8,  x8,  x14
    adcs    x9,  x9,  x15
    adc     x10, x10, x16

    // Row 3: + a3 * b[0..3] -> x7..x11
    mul     x13, x22, x23
    mul     x14, x22, x24
    mul     x15, x22, x25
    mul     x16, x22, x26
    adds    x7,  x7,  x13
    adcs    x8,  x8,  x14
    adcs    x9,  x9,  x15
    adcs    x10, x10, x16
    adc     x11, xzr, xzr
    umulh   x13, x22, x23
    umulh   x14, x22, x24
    umulh   x15, x22, x25
    umulh   x16, x22, x26
    adds    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adc     x11, x11, x16
.endm

// -----------------------------------------------------------------------------
// Internal leaf subroutine: L_mul8_kara
//   Constant-time 8x8 subtractive Karatsuba multiply (48 mul + 48 umulh, 0 stack!)
//   Inputs:  x0 = A[0..7], x1 = B[0..7], x12 = out[0..15] (128 B, non-overlapping)
//   Clobbers: x4..x11, x13..x17, x19..x27, NZCV.
//   Preserves: x0, x1, x2, x3, x12, x28, x29, x30, sp.
// -----------------------------------------------------------------------------
    .p2align 4
L_mul8_kara:
    // 1. P_lo = A[0..3] * B[0..3] -> out[0..7]
    ldp     x19, x20, [x0, #0]
    ldp     x21, x22, [x0, #16]
    ldp     x23, x24, [x1, #0]
    ldp     x25, x26, [x1, #16]
    MUL4x4_REGS
    stp     x4,  x5,  [x12, #0]
    stp     x6,  x7,  [x12, #16]
    stp     x8,  x9,  [x12, #32]
    stp     x10, x11, [x12, #48]

    // 2. P_hi = A[4..7] * B[4..7] -> out[8..15]
    ldp     x19, x20, [x0, #32]
    ldp     x21, x22, [x0, #48]
    ldp     x23, x24, [x1, #32]
    ldp     x25, x26, [x1, #48]
    MUL4x4_REGS
    stp     x4,  x5,  [x12, #64]
    stp     x6,  x7,  [x12, #80]
    stp     x8,  x9,  [x12, #96]
    stp     x10, x11, [x12, #112]

    // 3. Branchless CT D_a = |A_hi - A_lo| in x19..x22 (sign_a in x27)
    //    and D_b = |B_hi - B_lo| in x23..x26 (sign_b in x17).
    //    (A_hi is STILL in x19..x22 and B_hi is STILL in x23..x26!)
    ldp     x13, x14, [x0, #0]
    ldp     x15, x16, [x0, #16]
    subs    x19, x19, x13
    sbcs    x20, x20, x14
    sbcs    x21, x21, x15
    sbcs    x22, x22, x16
    csetm   x27, cc                 // x27 = -1 if A_hi < A_lo else 0
    eor     x19, x19, x27
    eor     x20, x20, x27
    eor     x21, x21, x27
    eor     x22, x22, x27
    and     x13, x27, #1
    adds    x19, x19, x13
    adcs    x20, x20, xzr
    adcs    x21, x21, xzr
    adc     x22, x22, xzr

    ldp     x13, x14, [x1, #0]
    ldp     x15, x16, [x1, #16]
    subs    x23, x23, x13
    sbcs    x24, x24, x14
    sbcs    x25, x25, x15
    sbcs    x26, x26, x16
    csetm   x17, cc                 // x17 = -1 if B_hi < B_lo else 0
    eor     x23, x23, x17
    eor     x24, x24, x17
    eor     x25, x25, x17
    eor     x26, x26, x17
    and     x13, x17, #1
    adds    x23, x23, x13
    adcs    x24, x24, xzr
    adcs    x25, x25, xzr
    adc     x26, x26, xzr

    // sub_mask = ~(sign_a ^ sign_b): -1 if same sign (SUB P_d), 0 if opposite (ADD P_d)
    eon     x27, x27, x17

    // 4. P_d = D_a * D_b -> x4..x11
    MUL4x4_REGS

    // 5. M = P_lo + P_hi + (sub_mask ? -P_d : +P_d) in (x19..x26, x17 in {0, 1})
    ldp     x19, x20, [x12, #0]
    ldp     x21, x22, [x12, #16]
    ldp     x23, x24, [x12, #32]
    ldp     x25, x26, [x12, #48]
    ldp     x13, x14, [x12, #64]
    ldp     x15, x16, [x12, #80]
    adds    x19, x19, x13
    adcs    x20, x20, x14
    adcs    x21, x21, x15
    adcs    x22, x22, x16
    ldp     x13, x14, [x12, #96]
    ldp     x15, x16, [x12, #112]
    adcs    x23, x23, x13
    adcs    x24, x24, x14
    adcs    x25, x25, x15
    adcs    x26, x26, x16
    adc     x17, xzr, xzr           // c_s in {0, 1}

    eor     x4,  x4,  x27
    eor     x5,  x5,  x27
    eor     x6,  x6,  x27
    eor     x7,  x7,  x27
    eor     x8,  x8,  x27
    eor     x9,  x9,  x27
    eor     x10, x10, x27
    eor     x11, x11, x27
    cmn     x27, #1                 // C = 1 iff sub_mask == -1
    adcs    x19, x19, x4
    adcs    x20, x20, x5
    adcs    x21, x21, x6
    adcs    x22, x22, x7
    adcs    x23, x23, x8
    adcs    x24, x24, x9
    adcs    x25, x25, x10
    adcs    x26, x26, x11
    adc     x17, x17, x27           // c_m in {0, 1}

    // 6. Add (M[0..7], x17) into out[4..15]
    ldp     x4,  x5,  [x12, #32]
    ldp     x6,  x7,  [x12, #48]
    ldp     x8,  x9,  [x12, #64]
    ldp     x10, x11, [x12, #80]
    adds    x4,  x4,  x19
    adcs    x5,  x5,  x20
    adcs    x6,  x6,  x21
    adcs    x7,  x7,  x22
    adcs    x8,  x8,  x23
    adcs    x9,  x9,  x24
    adcs    x10, x10, x25
    adcs    x11, x11, x26
    stp     x4,  x5,  [x12, #32]
    stp     x6,  x7,  [x12, #48]
    stp     x8,  x9,  [x12, #64]
    stp     x10, x11, [x12, #80]

    ldp     x4,  x5,  [x12, #96]
    ldp     x6,  x7,  [x12, #112]
    adcs    x4,  x4,  x17
    adcs    x5,  x5,  xzr
    adcs    x6,  x6,  xzr
    adc     x7,  x7,  xzr
    stp     x4,  x5,  [x12, #96]
    stp     x6,  x7,  [x12, #112]
    ret

// -----------------------------------------------------------------------------
// Macro: 8-limb symmetric squaring of (x19..x26) -> 16 limbs
//   Uses [sp, #spill_off..#spill_off+47] as 6-limb temp spill.
//   Leaves w[0..7] in (x4..x11) and w[8..15] in (x12, x17, x27, x28, x1, x15, x16, ...)?
//   No: SQR8_REG_TO_STACK writes all 16 limbs to [sp, #out_off..#out_off+120].
// -----------------------------------------------------------------------------
.macro SQR8_REG_TO_STACK out_off, spill_off
    // Row 0: a0 * a[1..7]
    mul     x4,  x19, x20
    mul     x5,  x19, x21
    mul     x6,  x19, x22
    mul     x7,  x19, x23
    mul     x8,  x19, x24
    mul     x9,  x19, x25
    mul     x10, x19, x26
    umulh   x13, x19, x20
    umulh   x14, x19, x21
    umulh   x15, x19, x22
    umulh   x16, x19, x23
    adds    x5,  x5,  x13
    adcs    x6,  x6,  x14
    adcs    x7,  x7,  x15
    adcs    x8,  x8,  x16
    umulh   x13, x19, x24
    umulh   x14, x19, x25
    umulh   x15, x19, x26
    adcs    x9,  x9,  x13
    adcs    x10, x10, x14
    adc     x11, x15, xzr
    stp     x4,  x5,  [sp, #\spill_off + 0]

    // Row 1: + a1 * a[2..7]
    mul     x13, x20, x21
    mul     x14, x20, x22
    mul     x15, x20, x23
    mul     x16, x20, x24
    adds    x6,  x6,  x13
    adcs    x7,  x7,  x14
    adcs    x8,  x8,  x15
    adcs    x9,  x9,  x16
    mul     x13, x20, x25
    mul     x14, x20, x26
    adcs    x10, x10, x13
    adcs    x11, x11, x14
    adc     x12, xzr, xzr
    umulh   x13, x20, x21
    umulh   x14, x20, x22
    umulh   x15, x20, x23
    umulh   x16, x20, x24
    adds    x7,  x7,  x13
    adcs    x8,  x8,  x14
    adcs    x9,  x9,  x15
    adcs    x10, x10, x16
    umulh   x13, x20, x25
    umulh   x14, x20, x26
    adcs    x11, x11, x13
    adc     x12, x12, x14
    stp     x6,  x7,  [sp, #\spill_off + 16]

    // Row 2: + a2 * a[3..7]
    mul     x13, x21, x22
    mul     x14, x21, x23
    mul     x15, x21, x24
    mul     x16, x21, x25
    adds    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adcs    x11, x11, x16
    mul     x13, x21, x26
    adcs    x12, x12, x13
    adc     x17, xzr, xzr
    umulh   x13, x21, x22
    umulh   x14, x21, x23
    umulh   x15, x21, x24
    umulh   x16, x21, x25
    adds    x9,  x9,  x13
    adcs    x10, x10, x14
    adcs    x11, x11, x15
    adcs    x12, x12, x16
    umulh   x13, x21, x26
    adc     x17, x17, x13
    stp     x8,  x9,  [sp, #\spill_off + 32]

    // Row 3: + a3 * a[4..7]
    mul     x13, x22, x23
    mul     x14, x22, x24
    mul     x15, x22, x25
    mul     x16, x22, x26
    adds    x10, x10, x13
    adcs    x11, x11, x14
    adcs    x12, x12, x15
    adcs    x17, x17, x16
    adc     x27, xzr, xzr
    umulh   x13, x22, x23
    umulh   x14, x22, x24
    umulh   x15, x22, x25
    umulh   x16, x22, x26
    adds    x11, x11, x13
    adcs    x12, x12, x14
    adcs    x17, x17, x15
    adc     x27, x27, x16

    // Row 4: + a4 * a[5..7]
    mul     x13, x23, x24
    mul     x14, x23, x25
    mul     x15, x23, x26
    adds    x12, x12, x13
    adcs    x17, x17, x14
    adcs    x27, x27, x15
    adc     x28, xzr, xzr
    umulh   x13, x23, x24
    umulh   x14, x23, x25
    umulh   x15, x23, x26
    adds    x17, x17, x13
    adcs    x27, x27, x14
    adc     x28, x28, x15

    // Row 5: + a5 * a[6..7]
    mul     x13, x24, x25
    mul     x14, x24, x26
    adds    x27, x27, x13
    adcs    x28, x28, x14
    adc     x1,  xzr, xzr
    umulh   x13, x24, x25
    umulh   x14, x24, x26
    adds    x28, x28, x13
    adc     x1,  x1,  x14

    // Row 6: + a6 * a7
    mul     x13, x25, x26
    umulh   x14, x25, x26
    adds    x1,  x1,  x13
    adc     x15, x14, xzr

    // Double w1..w14 via parallel extr #63 (0 flag deps -> 3 cycles vs 15 serial adcs!)
    ldp     x5,  x6,  [sp, #\spill_off + 0]
    ldp     x7,  x8,  [sp, #\spill_off + 16]
    ldp     x9,  x13, [sp, #\spill_off + 32]
    lsr     x16, x15, #63
    extr    x15, x15, x1,  #63
    extr    x1,  x1,  x28, #63
    extr    x28, x28, x27, #63
    extr    x27, x27, x17, #63
    extr    x17, x17, x12, #63
    extr    x12, x12, x11, #63
    extr    x11, x11, x10, #63
    extr    x10, x10, x13, #63
    extr    x13, x13, x9,  #63
    extr    x9,  x9,  x8,  #63
    extr    x8,  x8,  x7,  #63
    extr    x7,  x7,  x6,  #63
    extr    x6,  x6,  x5,  #63
    lsl     x5,  x5,  #1

    mul     x4,  x19, x19
    umulh   x14, x19, x19
    adds    x5,  x5,  x14
    mul     x14, x20, x20
    adcs    x6,  x6,  x14
    umulh   x14, x20, x20
    adcs    x7,  x7,  x14
    mul     x14, x21, x21
    adcs    x8,  x8,  x14
    umulh   x14, x21, x21
    adcs    x9,  x9,  x14
    mul     x14, x22, x22
    adcs    x13, x13, x14
    umulh   x14, x22, x22
    adcs    x10, x10, x14
    mul     x14, x23, x23
    adcs    x11, x11, x14
    umulh   x14, x23, x23
    adcs    x12, x12, x14
    mul     x14, x24, x24
    adcs    x17, x17, x14
    umulh   x14, x24, x24
    adcs    x27, x27, x14
    mul     x14, x25, x25
    adcs    x28, x28, x14
    umulh   x14, x25, x25
    adcs    x1,  x1,  x14
    mul     x14, x26, x26
    adcs    x15, x15, x14
    umulh   x14, x26, x26
    adc     x16, x16, x14

    stp     x4,  x5,  [sp, #\out_off + 0]
    stp     x6,  x7,  [sp, #\out_off + 16]
    stp     x8,  x9,  [sp, #\out_off + 32]
    stp     x13, x10, [sp, #\out_off + 48]
    stp     x11, x12, [sp, #\out_off + 64]
    stp     x17, x27, [sp, #\out_off + 80]
    stp     x28, x1,  [sp, #\out_off + 96]
    stp     x15, x16, [sp, #\out_off + 112]
.endm

// =============================================================================
// 512-Bit (8-Limb) Constant-Time ARM64 Montgomery Sqr, SqrN, Mul
// =============================================================================

// -----------------------------------------------------------------------------
// void fsus_mont_sqr8_arm64(uint64_t out[8], const uint64_t a[8],
//                           const uint64_t mod[8], uint64_t inv)
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mont_sqr8_arm64)
SYM(fsus_mont_sqr8_arm64):
    sub     sp, sp, #160
    stp     x19, x20, [sp, #64]
    stp     x21, x22, [sp, #80]
    stp     x23, x24, [sp, #96]
    stp     x25, x26, [sp, #112]
    stp     x27, x28, [sp, #128]
    stp     x29, x30, [sp, #144]

    ldp     x19, x20, [x1, #0]
    ldp     x21, x22, [x1, #16]
    ldp     x23, x24, [x1, #32]
    ldp     x25, x26, [x1, #48]

    // Row 0: a0 * a[1..7]
    mul     x4,  x19, x20
    mul     x5,  x19, x21
    mul     x6,  x19, x22
    mul     x7,  x19, x23
    mul     x8,  x19, x24
    mul     x9,  x19, x25
    mul     x10, x19, x26
    umulh   x13, x19, x20
    umulh   x14, x19, x21
    umulh   x15, x19, x22
    umulh   x16, x19, x23
    adds    x5,  x5,  x13
    adcs    x6,  x6,  x14
    adcs    x7,  x7,  x15
    adcs    x8,  x8,  x16
    umulh   x13, x19, x24
    umulh   x14, x19, x25
    umulh   x15, x19, x26
    adcs    x9,  x9,  x13
    adcs    x10, x10, x14
    adc     x11, x15, xzr
    stp     x4,  x5,  [sp, #0]

    // Row 1: + a1 * a[2..7]
    mul     x13, x20, x21
    mul     x14, x20, x22
    mul     x15, x20, x23
    mul     x16, x20, x24
    adds    x6,  x6,  x13
    adcs    x7,  x7,  x14
    adcs    x8,  x8,  x15
    adcs    x9,  x9,  x16
    mul     x13, x20, x25
    mul     x14, x20, x26
    adcs    x10, x10, x13
    adcs    x11, x11, x14
    adc     x12, xzr, xzr
    umulh   x13, x20, x21
    umulh   x14, x20, x22
    umulh   x15, x20, x23
    umulh   x16, x20, x24
    adds    x7,  x7,  x13
    adcs    x8,  x8,  x14
    adcs    x9,  x9,  x15
    adcs    x10, x10, x16
    umulh   x13, x20, x25
    umulh   x14, x20, x26
    adcs    x11, x11, x13
    adc     x12, x12, x14
    stp     x6,  x7,  [sp, #16]

    // Row 2: + a2 * a[3..7]
    mul     x13, x21, x22
    mul     x14, x21, x23
    mul     x15, x21, x24
    mul     x16, x21, x25
    adds    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adcs    x11, x11, x16
    mul     x13, x21, x26
    adcs    x12, x12, x13
    adc     x17, xzr, xzr
    umulh   x13, x21, x22
    umulh   x14, x21, x23
    umulh   x15, x21, x24
    umulh   x16, x21, x25
    adds    x9,  x9,  x13
    adcs    x10, x10, x14
    adcs    x11, x11, x15
    adcs    x12, x12, x16
    umulh   x13, x21, x26
    adc     x17, x17, x13
    stp     x8,  x9,  [sp, #32]

    // Row 3: + a3 * a[4..7]
    mul     x13, x22, x23
    mul     x14, x22, x24
    mul     x15, x22, x25
    mul     x16, x22, x26
    adds    x10, x10, x13
    adcs    x11, x11, x14
    adcs    x12, x12, x15
    adcs    x17, x17, x16
    adc     x27, xzr, xzr
    umulh   x13, x22, x23
    umulh   x14, x22, x24
    umulh   x15, x22, x25
    umulh   x16, x22, x26
    adds    x11, x11, x13
    adcs    x12, x12, x14
    adcs    x17, x17, x15
    adc     x27, x27, x16

    // Row 4: + a4 * a[5..7]
    mul     x13, x23, x24
    mul     x14, x23, x25
    mul     x15, x23, x26
    adds    x12, x12, x13
    adcs    x17, x17, x14
    adcs    x27, x27, x15
    adc     x28, xzr, xzr
    umulh   x13, x23, x24
    umulh   x14, x23, x25
    umulh   x15, x23, x26
    adds    x17, x17, x13
    adcs    x27, x27, x14
    adc     x28, x28, x15

    // Row 5: + a5 * a[6..7]
    mul     x13, x24, x25
    mul     x14, x24, x26
    adds    x27, x27, x13
    adcs    x28, x28, x14
    adc     x1,  xzr, xzr
    umulh   x13, x24, x25
    umulh   x14, x24, x26
    adds    x28, x28, x13
    adc     x1,  x1,  x14

    // Row 6: + a6 * a7
    mul     x13, x25, x26
    umulh   x14, x25, x26
    adds    x1,  x1,  x13
    adc     x15, x14, xzr

    // Double + add 8 diagonal squares (parallel extr #63 -> 3 cycles!)
    ldp     x5,  x6,  [sp, #0]
    ldp     x7,  x8,  [sp, #16]
    ldp     x9,  x13, [sp, #32]
    lsr     x16, x15, #63
    extr    x15, x15, x1,  #63
    extr    x1,  x1,  x28, #63
    extr    x28, x28, x27, #63
    extr    x27, x27, x17, #63
    extr    x17, x17, x12, #63
    extr    x12, x12, x11, #63
    extr    x11, x11, x10, #63
    extr    x10, x10, x13, #63
    extr    x13, x13, x9,  #63
    extr    x9,  x9,  x8,  #63
    extr    x8,  x8,  x7,  #63
    extr    x7,  x7,  x6,  #63
    extr    x6,  x6,  x5,  #63
    lsl     x5,  x5,  #1

    mul     x4,  x19, x19
    umulh   x14, x19, x19
    adds    x5,  x5,  x14
    mul     x14, x20, x20
    adcs    x6,  x6,  x14
    umulh   x14, x20, x20
    adcs    x7,  x7,  x14
    mul     x14, x21, x21
    adcs    x8,  x8,  x14
    umulh   x14, x21, x21
    adcs    x9,  x9,  x14
    mul     x14, x22, x22
    adcs    x13, x13, x14
    umulh   x14, x22, x22
    adcs    x10, x10, x14
    mul     x14, x23, x23
    adcs    x11, x11, x14
    umulh   x14, x23, x23
    adcs    x12, x12, x14
    mul     x14, x24, x24
    adcs    x17, x17, x14
    umulh   x14, x24, x24
    adcs    x27, x27, x14
    mul     x14, x25, x25
    adcs    x28, x28, x14
    umulh   x14, x25, x25
    adcs    x1,  x1,  x14
    mul     x14, x26, x26
    adcs    x15, x15, x14
    umulh   x14, x26, x26
    adc     x16, x16, x14

    stp     x11, x12, [sp, #0]
    stp     x17, x27, [sp, #16]
    stp     x28, x1,  [sp, #32]
    stp     x15, x16, [sp, #48]
    mov     x11, x10
    mov     x10, x13

L_mont_red8_tail:
    // Inputs: x0 = out, x2 = mod, x3 = inv, x4..x11 = w[0..7], [sp, #0..#63] = w[8..15]
    ldp     x19, x20, [x2, #0]
    ldp     x21, x22, [x2, #16]
    ldp     x23, x24, [x2, #32]
    ldp     x25, x26, [x2, #48]

    mul     x12, x4,  x3
    MONT_RED8_STEP_P x12, x1,  1, x4,  x5,  x6,  x7,  x8,  x9,  x10, x11
    MONT_RED8_STEP_P x1,  x12, 1, x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MONT_RED8_STEP_P x12, x1,  1, x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MONT_RED8_STEP_P x1,  x12, 1, x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MONT_RED8_STEP_P x12, x1,  1, x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MONT_RED8_STEP_P x1,  x12, 1, x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MONT_RED8_STEP_P x12, x1,  1, x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MONT_RED8_STEP_P x1,  x12, 0, x11, x4,  x5,  x6,  x7,  x8,  x9,  x10

    // Add upper 512 bits w[8..15] -> (x4..x11, carry=x17) < 2*mod
    ldp     x13, x14, [sp, #0]
    ldp     x15, x16, [sp, #16]
    adds    x4,  x4,  x13
    adcs    x5,  x5,  x14
    adcs    x6,  x6,  x15
    adcs    x7,  x7,  x16
    ldp     x13, x14, [sp, #32]
    ldp     x15, x16, [sp, #48]
    adcs    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adcs    x11, x11, x16
    adc     x17, xzr, xzr

    // Branchless CT conditional subtraction of mod
    subs    x12, x4,  x19
    sbcs    x13, x5,  x20
    sbcs    x14, x6,  x21
    sbcs    x15, x7,  x22
    sbcs    x16, x8,  x23
    sbcs    x27, x9,  x24
    sbcs    x28, x10, x25
    sbcs    x1,  x11, x26
    sbcs    xzr, x17, xzr
    csel    x4,  x12, x4,  cs
    csel    x5,  x13, x5,  cs
    csel    x6,  x14, x6,  cs
    csel    x7,  x15, x7,  cs
    csel    x8,  x16, x8,  cs
    csel    x9,  x27, x9,  cs
    csel    x10, x28, x10, cs
    csel    x11, x1,  x11, cs

    stp     x4,  x5,  [x0, #0]
    stp     x6,  x7,  [x0, #16]
    stp     x8,  x9,  [x0, #32]
    stp     x10, x11, [x0, #48]

    ldp     x29, x30, [sp, #144]
    ldp     x27, x28, [sp, #128]
    ldp     x25, x26, [sp, #112]
    ldp     x23, x24, [sp, #96]
    ldp     x21, x22, [sp, #80]
    ldp     x19, x20, [sp, #64]
    add     sp, sp, #160
    ret

// -----------------------------------------------------------------------------
// void fsus_mont_sqrn8_arm64(uint64_t acc[8], const uint64_t mod[8],
//                            uint64_t inv, uint64_t count)
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mont_sqrn8_arm64)
SYM(fsus_mont_sqrn8_arm64):
    cbz     x3, L_sqrn8_done
    sub     sp, sp, #160
    stp     x19, x20, [sp, #64]
    stp     x21, x22, [sp, #80]
    stp     x23, x24, [sp, #96]
    stp     x25, x26, [sp, #112]
    stp     x27, x28, [sp, #128]
    stp     x0,  x3,  [sp, #144]

    mov     x4,  x1
    mov     x3,  x2                 // x3 = inv
    mov     x2,  x4                 // x2 = mod

    ldp     x19, x20, [x0, #0]
    ldp     x21, x22, [x0, #16]
    ldp     x23, x24, [x0, #32]
    ldp     x25, x26, [x0, #48]

    .p2align 4
L_sqrn8_loop:
    // Row 0: a0 * a[1..7]
    mul     x4,  x19, x20
    mul     x5,  x19, x21
    mul     x6,  x19, x22
    mul     x7,  x19, x23
    mul     x8,  x19, x24
    mul     x9,  x19, x25
    mul     x10, x19, x26
    umulh   x13, x19, x20
    umulh   x14, x19, x21
    umulh   x15, x19, x22
    umulh   x16, x19, x23
    adds    x5,  x5,  x13
    adcs    x6,  x6,  x14
    adcs    x7,  x7,  x15
    adcs    x8,  x8,  x16
    umulh   x13, x19, x24
    umulh   x14, x19, x25
    umulh   x15, x19, x26
    adcs    x9,  x9,  x13
    adcs    x10, x10, x14
    adc     x11, x15, xzr
    stp     x4,  x5,  [sp, #0]

    // Row 1: + a1 * a[2..7]
    mul     x13, x20, x21
    mul     x14, x20, x22
    mul     x15, x20, x23
    mul     x16, x20, x24
    adds    x6,  x6,  x13
    adcs    x7,  x7,  x14
    adcs    x8,  x8,  x15
    adcs    x9,  x9,  x16
    mul     x13, x20, x25
    mul     x14, x20, x26
    adcs    x10, x10, x13
    adcs    x11, x11, x14
    adc     x12, xzr, xzr
    umulh   x13, x20, x21
    umulh   x14, x20, x22
    umulh   x15, x20, x23
    umulh   x16, x20, x24
    adds    x7,  x7,  x13
    adcs    x8,  x8,  x14
    adcs    x9,  x9,  x15
    adcs    x10, x10, x16
    umulh   x13, x20, x25
    umulh   x14, x20, x26
    adcs    x11, x11, x13
    adc     x12, x12, x14
    stp     x6,  x7,  [sp, #16]

    // Row 2: + a2 * a[3..7]
    mul     x13, x21, x22
    mul     x14, x21, x23
    mul     x15, x21, x24
    mul     x16, x21, x25
    adds    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adcs    x11, x11, x16
    mul     x13, x21, x26
    adcs    x12, x12, x13
    adc     x17, xzr, xzr
    umulh   x13, x21, x22
    umulh   x14, x21, x23
    umulh   x15, x21, x24
    umulh   x16, x21, x25
    adds    x9,  x9,  x13
    adcs    x10, x10, x14
    adcs    x11, x11, x15
    adcs    x12, x12, x16
    umulh   x13, x21, x26
    adc     x17, x17, x13
    stp     x8,  x9,  [sp, #32]

    // Row 3: + a3 * a[4..7]
    mul     x13, x22, x23
    mul     x14, x22, x24
    mul     x15, x22, x25
    mul     x16, x22, x26
    adds    x10, x10, x13
    adcs    x11, x11, x14
    adcs    x12, x12, x15
    adcs    x17, x17, x16
    adc     x27, xzr, xzr
    umulh   x13, x22, x23
    umulh   x14, x22, x24
    umulh   x15, x22, x25
    umulh   x16, x22, x26
    adds    x11, x11, x13
    adcs    x12, x12, x14
    adcs    x17, x17, x15
    adc     x27, x27, x16

    // Row 4: + a4 * a[5..7]
    mul     x13, x23, x24
    mul     x14, x23, x25
    mul     x15, x23, x26
    adds    x12, x12, x13
    adcs    x17, x17, x14
    adcs    x27, x27, x15
    adc     x28, xzr, xzr
    umulh   x13, x23, x24
    umulh   x14, x23, x25
    umulh   x15, x23, x26
    adds    x17, x17, x13
    adcs    x27, x27, x14
    adc     x28, x28, x15

    // Row 5: + a5 * a[6..7]
    mul     x13, x24, x25
    mul     x14, x24, x26
    adds    x27, x27, x13
    adcs    x28, x28, x14
    adc     x1,  xzr, xzr
    umulh   x13, x24, x25
    umulh   x14, x24, x26
    adds    x28, x28, x13
    adc     x1,  x1,  x14

    // Row 6: + a6 * a7
    mul     x13, x25, x26
    umulh   x14, x25, x26
    adds    x1,  x1,  x13
    adc     x15, x14, xzr

    // Double + add 8 diagonal squares (parallel extr #63 -> 3 cycles!)
    ldp     x5,  x6,  [sp, #0]
    ldp     x7,  x8,  [sp, #16]
    ldp     x9,  x13, [sp, #32]
    lsr     x16, x15, #63
    extr    x15, x15, x1,  #63
    extr    x1,  x1,  x28, #63
    extr    x28, x28, x27, #63
    extr    x27, x27, x17, #63
    extr    x17, x17, x12, #63
    extr    x12, x12, x11, #63
    extr    x11, x11, x10, #63
    extr    x10, x10, x13, #63
    extr    x13, x13, x9,  #63
    extr    x9,  x9,  x8,  #63
    extr    x8,  x8,  x7,  #63
    extr    x7,  x7,  x6,  #63
    extr    x6,  x6,  x5,  #63
    lsl     x5,  x5,  #1

    mul     x4,  x19, x19
    umulh   x14, x19, x19
    adds    x5,  x5,  x14
    mul     x14, x20, x20
    adcs    x6,  x6,  x14
    umulh   x14, x20, x20
    adcs    x7,  x7,  x14
    mul     x14, x21, x21
    adcs    x8,  x8,  x14
    umulh   x14, x21, x21
    adcs    x9,  x9,  x14
    mul     x14, x22, x22
    adcs    x13, x13, x14
    umulh   x14, x22, x22
    adcs    x10, x10, x14
    mul     x14, x23, x23
    adcs    x11, x11, x14
    umulh   x14, x23, x23
    adcs    x12, x12, x14
    mul     x14, x24, x24
    adcs    x17, x17, x14
    umulh   x14, x24, x24
    adcs    x27, x27, x14
    mul     x14, x25, x25
    adcs    x28, x28, x14
    umulh   x14, x25, x25
    adcs    x1,  x1,  x14
    mul     x14, x26, x26
    adcs    x15, x15, x14
    umulh   x14, x26, x26
    adc     x16, x16, x14

    stp     x11, x12, [sp, #0]
    stp     x17, x27, [sp, #16]
    stp     x28, x1,  [sp, #32]
    stp     x15, x16, [sp, #48]
    mov     x11, x10
    mov     x10, x13

    ldp     x19, x20, [x2, #0]
    ldp     x21, x22, [x2, #16]
    ldp     x23, x24, [x2, #32]
    ldp     x25, x26, [x2, #48]

    mul     x12, x4,  x3
    MONT_RED8_STEP_P x12, x1,  1, x4,  x5,  x6,  x7,  x8,  x9,  x10, x11
    MONT_RED8_STEP_P x1,  x12, 1, x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MONT_RED8_STEP_P x12, x1,  1, x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MONT_RED8_STEP_P x1,  x12, 1, x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MONT_RED8_STEP_P x12, x1,  1, x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MONT_RED8_STEP_P x1,  x12, 1, x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MONT_RED8_STEP_P x12, x1,  1, x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MONT_RED8_STEP_P x1,  x12, 0, x11, x4,  x5,  x6,  x7,  x8,  x9,  x10

    ldp     x13, x14, [sp, #0]
    ldp     x15, x16, [sp, #16]
    adds    x4,  x4,  x13
    adcs    x5,  x5,  x14
    adcs    x6,  x6,  x15
    adcs    x7,  x7,  x16
    ldp     x13, x14, [sp, #32]
    ldp     x15, x16, [sp, #48]
    adcs    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adcs    x11, x11, x16
    adc     x17, xzr, xzr

    // Branchless CT conditional sub mod directly into x19..x26 for next squaring!
    subs    x12, x4,  x19
    sbcs    x13, x5,  x20
    sbcs    x14, x6,  x21
    sbcs    x15, x7,  x22
    sbcs    x16, x8,  x23
    sbcs    x27, x9,  x24
    sbcs    x28, x10, x25
    sbcs    x1,  x11, x26
    sbcs    xzr, x17, xzr
    csel    x19, x12, x4,  cs
    csel    x20, x13, x5,  cs
    csel    x21, x14, x6,  cs
    csel    x22, x15, x7,  cs
    csel    x23, x16, x8,  cs
    csel    x24, x27, x9,  cs
    csel    x25, x28, x10, cs
    csel    x26, x1,  x11, cs

    ldr     x0, [sp, #152]
    subs    x0, x0, #1
    str     x0, [sp, #152]
    b.ne    L_sqrn8_loop

    ldr     x0, [sp, #144]
    stp     x19, x20, [x0, #0]
    stp     x21, x22, [x0, #16]
    stp     x23, x24, [x0, #32]
    stp     x25, x26, [x0, #48]

    ldp     x27, x28, [sp, #128]
    ldp     x25, x26, [sp, #112]
    ldp     x23, x24, [sp, #96]
    ldp     x21, x22, [sp, #80]
    ldp     x19, x20, [sp, #64]
    add     sp, sp, #160
L_sqrn8_done:
    ret

// -----------------------------------------------------------------------------
// void fsus_mont_mul8_arm64(uint64_t out[8], const uint64_t a[8],
//                           const uint64_t b[8], const uint64_t mod[8], uint64_t inv)
//   Uses CT 8x8 Karatsuba (48 umulh!) + shared pipelined L_mont_red8_tail!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mont_mul8_arm64)
SYM(fsus_mont_mul8_arm64):
    sub     sp, sp, #224
    stp     x19, x20, [sp, #128]
    stp     x21, x22, [sp, #144]
    stp     x23, x24, [sp, #160]
    stp     x25, x26, [sp, #176]
    stp     x27, x28, [sp, #192]
    stp     x29, x30, [sp, #208]

    // Save out in x28, shift (mod, inv) -> (x2, x3), call L_mul8_kara(a, b, [sp, #0..#127])
    mov     x28, x0                 // x28 = out (preserved by L_mul8_kara!)
    mov     x0,  x1                 // x0 = a
    mov     x1,  x2                 // x1 = b
    mov     x2,  x3                 // x2 = mod (preserved by L_mul8_kara!)
    mov     x3,  x4                 // x3 = inv (preserved by L_mul8_kara!)
    mov     x12, sp                 // out16 = [sp, #0..#127]
    bl      L_mul8_kara

    // Load w[0..7] into x4..x11, shift sp += 64 so [sp, #0..#63] = w[8..15] & saved regs match L_mont_red8_tail!
    mov     x0,  x28                // x0 = out
    ldp     x4,  x5,  [sp, #0]
    ldp     x6,  x7,  [sp, #16]
    ldp     x8,  x9,  [sp, #32]
    ldp     x10, x11, [sp, #48]
    add     sp,  sp,  #64           // Now [sp, #0..#63] = w[8..15], [sp, #64..#159] = saved x19..x30!
    b       L_mont_red8_tail

// =============================================================================
// 1024-Bit (16-Limb) Constant-Time ARM64 Montgomery Mul, Sqr & SqrN
//
// Stack frame (640 bytes, 16-byte aligned; all working buffers in [sp, #0..#504]):
//   [sp,   #0..#255] : w[0..31] (32-limb working product/accumulator)
//   [sp, #256..#319] : Q[0..7] / SQR8 6-limb spill (#256..#303) / D_a[0..7]
//   [sp, #320..#447] : T[0..15] (D^2, P_d, Q*mod[8..15], or diff[0..7] at #320..#383)
//   [sp, #448..#511] : D_b[0..7] / M_lo[0..7] / c_c2 (#448)
//   [sp, #512..#591] : saved callee-saved x19..x28
//   [sp, #592..#607] : saved x29, x30
//   [sp, #608]       : out ptr
//   [sp, #616]       : a ptr
//   [sp, #624]       : mod ptr
//   [sp, #632]       : extra_count (0 for mul16/sqr16, count-1 for sqrn16)
// =============================================================================

// -----------------------------------------------------------------------------
// void fsus_mont_sqr16_arm64(uint64_t out[16], const uint64_t a[16],
//                            const uint64_t mod[16], uint64_t inv)
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mont_sqr16_arm64)
SYM(fsus_mont_sqr16_arm64):
    sub     sp, sp, #640
    add     x16, sp, #512
    stp     x19, x20, [x16, #0]
    stp     x21, x22, [x16, #16]
    stp     x23, x24, [x16, #32]
    stp     x25, x26, [x16, #48]
    stp     x27, x28, [x16, #64]
    stp     x29, x30, [x16, #80]
    stp     x0,  x1,  [x16, #96]    // #608 = out, #616 = a
    stp     x2,  xzr, [x16, #112]   // #624 = mod, #632 = extra_count = 0

    ldp     x19, x20, [x1, #0]
    ldp     x21, x22, [x1, #16]
    ldp     x23, x24, [x1, #32]
    ldp     x25, x26, [x1, #48]
    b       L_sqr16_body_lo_loaded

// -----------------------------------------------------------------------------
// void fsus_mont_sqrn16_arm64(uint64_t acc[16], const uint64_t mod[16],
//                             uint64_t inv, uint64_t count)
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mont_sqrn16_arm64)
SYM(fsus_mont_sqrn16_arm64):
    cbz     x3, L_sqrn16_zero
    sub     sp, sp, #640
    add     x16, sp, #512
    stp     x19, x20, [x16, #0]
    stp     x21, x22, [x16, #16]
    stp     x23, x24, [x16, #32]
    stp     x25, x26, [x16, #48]
    stp     x27, x28, [x16, #64]
    stp     x29, x30, [x16, #80]
    sub     x4,  x3,  #1
    stp     x0,  x0,  [x16, #96]    // #608 = out = acc, #616 = a = acc
    stp     x1,  x4,  [x16, #112]   // #624 = mod, #632 = extra_count
    mov     x3,  x2                 // x3 = inv
    mov     x2,  x1                 // x2 = mod
    mov     x1,  x0                 // x1 = acc

    ldp     x19, x20, [x1, #0]
    ldp     x21, x22, [x1, #16]
    ldp     x23, x24, [x1, #32]
    ldp     x25, x26, [x1, #48]

    .p2align 4
L_sqr16_body_lo_loaded:
    // 1. A_lo^2 -> w[0..15] ([sp, #0..#120]) — 36 umulh
    SQR8_REG_TO_STACK 0, 256

    // 2. A_hi^2 -> w[16..31] ([sp, #128..#248]) — 36 umulh (keeps A_hi in x19..x26!)
    ldr     x1,  [sp, #616]
    ldp     x19, x20, [x1, #64]
    ldp     x21, x22, [x1, #80]
    ldp     x23, x24, [x1, #96]
    ldp     x25, x26, [x1, #112]
    SQR8_REG_TO_STACK 128, 256

    // 3. Branchless CT D = |A_hi - A_lo| in x19..x26 (A_hi is STILL in x19..x26!)
    ldr     x1,  [sp, #616]
    ldp     x4,  x5,  [x1, #0]
    ldp     x6,  x7,  [x1, #16]
    ldp     x8,  x9,  [x1, #32]
    ldp     x10, x11, [x1, #48]
    subs    x19, x19, x4
    sbcs    x20, x20, x5
    sbcs    x21, x21, x6
    sbcs    x22, x22, x7
    sbcs    x23, x23, x8
    sbcs    x24, x24, x9
    sbcs    x25, x25, x10
    sbcs    x26, x26, x11
    csetm   x12, cc                 // x12 = -1 if A_hi < A_lo else 0
    eor     x19, x19, x12
    eor     x20, x20, x12
    eor     x21, x21, x12
    eor     x22, x22, x12
    eor     x23, x23, x12
    eor     x24, x24, x12
    eor     x25, x25, x12
    eor     x26, x26, x12
    and     x13, x12, #1
    adds    x19, x19, x13
    adcs    x20, x20, xzr
    adcs    x21, x21, xzr
    adcs    x22, x22, xzr
    adcs    x23, x23, xzr
    adcs    x24, x24, xzr
    adcs    x25, x25, xzr
    adc     x26, x26, xzr

    // 4. D^2 -> T[0..15] ([sp, #320..#440]) — 36 umulh (108 total vs 136 schoolbook!)
    SQR8_REG_TO_STACK 320, 256

    // 5. M = A_lo^2 + A_hi^2 - D^2 (= 2*A_lo*A_hi >= 0):
    //    Low half M[0..7] -> [sp, #448..#504], High half M[8..15] -> x4..x11, top carry -> x1
    ldp     x4,  x5,  [sp, #0]
    ldp     x6,  x7,  [sp, #16]
    ldp     x8,  x9,  [sp, #32]
    ldp     x10, x11, [sp, #48]
    ldp     x13, x14, [sp, #128]
    ldp     x15, x16, [sp, #144]
    adds    x4,  x4,  x13
    adcs    x5,  x5,  x14
    adcs    x6,  x6,  x15
    adcs    x7,  x7,  x16
    ldp     x13, x14, [sp, #160]
    ldp     x15, x16, [sp, #176]
    adcs    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adcs    x11, x11, x16
    adc     x27, xzr, xzr           // c_add_lo

    ldp     x13, x14, [sp, #320]
    ldp     x15, x16, [sp, #336]
    subs    x4,  x4,  x13
    sbcs    x5,  x5,  x14
    sbcs    x6,  x6,  x15
    sbcs    x7,  x7,  x16
    ldp     x13, x14, [sp, #352]
    ldp     x15, x16, [sp, #368]
    sbcs    x8,  x8,  x13
    sbcs    x9,  x9,  x14
    sbcs    x10, x10, x15
    sbcs    x11, x11, x16
    cset    x17, cs                 // C_sub_lo (1 = no borrow, 0 = borrow)
    stp     x4,  x5,  [sp, #448]
    stp     x6,  x7,  [sp, #464]
    stp     x8,  x9,  [sp, #480]
    stp     x10, x11, [sp, #496]

    // High half M[8..15] -> x4..x11, top carry -> x1 in {0, 1}
    ldp     x4,  x5,  [sp, #64]
    ldp     x6,  x7,  [sp, #80]
    ldp     x8,  x9,  [sp, #96]
    ldp     x10, x11, [sp, #112]
    cmp     x27, #1                 // C = c_add_lo
    ldp     x13, x14, [sp, #192]
    ldp     x15, x16, [sp, #208]
    adcs    x4,  x4,  x13
    adcs    x5,  x5,  x14
    adcs    x6,  x6,  x15
    adcs    x7,  x7,  x16
    ldp     x13, x14, [sp, #224]
    ldp     x15, x16, [sp, #240]
    adcs    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adcs    x11, x11, x16
    adc     x27, xzr, xzr           // c_add_hi

    cmp     x17, #1                 // C = C_sub_lo
    ldp     x13, x14, [sp, #384]
    ldp     x15, x16, [sp, #400]
    sbcs    x4,  x4,  x13
    sbcs    x5,  x5,  x14
    sbcs    x6,  x6,  x15
    sbcs    x7,  x7,  x16
    ldp     x13, x14, [sp, #416]
    ldp     x15, x16, [sp, #432]
    sbcs    x8,  x8,  x13
    sbcs    x9,  x9,  x14
    sbcs    x10, x10, x15
    sbcs    x11, x11, x16
    sbc     x1,  x27, xzr           // c_m in {0, 1}

    // Shared Karatsuba middle addition: w[8..31] += (M_lo[0..7], M_hi[0..7]=x4..x11, x1)
L_kara16_add_middle:
    ldp     x19, x20, [sp, #64]
    ldp     x21, x22, [sp, #80]
    ldp     x23, x24, [sp, #96]
    ldp     x25, x26, [sp, #112]
    ldp     x12, x13, [sp, #448]
    ldp     x14, x15, [sp, #464]
    adds    x19, x19, x12
    adcs    x20, x20, x13
    adcs    x21, x21, x14
    adcs    x22, x22, x15
    ldp     x12, x13, [sp, #480]
    ldp     x14, x15, [sp, #496]
    adcs    x23, x23, x12
    adcs    x24, x24, x13
    adcs    x25, x25, x14
    adcs    x26, x26, x15
    stp     x19, x20, [sp, #64]
    stp     x21, x22, [sp, #80]
    stp     x23, x24, [sp, #96]
    stp     x25, x26, [sp, #112]

    ldp     x19, x20, [sp, #128]
    ldp     x21, x22, [sp, #144]
    ldp     x23, x24, [sp, #160]
    ldp     x25, x26, [sp, #176]
    adcs    x19, x19, x4
    adcs    x20, x20, x5
    adcs    x21, x21, x6
    adcs    x22, x22, x7
    adcs    x23, x23, x8
    adcs    x24, x24, x9
    adcs    x25, x25, x10
    adcs    x26, x26, x11
    stp     x19, x20, [sp, #128]
    stp     x21, x22, [sp, #144]
    stp     x23, x24, [sp, #160]
    stp     x25, x26, [sp, #176]

    ldp     x19, x20, [sp, #192]
    ldp     x21, x22, [sp, #208]
    ldp     x23, x24, [sp, #224]
    ldp     x25, x26, [sp, #240]
    adcs    x19, x19, x1
    adcs    x20, x20, xzr
    adcs    x21, x21, xzr
    adcs    x22, x22, xzr
    adcs    x23, x23, xzr
    adcs    x24, x24, xzr
    adcs    x25, x25, xzr
    adc     x26, x26, xzr
    stp     x19, x20, [sp, #192]
    stp     x21, x22, [sp, #208]
    stp     x23, x24, [sp, #224]
    stp     x25, x26, [sp, #240]

// Macro: 1 row of 8x8 fused multiply-accumulate with b0..b7 in x19..x26
//   Loads a[i] from [sp, #q_off], adds a[i] * (x19..x26) into (t0..t7),
//   stores completed low limb t0 to [sp, #out_off], leaves high carry in t0.
.macro MUL8_ROW_SP q_off, out_off, t0, t1, t2, t3, t4, t5, t6, t7
    ldr     x12, [sp, #\q_off]
    mul     x13, x12, x19
    mul     x14, x12, x20
    mul     x15, x12, x21
    mul     x16, x12, x22
    adds    \t0, \t0, x13
    adcs    \t1, \t1, x14
    adcs    \t2, \t2, x15
    adcs    \t3, \t3, x16
    mul     x13, x12, x23
    mul     x14, x12, x24
    mul     x15, x12, x25
    mul     x16, x12, x26
    adcs    \t4, \t4, x13
    adcs    \t5, \t5, x14
    adcs    \t6, \t6, x15
    adcs    \t7, \t7, x16
    adc     x17, xzr, xzr
    str     \t0, [sp, #\out_off]
    umulh   x13, x12, x19
    umulh   x14, x12, x20
    umulh   x15, x12, x21
    umulh   x16, x12, x22
    adds    \t1, \t1, x13
    adcs    \t2, \t2, x14
    adcs    \t3, \t3, x15
    adcs    \t4, \t4, x16
    umulh   x13, x12, x23
    umulh   x14, x12, x24
    umulh   x15, x12, x25
    umulh   x16, x12, x26
    adcs    \t5, \t5, x13
    adcs    \t6, \t6, x14
    adcs    \t7, \t7, x15
    adc     \t0, x17, x16
.endm

    // Shared 2-pass 8-limb block Montgomery reduction (pipelined MONT_RED8 + fused C+Q*mod[8..15])!
L_mont_red16_tail:
    // Inputs: [sp, #0..#255] = w[0..31], x2 = mod, x3 = inv, [sp, #608] = out, [sp, #632] = extra_count

    // --- Pass 1: Reduce w[0..7] with mod[0..7] -> Q_0[0..7] at [sp, #256..#312], C_1 in x4..x11 ---
    ldp     x19, x20, [x2, #0]
    ldp     x21, x22, [x2, #16]
    ldp     x23, x24, [x2, #32]
    ldp     x25, x26, [x2, #48]
    ldp     x4,  x5,  [sp, #0]
    ldp     x6,  x7,  [sp, #16]
    ldp     x8,  x9,  [sp, #32]
    ldp     x10, x11, [sp, #48]

    mul     x12, x4,  x3
    MONT_RED8_STEP_QP 256, x12, x1,  1, x4,  x5,  x6,  x7,  x8,  x9,  x10, x11
    MONT_RED8_STEP_QP 264, x1,  x12, 1, x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MONT_RED8_STEP_QP 272, x12, x1,  1, x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MONT_RED8_STEP_QP 280, x1,  x12, 1, x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MONT_RED8_STEP_QP 288, x12, x1,  1, x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MONT_RED8_STEP_QP 296, x1,  x12, 1, x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MONT_RED8_STEP_QP 304, x12, x1,  1, x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MONT_RED8_STEP_QP 312, x1,  x12, 0, x11, x4,  x5,  x6,  x7,  x8,  x9,  x10

    // Compute P = C_1 (already in x4..x11!) + Q_0 * mod[8..15]:
    //   P[0..7] -> [sp, #320..#376], P[8..15] -> (x4..x11) in ONE fused pass (0 extra C_1 pass!)
    ldp     x19, x20, [x2, #64]
    ldp     x21, x22, [x2, #80]
    ldp     x23, x24, [x2, #96]
    ldp     x25, x26, [x2, #112]
    MUL8_ROW_SP 256, 320, x4,  x5,  x6,  x7,  x8,  x9,  x10, x11
    MUL8_ROW_SP 264, 328, x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MUL8_ROW_SP 272, 336, x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MUL8_ROW_SP 280, 344, x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MUL8_ROW_SP 288, 352, x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MUL8_ROW_SP 296, 360, x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MUL8_ROW_SP 304, 368, x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MUL8_ROW_SP 312, 376, x11, x4,  x5,  x6,  x7,  x8,  x9,  x10

    // Single carry-chain sweep: w'[8..31] = w[8..31] + P[0..15] -> w'[32] in x28!
    // Leave w'[8..15] in (x19..x26) temporarily, then move to (x4..x11) for Pass 2?
    // Even better: add P[0..7] into w[8..15] (in x19..x26), add P[8..15] (x4..x11) into w[16..23],
    // propagate into w[24..31] -> x28, and swap w'[8..15] into x4..x11!
    ldp     x19, x20, [sp, #64]
    ldp     x21, x22, [sp, #80]
    ldp     x23, x24, [sp, #96]
    ldp     x25, x26, [sp, #112]
    ldp     x13, x14, [sp, #320]
    ldp     x15, x16, [sp, #336]
    adds    x19, x19, x13
    adcs    x20, x20, x14
    adcs    x21, x21, x15
    adcs    x22, x22, x16
    ldp     x13, x14, [sp, #352]
    ldp     x15, x16, [sp, #368]
    adcs    x23, x23, x13
    adcs    x24, x24, x14
    adcs    x25, x25, x15
    adcs    x26, x26, x16

    ldp     x13, x14, [sp, #128]
    ldp     x15, x16, [sp, #144]
    adcs    x13, x13, x4
    adcs    x14, x14, x5
    adcs    x15, x15, x6
    adcs    x16, x16, x7
    stp     x13, x14, [sp, #128]
    stp     x15, x16, [sp, #144]
    ldp     x13, x14, [sp, #160]
    ldp     x15, x16, [sp, #176]
    adcs    x13, x13, x8
    adcs    x14, x14, x9
    adcs    x15, x15, x10
    adcs    x16, x16, x11
    stp     x13, x14, [sp, #160]
    stp     x15, x16, [sp, #176]

    ldp     x13, x14, [sp, #192]
    ldp     x15, x16, [sp, #208]
    adcs    x13, x13, xzr
    adcs    x14, x14, xzr
    adcs    x15, x15, xzr
    adcs    x16, x16, xzr
    stp     x13, x14, [sp, #192]
    stp     x15, x16, [sp, #208]
    ldp     x13, x14, [sp, #224]
    ldp     x15, x16, [sp, #240]
    adcs    x13, x13, xzr
    adcs    x14, x14, xzr
    adcs    x15, x15, xzr
    adcs    x16, x16, xzr
    stp     x13, x14, [sp, #224]
    stp     x15, x16, [sp, #240]
    adc     x28, xzr, xzr           // x28 = w'[32] in {0, 1}

    // --- Pass 2: Move w'[8..15] from x19..x26 -> x4..x11 (0 stack store/reload!) & load mod[0..7] ---
    mov     x4,  x19
    mov     x5,  x20
    mov     x6,  x21
    mov     x7,  x22
    mov     x8,  x23
    mov     x9,  x24
    mov     x10, x25
    mov     x11, x26
    ldp     x19, x20, [x2, #0]
    ldp     x21, x22, [x2, #16]
    ldp     x23, x24, [x2, #32]
    ldp     x25, x26, [x2, #48]

    mul     x12, x4,  x3
    MONT_RED8_STEP_QP 256, x12, x1,  1, x4,  x5,  x6,  x7,  x8,  x9,  x10, x11
    MONT_RED8_STEP_QP 264, x1,  x12, 1, x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MONT_RED8_STEP_QP 272, x12, x1,  1, x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MONT_RED8_STEP_QP 280, x1,  x12, 1, x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MONT_RED8_STEP_QP 288, x12, x1,  1, x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MONT_RED8_STEP_QP 296, x1,  x12, 1, x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MONT_RED8_STEP_QP 304, x12, x1,  1, x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MONT_RED8_STEP_QP 312, x1,  x12, 0, x11, x4,  x5,  x6,  x7,  x8,  x9,  x10

    // Compute P2 = C_2 (in x4..x11!) + Q_1 * mod[8..15]:
    //   P2[0..7] -> [sp, #320..#376], P2[8..15] -> (x4..x11), mod[8..15] stays resident in x19..x26!
    ldp     x19, x20, [x2, #64]
    ldp     x21, x22, [x2, #80]
    ldp     x23, x24, [x2, #96]
    ldp     x25, x26, [x2, #112]
    MUL8_ROW_SP 256, 320, x4,  x5,  x6,  x7,  x8,  x9,  x10, x11
    MUL8_ROW_SP 264, 328, x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MUL8_ROW_SP 272, 336, x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MUL8_ROW_SP 280, 344, x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MUL8_ROW_SP 288, 352, x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MUL8_ROW_SP 296, 360, x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MUL8_ROW_SP 304, 368, x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MUL8_ROW_SP 312, 376, x11, x4,  x5,  x6,  x7,  x8,  x9,  x10

    // Single carry-chain sweep:
    //   res[0..7] = w'[16..23] + P2[0..7] -> [sp, #128..#176]
    //   res[8..15] = w'[24..31] + P2[8..15] -> KEPT IN (x4..x11), c_final in x17!
    //   (mod[8..15] is STILL in x19..x26 -> zero reload on upper subtraction!)
    ldp     x13, x14, [sp, #128]
    ldp     x15, x16, [sp, #320]
    adds    x13, x13, x15
    adcs    x14, x14, x16
    stp     x13, x14, [sp, #128]
    ldp     x13, x14, [sp, #144]
    ldp     x15, x16, [sp, #336]
    adcs    x13, x13, x15
    adcs    x14, x14, x16
    stp     x13, x14, [sp, #144]
    ldp     x13, x14, [sp, #160]
    ldp     x15, x16, [sp, #352]
    adcs    x13, x13, x15
    adcs    x14, x14, x16
    stp     x13, x14, [sp, #160]
    ldp     x13, x14, [sp, #176]
    ldp     x15, x16, [sp, #368]
    adcs    x13, x13, x15
    adcs    x14, x14, x16
    stp     x13, x14, [sp, #176]

    ldp     x13, x14, [sp, #192]
    ldp     x15, x16, [sp, #208]
    adcs    x4,  x4,  x13
    adcs    x5,  x5,  x14
    adcs    x6,  x6,  x15
    adcs    x7,  x7,  x16
    ldp     x13, x14, [sp, #224]
    ldp     x15, x16, [sp, #240]
    adcs    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adcs    x11, x11, x16
    adc     x17, x28, xzr           // c_final in {0, 1}

    // Branchless CT conditional subtraction:
    //   First compute diff_lo = res[0..7] - mod[0..7] -> [sp, #320..#368], keep C_sub_lo!
    //   Wait: keep res[8..15] in x4..x11 and mod[8..15] in x19..x26!
    //   Use x12..x16, x27, x28, x1 for diff_lo, reloading mod[0..7] in pairs!
    ldp     x12, x13, [sp, #128]
    ldp     x14, x15, [x2, #0]
    subs    x12, x12, x14
    sbcs    x13, x13, x15
    stp     x12, x13, [sp, #320]
    ldp     x12, x13, [sp, #144]
    ldp     x14, x15, [x2, #16]
    sbcs    x12, x12, x14
    sbcs    x13, x13, x15
    stp     x12, x13, [sp, #336]
    ldp     x12, x13, [sp, #160]
    ldp     x14, x15, [x2, #32]
    sbcs    x12, x12, x14
    sbcs    x13, x13, x15
    stp     x12, x13, [sp, #352]
    ldp     x12, x13, [sp, #176]
    ldp     x14, x15, [x2, #48]
    sbcs    x12, x12, x14
    sbcs    x13, x13, x15
    stp     x12, x13, [sp, #368]

    // Continue borrow chain directly into res[8..15] (x4..x11) - mod[8..15] (STILL in x19..x26!!)!
    sbcs    x12, x4,  x19
    sbcs    x13, x5,  x20
    sbcs    x14, x6,  x21
    sbcs    x15, x7,  x22
    sbcs    x16, x8,  x23
    sbcs    x27, x9,  x24
    sbcs    x28, x10, x25
    sbcs    x1,  x11, x26
    sbcs    xzr, x17, xzr           // C == 1 (cs) iff res >= mod

    ldr     x0,  [sp, #608]
    csel    x4,  x12, x4,  cs
    csel    x5,  x13, x5,  cs
    csel    x6,  x14, x6,  cs
    csel    x7,  x15, x7,  cs
    csel    x8,  x16, x8,  cs
    csel    x9,  x27, x9,  cs
    csel    x10, x28, x10, cs
    csel    x11, x1,  x11, cs
    stp     x4,  x5,  [x0, #64]
    stp     x6,  x7,  [x0, #80]
    stp     x8,  x9,  [x0, #96]
    stp     x10, x11, [x0, #112]

    ldp     x4,  x5,  [sp, #128]
    ldp     x6,  x7,  [sp, #144]
    ldp     x8,  x9,  [sp, #160]
    ldp     x10, x11, [sp, #176]
    ldp     x19, x20, [sp, #320]
    ldp     x21, x22, [sp, #336]
    ldp     x23, x24, [sp, #352]
    ldp     x25, x26, [sp, #368]
    csel    x19, x19, x4,  cs
    csel    x20, x20, x5,  cs
    csel    x21, x21, x6,  cs
    csel    x22, x22, x7,  cs
    csel    x23, x23, x8,  cs
    csel    x24, x24, x9,  cs
    csel    x25, x25, x10, cs
    csel    x26, x26, x11, cs
    stp     x19, x20, [x0, #0]
    stp     x21, x22, [x0, #16]
    stp     x23, x24, [x0, #32]
    stp     x25, x26, [x0, #48]

    // Loop back directly into L_sqr16_body_lo_loaded with acc[0..7] already in x19..x26!
    ldr     x12, [sp, #632]
    cbz     x12, L_mont16_epilogue
    sub     x12, x12, #1
    str     x12, [sp, #632]
    b       L_sqr16_body_lo_loaded

L_mont16_epilogue:
    add     x16, sp, #512
    ldp     x29, x30, [x16, #80]
    ldp     x27, x28, [x16, #64]
    ldp     x25, x26, [x16, #48]
    ldp     x23, x24, [x16, #32]
    ldp     x21, x22, [x16, #16]
    ldp     x19, x20, [x16, #0]
    add     sp, sp, #640
L_sqrn16_zero:
    ret

// -----------------------------------------------------------------------------
// void fsus_mont_mul16_arm64(uint64_t out[16], const uint64_t a[16],
//                            const uint64_t b[16], const uint64_t mod[16], uint64_t inv)
//   2-level CT subtractive Karatsuba (3 x 48 = 144 umulh vs 256 schoolbook!)
//   + shared 2-pass Karatsuba block Montgomery reduction tail!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mont_mul16_arm64)
SYM(fsus_mont_mul16_arm64):
    sub     sp, sp, #640
    add     x16, sp, #512
    stp     x19, x20, [x16, #0]
    stp     x21, x22, [x16, #16]
    stp     x23, x24, [x16, #32]
    stp     x25, x26, [x16, #48]
    stp     x27, x28, [x16, #64]
    stp     x29, x30, [x16, #80]
    stp     x0,  x1,  [x16, #96]    // #608 = out, #616 = a
    stp     x3,  xzr, [x16, #112]   // #624 = mod, #632 = extra_count = 0
    mov     x3,  x4                 // x3 = inv (preserved across all L_mul8_kara calls!)

    // Keep x28 = b ptr temporarily across P_lo and P_hi (L_mul8_kara preserves x28!)
    mov     x28, x2

    // 1. P_lo = A[0..7] * B[0..7] -> w[0..15] ([sp, #0..#120]) — 48 umulh
    mov     x0,  x1                 // A_lo
    mov     x1,  x28                // B_lo
    mov     x12, sp                 // w[0..15]
    bl      L_mul8_kara

    // 2. P_hi = A[8..15] * B[8..15] -> w[16..31] ([sp, #128..#248]) — 48 umulh
    add     x0,  x0,  #64           // A_hi
    add     x1,  x28, #64           // B_hi
    add     x12, sp,  #128          // w[16..31]
    bl      L_mul8_kara

    // 3. Branchless CT D_a = |A_hi - A_lo| -> [sp, #256..#312] (sign_a in x27)
    ldr     x0,  [sp, #616]         // a
    ldp     x19, x20, [x0, #64]
    ldp     x21, x22, [x0, #80]
    ldp     x23, x24, [x0, #96]
    ldp     x25, x26, [x0, #112]
    ldp     x4,  x5,  [x0, #0]
    ldp     x6,  x7,  [x0, #16]
    ldp     x8,  x9,  [x0, #32]
    ldp     x10, x11, [x0, #48]
    subs    x19, x19, x4
    sbcs    x20, x20, x5
    sbcs    x21, x21, x6
    sbcs    x22, x22, x7
    sbcs    x23, x23, x8
    sbcs    x24, x24, x9
    sbcs    x25, x25, x10
    sbcs    x26, x26, x11
    csetm   x27, cc                 // sign_a
    eor     x19, x19, x27
    eor     x20, x20, x27
    eor     x21, x21, x27
    eor     x22, x22, x27
    eor     x23, x23, x27
    eor     x24, x24, x27
    eor     x25, x25, x27
    eor     x26, x26, x27
    and     x13, x27, #1
    adds    x19, x19, x13
    adcs    x20, x20, xzr
    adcs    x21, x21, xzr
    adcs    x22, x22, xzr
    adcs    x23, x23, xzr
    adcs    x24, x24, xzr
    adcs    x25, x25, xzr
    adc     x26, x26, xzr
    stp     x19, x20, [sp, #256]
    stp     x21, x22, [sp, #272]
    stp     x23, x24, [sp, #288]
    stp     x25, x26, [sp, #304]

    // 4. Branchless CT D_b = |B_hi - B_lo| -> [sp, #448..#504] (sign_b in x17)
    ldp     x19, x20, [x28, #64]
    ldp     x21, x22, [x28, #80]
    ldp     x23, x24, [x28, #96]
    ldp     x25, x26, [x28, #112]
    ldp     x4,  x5,  [x28, #0]
    ldp     x6,  x7,  [x28, #16]
    ldp     x8,  x9,  [x28, #32]
    ldp     x10, x11, [x28, #48]
    subs    x19, x19, x4
    sbcs    x20, x20, x5
    sbcs    x21, x21, x6
    sbcs    x22, x22, x7
    sbcs    x23, x23, x8
    sbcs    x24, x24, x9
    sbcs    x25, x25, x10
    sbcs    x26, x26, x11
    csetm   x17, cc                 // sign_b
    eor     x19, x19, x17
    eor     x20, x20, x17
    eor     x21, x21, x17
    eor     x22, x22, x17
    eor     x23, x23, x17
    eor     x24, x24, x17
    eor     x25, x25, x17
    eor     x26, x26, x17
    and     x13, x17, #1
    adds    x19, x19, x13
    adcs    x20, x20, xzr
    adcs    x21, x21, xzr
    adcs    x22, x22, xzr
    adcs    x23, x23, xzr
    adcs    x24, x24, xzr
    adcs    x25, x25, xzr
    adc     x26, x26, xzr
    stp     x19, x20, [sp, #448]
    stp     x21, x22, [sp, #464]
    stp     x23, x24, [sp, #480]
    stp     x25, x26, [sp, #496]

    // sub_mask = ~(sign_a ^ sign_b) in x28 (preserved by L_mul8_kara!)
    eon     x28, x27, x17

    // 5. P_d = D_a * D_b -> T[0..15] ([sp, #320..#440]) — 48 umulh (144 total!)
    add     x0,  sp,  #256
    add     x1,  sp,  #448
    add     x12, sp,  #320
    bl      L_mul8_kara

    // Load x2 = mod (ready for L_mont_red16_tail!)
    ldr     x2,  [sp, #624]

    // 6. M = P_lo + P_hi + (sub_mask ? -P_d : +P_d):
    //    Low half M[0..7] -> [sp, #448..#504] (D_b is now dead!)
    ldp     x4,  x5,  [sp, #0]
    ldp     x6,  x7,  [sp, #16]
    ldp     x8,  x9,  [sp, #32]
    ldp     x10, x11, [sp, #48]
    ldp     x13, x14, [sp, #128]
    ldp     x15, x16, [sp, #144]
    adds    x4,  x4,  x13
    adcs    x5,  x5,  x14
    adcs    x6,  x6,  x15
    adcs    x7,  x7,  x16
    ldp     x13, x14, [sp, #160]
    ldp     x15, x16, [sp, #176]
    adcs    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adcs    x11, x11, x16
    adc     x27, xzr, xzr           // c_add_lo

    ldp     x13, x14, [sp, #320]
    ldp     x15, x16, [sp, #336]
    eor     x13, x13, x28
    eor     x14, x14, x28
    eor     x15, x15, x28
    eor     x16, x16, x28
    cmn     x28, #1                 // C = 1 iff sub_mask == -1
    adcs    x4,  x4,  x13
    adcs    x5,  x5,  x14
    adcs    x6,  x6,  x15
    adcs    x7,  x7,  x16
    ldp     x13, x14, [sp, #352]
    ldp     x15, x16, [sp, #368]
    eor     x13, x13, x28
    eor     x14, x14, x28
    eor     x15, x15, x28
    eor     x16, x16, x28
    adcs    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adcs    x11, x11, x16
    cset    x17, cs                 // carry_d_lo
    stp     x4,  x5,  [sp, #448]
    stp     x6,  x7,  [sp, #464]
    stp     x8,  x9,  [sp, #480]
    stp     x10, x11, [sp, #496]

    // High half M[8..15] -> x4..x11, top carry -> x1 in {0, 1}
    ldp     x4,  x5,  [sp, #64]
    ldp     x6,  x7,  [sp, #80]
    ldp     x8,  x9,  [sp, #96]
    ldp     x10, x11, [sp, #112]
    cmp     x27, #1                 // C = c_add_lo
    ldp     x13, x14, [sp, #192]
    ldp     x15, x16, [sp, #208]
    adcs    x4,  x4,  x13
    adcs    x5,  x5,  x14
    adcs    x6,  x6,  x15
    adcs    x7,  x7,  x16
    ldp     x13, x14, [sp, #224]
    ldp     x15, x16, [sp, #240]
    adcs    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adcs    x11, x11, x16
    adc     x27, xzr, xzr           // c_add_hi

    ldp     x13, x14, [sp, #384]
    ldp     x15, x16, [sp, #400]
    eor     x13, x13, x28
    eor     x14, x14, x28
    eor     x15, x15, x28
    eor     x16, x16, x28
    cmp     x17, #1                 // C = carry_d_lo
    adcs    x4,  x4,  x13
    adcs    x5,  x5,  x14
    adcs    x6,  x6,  x15
    adcs    x7,  x7,  x16
    ldp     x13, x14, [sp, #416]
    ldp     x15, x16, [sp, #432]
    eor     x13, x13, x28
    eor     x14, x14, x28
    eor     x15, x15, x28
    eor     x16, x16, x28
    adcs    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adcs    x11, x11, x16
    adc     x1,  x27, x28           // c_m in {0, 1}

    b       L_kara16_add_middle

#endif // __aarch64__

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
