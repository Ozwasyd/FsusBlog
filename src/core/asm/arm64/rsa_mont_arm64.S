// =============================================================================
// FsusBlogV3 — ARM64 Register-Resident 512-Bit Montgomery Mul & Sqr
//   - fsus_mont_sqr8_arm64: 36-mul symmetric squaring + 8-round zero-load
//     deferred-carry Montgomery reduction + branchless conditional subtraction
//   - fsus_mont_mul8_arm64: single-load b[0..7] 64-mul schoolbook + shared
//     8-round zero-load deferred-carry Montgomery reduction tail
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
// Macro: 1 round of zero-load deferred-carry 8-limb Montgomery reduction
//   Modulus m0..m7 resident in x19..x26, inv = -m^-1 mod 2^64 in x3.
//   Input:  (r0..r7) < 2^512
//   Output: (r1..r7, r0) = ((r0..r7) + (r0 * inv mod 2^64) * M) / 2^64 < 2^512
//   Clobbers: x12 (q), x13..x16 (temps), NZCV. Zero memory accesses!
// -----------------------------------------------------------------------------
.macro MONT_RED8_STEP r0, r1, r2, r3, r4, r5, r6, r7
    mul     x12, \r0, x3
    mul     x13, x12, x19
    mul     x14, x12, x20
    mul     x15, x12, x21
    mul     x16, x12, x22
    adds    xzr, \r0, x13
    adcs    \r1, \r1, x14
    adcs    \r2, \r2, x15
    adcs    \r3, \r3, x16
    mul     x13, x12, x23
    mul     x14, x12, x24
    mul     x15, x12, x25
    mul     x16, x12, x26
    adcs    \r4, \r4, x13
    adcs    \r5, \r5, x14
    adcs    \r6, \r6, x15
    adcs    \r7, \r7, x16
    adc     \r0, xzr, xzr
    umulh   x13, x12, x19
    umulh   x14, x12, x20
    umulh   x15, x12, x21
    umulh   x16, x12, x22
    adds    \r1, \r1, x13
    adcs    \r2, \r2, x14
    adcs    \r3, \r3, x15
    adcs    \r4, \r4, x16
    umulh   x13, x12, x23
    umulh   x14, x12, x24
    umulh   x15, x12, x25
    umulh   x16, x12, x26
    adcs    \r5, \r5, x13
    adcs    \r6, \r6, x14
    adcs    \r7, \r7, x15
    adc     \r0, \r0, x16
.endm

// -----------------------------------------------------------------------------
// void fsus_mont_sqr8_arm64(uint64_t out[8], const uint64_t a[8],
//                           const uint64_t mod[8], uint64_t inv)
//   x0 = out, x1 = a, x2 = mod, x3 = inv. Requires a < mod < 2^512.
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mont_sqr8_arm64)
SYM(fsus_mont_sqr8_arm64):
    sub     sp, sp, #144
    stp     x19, x20, [sp, #64]
    stp     x21, x22, [sp, #80]
    stp     x23, x24, [sp, #96]
    stp     x25, x26, [sp, #112]
    stp     x27, x28, [sp, #128]

    // Load a[0..7] ONCE into x19..x26
    ldp     x19, x20, [x1, #0]
    ldp     x21, x22, [x1, #16]
    ldp     x23, x24, [x1, #32]
    ldp     x25, x26, [x1, #48]

    // -------------------------------------------------------------------------
    // 28 off-diagonal products a[i] * a[j] (0 <= i < j <= 7) -> w[1..14]
    // -------------------------------------------------------------------------
    // Row 0: a0 * a[1..7] -> w1..w8 in x4..x11
    mul     x4,  x19, x20           // w1 = lo(a0*a1)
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
    adds    x5,  x5,  x13           // w2
    adcs    x6,  x6,  x14           // w3
    adcs    x7,  x7,  x15           // w4
    adcs    x8,  x8,  x16           // w5
    umulh   x13, x19, x24
    umulh   x14, x19, x25
    umulh   x15, x19, x26
    adcs    x9,  x9,  x13           // w6
    adcs    x10, x10, x14           // w7
    adc     x11, x15, xzr           // w8
    stp     x4,  x5,  [sp, #0]      // w1, w2 finalized

    // Row 1: + a1 * a[2..7] into w3..w8 (x6..x11) -> w9 (x12)
    mul     x13, x20, x21
    mul     x14, x20, x22
    mul     x15, x20, x23
    mul     x16, x20, x24
    adds    x6,  x6,  x13           // w3
    adcs    x7,  x7,  x14           // w4
    adcs    x8,  x8,  x15           // w5
    adcs    x9,  x9,  x16           // w6
    mul     x13, x20, x25
    mul     x14, x20, x26
    adcs    x10, x10, x13           // w7
    adcs    x11, x11, x14           // w8
    adc     x12, xzr, xzr           // w9
    umulh   x13, x20, x21
    umulh   x14, x20, x22
    umulh   x15, x20, x23
    umulh   x16, x20, x24
    adds    x7,  x7,  x13           // w4
    adcs    x8,  x8,  x14           // w5
    adcs    x9,  x9,  x15           // w6
    adcs    x10, x10, x16           // w7
    umulh   x13, x20, x25
    umulh   x14, x20, x26
    adcs    x11, x11, x13           // w8
    adc     x12, x12, x14           // w9
    stp     x6,  x7,  [sp, #16]     // w3, w4 finalized

    // Row 2: + a2 * a[3..7] into w5..w9 (x8..x12) -> w10 (x17)
    mul     x13, x21, x22
    mul     x14, x21, x23
    mul     x15, x21, x24
    mul     x16, x21, x25
    adds    x8,  x8,  x13           // w5
    adcs    x9,  x9,  x14           // w6
    adcs    x10, x10, x15           // w7
    adcs    x11, x11, x16           // w8
    mul     x13, x21, x26
    adcs    x12, x12, x13           // w9
    adc     x17, xzr, xzr           // w10
    umulh   x13, x21, x22
    umulh   x14, x21, x23
    umulh   x15, x21, x24
    umulh   x16, x21, x25
    adds    x9,  x9,  x13           // w6
    adcs    x10, x10, x14           // w7
    adcs    x11, x11, x15           // w8
    adcs    x12, x12, x16           // w9
    umulh   x13, x21, x26
    adc     x17, x17, x13           // w10
    stp     x8,  x9,  [sp, #32]     // w5, w6 finalized

    // Row 3: + a3 * a[4..7] into w7..w10 (x10, x11, x12, x17) -> w11 (x27)
    mul     x13, x22, x23
    mul     x14, x22, x24
    mul     x15, x22, x25
    mul     x16, x22, x26
    adds    x10, x10, x13           // w7
    adcs    x11, x11, x14           // w8
    adcs    x12, x12, x15           // w9
    adcs    x17, x17, x16           // w10
    adc     x27, xzr, xzr           // w11
    umulh   x13, x22, x23
    umulh   x14, x22, x24
    umulh   x15, x22, x25
    umulh   x16, x22, x26
    adds    x11, x11, x13           // w8
    adcs    x12, x12, x14           // w9
    adcs    x17, x17, x15           // w10
    adc     x27, x27, x16           // w11

    // Row 4: + a4 * a[5..7] into w9..w11 (x12, x17, x27) -> w12 (x28)
    mul     x13, x23, x24
    mul     x14, x23, x25
    mul     x15, x23, x26
    adds    x12, x12, x13           // w9
    adcs    x17, x17, x14           // w10
    adcs    x27, x27, x15           // w11
    adc     x28, xzr, xzr           // w12
    umulh   x13, x23, x24
    umulh   x14, x23, x25
    umulh   x15, x23, x26
    adds    x17, x17, x13           // w10
    adcs    x27, x27, x14           // w11
    adc     x28, x28, x15           // w12

    // Row 5: + a5 * a[6..7] into w11..w12 (x27, x28) -> w13 (x1)
    mul     x13, x24, x25
    mul     x14, x24, x26
    adds    x27, x27, x13           // w11
    adcs    x28, x28, x14           // w12
    adc     x1,  xzr, xzr           // w13
    umulh   x13, x24, x25
    umulh   x14, x24, x26
    adds    x28, x28, x13           // w12
    adc     x1,  x1,  x14           // w13

    // Row 6: + a6 * a7 into w13 (x1) -> w14 (x15)
    mul     x13, x25, x26
    umulh   x14, x25, x26
    adds    x1,  x1,  x13           // w13
    adc     x15, x14, xzr           // w14

    // -------------------------------------------------------------------------
    // Double w1..w14 -> (w1..w15) and add 8 diagonal squares a[0..7]^2!
    // Reload w1..w6 into x5, x6, x7, x8, x9, x13 (all 15 limbs live in regs!)
    // Map: w1=x5, w2=x6, w3=x7, w4=x8, w5=x9, w6=x13, w7=x10,
    //      w8=x11, w9=x12, w10=x17, w11=x27, w12=x28, w13=x1, w14=x15, w15=x16
    // -------------------------------------------------------------------------
    ldp     x5,  x6,  [sp, #0]
    ldp     x7,  x8,  [sp, #16]
    ldp     x9,  x13, [sp, #32]

    adds    x5,  x5,  x5            // 2*w1
    adcs    x6,  x6,  x6            // 2*w2
    adcs    x7,  x7,  x7            // 2*w3
    adcs    x8,  x8,  x8            // 2*w4
    adcs    x9,  x9,  x9            // 2*w5
    adcs    x13, x13, x13           // 2*w6
    adcs    x10, x10, x10           // 2*w7
    adcs    x11, x11, x11           // 2*w8
    adcs    x12, x12, x12           // 2*w9
    adcs    x17, x17, x17           // 2*w10
    adcs    x27, x27, x27           // 2*w11
    adcs    x28, x28, x28           // 2*w12
    adcs    x1,  x1,  x1            // 2*w13
    adcs    x15, x15, x15           // 2*w14
    adc     x16, xzr, xzr           // w15

    // Add 8 diagonal squares a[0..7]^2 (mul/umulh do NOT modify NZCV flags!)
    mul     x4,  x19, x19           // w0 = lo(a0^2)
    umulh   x14, x19, x19
    adds    x5,  x5,  x14           // w1 += hi(a0^2)
    mul     x14, x20, x20
    adcs    x6,  x6,  x14           // w2 += lo(a1^2)
    umulh   x14, x20, x20
    adcs    x7,  x7,  x14           // w3 += hi(a1^2)
    mul     x14, x21, x21
    adcs    x8,  x8,  x14           // w4 += lo(a2^2)
    umulh   x14, x21, x21
    adcs    x9,  x9,  x14           // w5 += hi(a2^2)
    mul     x14, x22, x22
    adcs    x13, x13, x14           // w6 += lo(a3^2)
    umulh   x14, x22, x22
    adcs    x10, x10, x14           // w7 += hi(a3^2)
    mul     x14, x23, x23
    adcs    x11, x11, x14           // w8 += lo(a4^2)
    umulh   x14, x23, x23
    adcs    x12, x12, x14           // w9 += hi(a4^2)
    mul     x14, x24, x24
    adcs    x17, x17, x14           // w10 += lo(a5^2)
    umulh   x14, x24, x24
    adcs    x27, x27, x14           // w11 += hi(a5^2)
    mul     x14, x25, x25
    adcs    x28, x28, x14           // w12 += lo(a6^2)
    umulh   x14, x25, x25
    adcs    x1,  x1,  x14           // w13 += hi(a6^2)
    mul     x14, x26, x26
    adcs    x15, x15, x14           // w14 += lo(a7^2)
    umulh   x14, x26, x26
    adc     x16, x16, x14           // w15 += hi(a7^2)

    // Save upper half w[8..15] to [sp, #0..#63], place lower half w[0..7] in x4..x11
    stp     x11, x12, [sp, #0]
    stp     x17, x27, [sp, #16]
    stp     x28, x1,  [sp, #32]
    stp     x15, x16, [sp, #48]
    mov     x11, x10                // w7
    mov     x10, x13                // w6

    // Fall through into shared 8-round zero-load Montgomery reduction tail!
L_mont_red8_tail:
    // Inputs: x0 = out, x2 = mod, x3 = inv, x4..x11 = w[0..7], [sp, #0..#63] = w[8..15]
    ldp     x19, x20, [x2, #0]
    ldp     x21, x22, [x2, #16]
    ldp     x23, x24, [x2, #32]
    ldp     x25, x26, [x2, #48]

    // 8 unrolled zero-load deferred-carry reduction rounds (rotating x4..x11 in place!)
    MONT_RED8_STEP x4,  x5,  x6,  x7,  x8,  x9,  x10, x11
    MONT_RED8_STEP x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MONT_RED8_STEP x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MONT_RED8_STEP x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MONT_RED8_STEP x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MONT_RED8_STEP x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MONT_RED8_STEP x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MONT_RED8_STEP x11, x4,  x5,  x6,  x7,  x8,  x9,  x10

    // Add upper 512 bits w[8..15] from stack -> (x4..x11, carry=x17) < 2*mod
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

    // Branchless constant-time conditional subtraction of mod (m0..m7 still in x19..x26!)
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

    ldp     x27, x28, [sp, #128]
    ldp     x25, x26, [sp, #112]
    ldp     x23, x24, [sp, #96]
    ldp     x21, x22, [sp, #80]
    ldp     x19, x20, [sp, #64]
    add     sp, sp, #144
    ret

// -----------------------------------------------------------------------------
// void fsus_mont_sqrn8_arm64(uint64_t acc[8], const uint64_t mod[8],
//                            uint64_t inv, uint64_t count)
//   Performs `count` (>= 1) repeated 512-bit Montgomery squarings in-place,
//   keeping acc[0..7] in registers across iterations (zero redundant prologue/epilogue!).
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
    stp     x0,  x3,  [sp, #144]    // save out ptr and loop counter

    // x1 = mod, x2 = inv -> align registers with L_mont_red8_tail: x2 = mod, x3 = inv
    mov     x4,  x1
    mov     x3,  x2
    mov     x2,  x4

    // Load initial acc[0..7] into x19..x26
    ldp     x19, x20, [x0, #0]
    ldp     x21, x22, [x0, #16]
    ldp     x23, x24, [x0, #32]
    ldp     x25, x26, [x0, #48]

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

    // Double + add 8 diagonal squares
    ldp     x5,  x6,  [sp, #0]
    ldp     x7,  x8,  [sp, #16]
    ldp     x9,  x13, [sp, #32]
    adds    x5,  x5,  x5
    adcs    x6,  x6,  x6
    adcs    x7,  x7,  x7
    adcs    x8,  x8,  x8
    adcs    x9,  x9,  x9
    adcs    x13, x13, x13
    adcs    x10, x10, x10
    adcs    x11, x11, x11
    adcs    x12, x12, x12
    adcs    x17, x17, x17
    adcs    x27, x27, x27
    adcs    x28, x28, x28
    adcs    x1,  x1,  x1
    adcs    x15, x15, x15
    adc     x16, xzr, xzr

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

    MONT_RED8_STEP x4,  x5,  x6,  x7,  x8,  x9,  x10, x11
    MONT_RED8_STEP x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MONT_RED8_STEP x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MONT_RED8_STEP x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MONT_RED8_STEP x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MONT_RED8_STEP x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MONT_RED8_STEP x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MONT_RED8_STEP x11, x4,  x5,  x6,  x7,  x8,  x9,  x10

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

    // Branchless conditional sub mod directly into x19..x26 for the next squaring!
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
// Macro: 1 row of 8x8 schoolbook multiply-accumulate with b0..b7 in x19..x26
//   Loads a[i] from [x1, #off], adds a[i] * b[0..7] into (t0..t7),
//   stores completed low limb t0 to [sp, #off], leaves carry top in t0!
// -----------------------------------------------------------------------------
.macro MUL8_ROW off, t0, t1, t2, t3, t4, t5, t6, t7
    ldr     x12, [x1, #\off]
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
    str     \t0, [sp, #\off]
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

// -----------------------------------------------------------------------------
// void fsus_mont_mul8_arm64(uint64_t out[8], const uint64_t a[8],
//                           const uint64_t b[8], const uint64_t mod[8], uint64_t inv)
//   x0 = out, x1 = a, x2 = b, x3 = mod, x4 = inv. Requires a, b < mod < 2^512.
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mont_mul8_arm64)
SYM(fsus_mont_mul8_arm64):
    sub     sp, sp, #144
    stp     x19, x20, [sp, #64]
    stp     x21, x22, [sp, #80]
    stp     x23, x24, [sp, #96]
    stp     x25, x26, [sp, #112]
    stp     x27, x28, [sp, #128]

    // Load b[0..7] ONCE into x19..x26, shift (mod, inv) -> (x2, x3) for tail!
    ldp     x19, x20, [x2, #0]
    ldp     x21, x22, [x2, #16]
    ldp     x23, x24, [x2, #32]
    ldp     x25, x26, [x2, #48]
    mov     x2,  x3                 // x2 = mod
    mov     x3,  x4                 // x3 = inv

    // Row 0: a[0] * b[0..7] -> store w[0] to [sp, #0], leave w[1..8] in x5..x11, x4
    ldr     x12, [x1, #0]
    mul     x13, x12, x19
    mul     x5,  x12, x20
    mul     x6,  x12, x21
    mul     x7,  x12, x22
    mul     x8,  x12, x23
    mul     x9,  x12, x24
    mul     x10, x12, x25
    mul     x11, x12, x26
    str     x13, [sp, #0]
    umulh   x13, x12, x19
    umulh   x14, x12, x20
    umulh   x15, x12, x21
    umulh   x16, x12, x22
    adds    x5,  x5,  x13
    adcs    x6,  x6,  x14
    adcs    x7,  x7,  x15
    adcs    x8,  x8,  x16
    umulh   x13, x12, x23
    umulh   x14, x12, x24
    umulh   x15, x12, x25
    umulh   x16, x12, x26
    adcs    x9,  x9,  x13
    adcs    x10, x10, x14
    adcs    x11, x11, x15
    adc     x4,  x16, xzr

    // Rows 1..7 (rotating accumulator x5..x11, x4; stores w[1..7] to [sp, #8..#56])
    MUL8_ROW 8,  x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MUL8_ROW 16, x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MUL8_ROW 24, x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MUL8_ROW 32, x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MUL8_ROW 40, x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MUL8_ROW 48, x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MUL8_ROW 56, x11, x4,  x5,  x6,  x7,  x8,  x9,  x10

    // Now [sp, #0..#63] = w[0..7] and (x4..x11) = w[8..15]!
    // Swap w[0..7] -> (x4..x11) and w[8..15] -> [sp, #0..#63] via scratch regs x12..x17, x27, x28
    ldp     x12, x13, [sp, #0]
    ldp     x14, x15, [sp, #16]
    ldp     x16, x17, [sp, #32]
    ldp     x27, x28, [sp, #48]
    stp     x4,  x5,  [sp, #0]
    stp     x6,  x7,  [sp, #16]
    stp     x8,  x9,  [sp, #32]
    stp     x10, x11, [sp, #48]
    mov     x4,  x12
    mov     x5,  x13
    mov     x6,  x14
    mov     x7,  x15
    mov     x8,  x16
    mov     x9,  x17
    mov     x10, x27
    mov     x11, x28

    b       L_mont_red8_tail

// =============================================================================
// 1024-Bit (16-Limb) Constant-Time ARM64 Montgomery Mul, Sqr & SqrN
//   - Used directly by RSA-2048 CRT (p, q = 1024-bit) & RFC 9474 Blind RSA-PSS.
//   - 2-stripe 8-limb resident multiply / 3-part symmetric squaring
//     (A^2 = A_lo^2 + 2^513 * A_lo * A_hi + 2^1024 * A_hi^2 = 136 muls)
//   - 2-pass 8-limb block Montgomery reduction (loads mod[0..15] only twice,
//     tracks exact 1-bit top carry w'[32] for all 0 <= a, b < mod < 2^1024!)
//   - Strictly avoids x18, zero secret-dependent branches/memory accesses.
//
// Stack frame (496 bytes, 16-byte aligned):
//   [sp,   #0..#255] : w[0..31] (32-limb product / working accumulator)
//   [sp, #256..#319] : q[0..7] / p[0..7] / sqr8 6-limb spill
//   [sp, #320..#383] : diff[0..7] for branchless conditional subtraction
//   [sp, #384..#463] : saved callee-saved x19..x28
//   [sp, #464]       : out ptr
//   [sp, #472]       : a ptr (sqr16/sqrn16)
//   [sp, #480]       : mod ptr
//   [sp, #488]       : remaining extra squarings (0 for mul16/sqr16, count-1 for sqrn16)
// =============================================================================

.macro MONT_RED8_STEP_Q qoff, r0, r1, r2, r3, r4, r5, r6, r7
    mul     x12, \r0, x3
    str     x12, [sp, #\qoff]
    mul     x13, x12, x19
    mul     x14, x12, x20
    mul     x15, x12, x21
    mul     x16, x12, x22
    adds    xzr, \r0, x13
    adcs    \r1, \r1, x14
    adcs    \r2, \r2, x15
    adcs    \r3, \r3, x16
    mul     x13, x12, x23
    mul     x14, x12, x24
    mul     x15, x12, x25
    mul     x16, x12, x26
    adcs    \r4, \r4, x13
    adcs    \r5, \r5, x14
    adcs    \r6, \r6, x15
    adcs    \r7, \r7, x16
    adc     \r0, xzr, xzr
    umulh   x13, x12, x19
    umulh   x14, x12, x20
    umulh   x15, x12, x21
    umulh   x16, x12, x22
    adds    \r1, \r1, x13
    adcs    \r2, \r2, x14
    adcs    \r3, \r3, x15
    adcs    \r4, \r4, x16
    umulh   x13, x12, x23
    umulh   x14, x12, x24
    umulh   x15, x12, x25
    umulh   x16, x12, x26
    adcs    \r5, \r5, x13
    adcs    \r6, \r6, x14
    adcs    \r7, \r7, x15
    adc     \r0, \r0, x16
.endm

.macro MUL8_ROW_AT base, a_off, out_off, t0, t1, t2, t3, t4, t5, t6, t7
    ldr     x12, [\base, #\a_off]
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

// Adds a_i * (x19..x26) into (t0..t7), then accumulates completed limb t0 + x27 into [sp, #acc_off]
// leaving carry-out in x27 (guaranteed in {0, 1}) and upper carry in t0.
.macro MUL8_ROW_ACC base, a_off, acc_off, t0, t1, t2, t3, t4, t5, t6, t7
    ldr     x12, [\base, #\a_off]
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
    ldr     x13, [sp, #\acc_off]
    adds    x13, x13, \t0
    adc     x14, xzr, xzr
    adds    x13, x13, x27
    adc     x27, x14, xzr
    str     x13, [sp, #\acc_off]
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

// Computes 8-limb square of (x19..x26) -> 16 limbs stored at [sp, #out_off..#out_off+120].
// Uses [sp, #256..#303] as 6-limb temp spill. Preserves x0, x2, x3, x19..x26.
.macro SQR8_REG_TO_STACK out_off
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
    stp     x4,  x5,  [sp, #256]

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
    stp     x6,  x7,  [sp, #272]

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
    stp     x8,  x9,  [sp, #288]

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

    // Double w1..w14 and add 8 diagonal squares
    ldp     x5,  x6,  [sp, #256]
    ldp     x7,  x8,  [sp, #272]
    ldp     x9,  x13, [sp, #288]
    adds    x5,  x5,  x5
    adcs    x6,  x6,  x6
    adcs    x7,  x7,  x7
    adcs    x8,  x8,  x8
    adcs    x9,  x9,  x9
    adcs    x13, x13, x13
    adcs    x10, x10, x10
    adcs    x11, x11, x11
    adcs    x12, x12, x12
    adcs    x17, x17, x17
    adcs    x27, x27, x27
    adcs    x28, x28, x28
    adcs    x1,  x1,  x1
    adcs    x15, x15, x15
    adc     x16, xzr, xzr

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

// -----------------------------------------------------------------------------
// void fsus_mont_sqr16_arm64(uint64_t out[16], const uint64_t a[16],
//                            const uint64_t mod[16], uint64_t inv)
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mont_sqr16_arm64)
SYM(fsus_mont_sqr16_arm64):
    sub     sp, sp, #496
    stp     x19, x20, [sp, #384]
    stp     x21, x22, [sp, #400]
    stp     x23, x24, [sp, #416]
    stp     x25, x26, [sp, #432]
    stp     x27, x28, [sp, #448]
    stp     x0,  x1,  [sp, #464]    // out, a
    stp     x2,  xzr, [sp, #480]    // mod, extra_count = 0

    // Load a[0..7] into x19..x26 and fall into shared squaring body!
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
    sub     sp, sp, #496
    stp     x19, x20, [sp, #384]
    stp     x21, x22, [sp, #400]
    stp     x23, x24, [sp, #416]
    stp     x25, x26, [sp, #432]
    stp     x27, x28, [sp, #448]
    sub     x4,  x3,  #1            // remaining extra iterations = count - 1
    stp     x0,  x0,  [sp, #464]    // out = acc, a = acc
    stp     x1,  x4,  [sp, #480]    // mod, extra_count
    mov     x3,  x2                 // x3 = inv
    mov     x2,  x1                 // x2 = mod
    mov     x1,  x0                 // x1 = acc

    ldp     x19, x20, [x1, #0]
    ldp     x21, x22, [x1, #16]
    ldp     x23, x24, [x1, #32]
    ldp     x25, x26, [x1, #48]

L_sqr16_body_lo_loaded:
    // 1. A_lo^2 -> w[0..15] ([sp, #0..#120])
    SQR8_REG_TO_STACK 0

    // 2. A_hi^2 -> w[16..31] ([sp, #128..#248]); keeps A_hi resident in x19..x26!
    ldr     x1,  [sp, #472]
    ldp     x19, x20, [x1, #64]
    ldp     x21, x22, [x1, #80]
    ldp     x23, x24, [x1, #96]
    ldp     x25, x26, [x1, #112]
    SQR8_REG_TO_STACK 128

    // 3. A_lo * A_hi -> p[0..7] at [sp, #256..#312], p[8..15] in (x4..x11)
    //    (A_hi is STILL resident in x19..x26!)
    ldr     x1,  [sp, #472]
    ldr     x12, [x1, #0]
    mul     x13, x12, x19
    mul     x5,  x12, x20
    mul     x6,  x12, x21
    mul     x7,  x12, x22
    mul     x8,  x12, x23
    mul     x9,  x12, x24
    mul     x10, x12, x25
    mul     x11, x12, x26
    str     x13, [sp, #256]
    umulh   x13, x12, x19
    umulh   x14, x12, x20
    umulh   x15, x12, x21
    umulh   x16, x12, x22
    adds    x5,  x5,  x13
    adcs    x6,  x6,  x14
    adcs    x7,  x7,  x15
    adcs    x8,  x8,  x16
    umulh   x13, x12, x23
    umulh   x14, x12, x24
    umulh   x15, x12, x25
    umulh   x16, x12, x26
    adcs    x9,  x9,  x13
    adcs    x10, x10, x14
    adcs    x11, x11, x15
    adc     x4,  x16, xzr

    MUL8_ROW_AT x1, 8,  264, x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MUL8_ROW_AT x1, 16, 272, x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MUL8_ROW_AT x1, 24, 280, x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MUL8_ROW_AT x1, 32, 288, x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MUL8_ROW_AT x1, 40, 296, x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MUL8_ROW_AT x1, 48, 304, x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MUL8_ROW_AT x1, 56, 312, x11, x4,  x5,  x6,  x7,  x8,  x9,  x10

    // 4. Double p[0..15] -> 17 limbs: (x12..x17, x27, x28, x4..x11, x1)
    ldp     x12, x13, [sp, #256]
    ldp     x14, x15, [sp, #272]
    ldp     x16, x17, [sp, #288]
    ldp     x27, x28, [sp, #304]
    adds    x12, x12, x12
    adcs    x13, x13, x13
    adcs    x14, x14, x14
    adcs    x15, x15, x15
    adcs    x16, x16, x16
    adcs    x17, x17, x17
    adcs    x27, x27, x27
    adcs    x28, x28, x28
    adcs    x4,  x4,  x4
    adcs    x5,  x5,  x5
    adcs    x6,  x6,  x6
    adcs    x7,  x7,  x7
    adcs    x8,  x8,  x8
    adcs    x9,  x9,  x9
    adcs    x10, x10, x10
    adcs    x11, x11, x11
    adc     x1,  xzr, xzr

    // 5. Add 2*(A_lo*A_hi) into w[8..31] (ldp/stp preserve NZCV carry chain!)
    ldp     x19, x20, [sp, #64]
    ldp     x21, x22, [sp, #80]
    ldp     x23, x24, [sp, #96]
    ldp     x25, x26, [sp, #112]
    adds    x19, x19, x12
    adcs    x20, x20, x13
    adcs    x21, x21, x14
    adcs    x22, x22, x15
    adcs    x23, x23, x16
    adcs    x24, x24, x17
    adcs    x25, x25, x27
    adcs    x26, x26, x28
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

    // Fall through into shared 2-pass 8-limb block Montgomery reduction!
L_mont_red16_tail:
    // Inputs: [sp, #0..#255] = w[0..31], x2 = mod, x3 = inv, [sp, #464] = out, [sp, #488] = extra_count

    // --- Pass 1: Reduce w[0..7] with mod[0..7], accumulate Q_0 * mod[8..15] + C_1 into w[8..31] + x28 ---
    ldp     x19, x20, [x2, #0]
    ldp     x21, x22, [x2, #16]
    ldp     x23, x24, [x2, #32]
    ldp     x25, x26, [x2, #48]
    ldp     x4,  x5,  [sp, #0]
    ldp     x6,  x7,  [sp, #16]
    ldp     x8,  x9,  [sp, #32]
    ldp     x10, x11, [sp, #48]

    MONT_RED8_STEP_Q 256, x4,  x5,  x6,  x7,  x8,  x9,  x10, x11
    MONT_RED8_STEP_Q 264, x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MONT_RED8_STEP_Q 272, x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MONT_RED8_STEP_Q 280, x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MONT_RED8_STEP_Q 288, x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MONT_RED8_STEP_Q 296, x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MONT_RED8_STEP_Q 304, x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MONT_RED8_STEP_Q 312, x11, x4,  x5,  x6,  x7,  x8,  x9,  x10

    // Load mod[8..15] ONCE; accumulate C_1 (x4..x11) + Q_0[0..7] * mod[8..15] into w[8..15]
    ldp     x19, x20, [x2, #64]
    ldp     x21, x22, [x2, #80]
    ldp     x23, x24, [x2, #96]
    ldp     x25, x26, [x2, #112]
    mov     x27, xzr
    MUL8_ROW_ACC sp, 256, 64,  x4,  x5,  x6,  x7,  x8,  x9,  x10, x11
    MUL8_ROW_ACC sp, 264, 72,  x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MUL8_ROW_ACC sp, 272, 80,  x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MUL8_ROW_ACC sp, 280, 88,  x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MUL8_ROW_ACC sp, 288, 96,  x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MUL8_ROW_ACC sp, 296, 104, x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MUL8_ROW_ACC sp, 304, 112, x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MUL8_ROW_ACC sp, 312, 120, x11, x4,  x5,  x6,  x7,  x8,  x9,  x10

    // Add upper 8 limbs (x4..x11) + carry x27 into w[16..23] and propagate through w[24..31] -> x28 (w'[32])
    cmp     x27, #1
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
    adc     x28, xzr, xzr

    // --- Pass 2: Reduce w'[8..15] with mod[0..7], accumulate Q_1 * mod[8..15] + C_2 into w'[16..31] + x28 ---
    ldp     x19, x20, [x2, #0]
    ldp     x21, x22, [x2, #16]
    ldp     x23, x24, [x2, #32]
    ldp     x25, x26, [x2, #48]
    ldp     x4,  x5,  [sp, #64]
    ldp     x6,  x7,  [sp, #80]
    ldp     x8,  x9,  [sp, #96]
    ldp     x10, x11, [sp, #112]

    MONT_RED8_STEP_Q 256, x4,  x5,  x6,  x7,  x8,  x9,  x10, x11
    MONT_RED8_STEP_Q 264, x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MONT_RED8_STEP_Q 272, x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MONT_RED8_STEP_Q 280, x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MONT_RED8_STEP_Q 288, x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MONT_RED8_STEP_Q 296, x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MONT_RED8_STEP_Q 304, x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MONT_RED8_STEP_Q 312, x11, x4,  x5,  x6,  x7,  x8,  x9,  x10

    ldp     x19, x20, [x2, #64]
    ldp     x21, x22, [x2, #80]
    ldp     x23, x24, [x2, #96]
    ldp     x25, x26, [x2, #112]
    mov     x27, xzr
    MUL8_ROW_ACC sp, 256, 128, x4,  x5,  x6,  x7,  x8,  x9,  x10, x11
    MUL8_ROW_ACC sp, 264, 136, x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MUL8_ROW_ACC sp, 272, 144, x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MUL8_ROW_ACC sp, 280, 152, x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MUL8_ROW_ACC sp, 288, 160, x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MUL8_ROW_ACC sp, 296, 168, x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MUL8_ROW_ACC sp, 304, 176, x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MUL8_ROW_ACC sp, 312, 184, x11, x4,  x5,  x6,  x7,  x8,  x9,  x10

    // Add upper 8 limbs (x4..x11) + carry x27 into w'[24..31] -> res[8..15] in (x4..x11), c_final in x17!
    cmp     x27, #1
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
    adc     x17, x28, xzr           // c_final = carry_out + w'[32] in {0, 1}

    // Save res[8..15] to [sp, #192..#248]; compute branchless CT conditional subtraction res - mod!
    stp     x4,  x5,  [sp, #192]
    stp     x6,  x7,  [sp, #208]
    stp     x8,  x9,  [sp, #224]
    stp     x10, x11, [sp, #240]

    ldp     x4,  x5,  [sp, #128]
    ldp     x6,  x7,  [sp, #144]
    ldp     x8,  x9,  [sp, #160]
    ldp     x10, x11, [sp, #176]
    ldp     x19, x20, [x2, #0]
    ldp     x21, x22, [x2, #16]
    ldp     x23, x24, [x2, #32]
    ldp     x25, x26, [x2, #48]

    subs    x12, x4,  x19
    sbcs    x13, x5,  x20
    sbcs    x14, x6,  x21
    sbcs    x15, x7,  x22
    sbcs    x16, x8,  x23
    sbcs    x27, x9,  x24
    sbcs    x28, x10, x25
    sbcs    x1,  x11, x26
    stp     x12, x13, [sp, #320]
    stp     x14, x15, [sp, #336]
    stp     x16, x27, [sp, #352]
    stp     x28, x1,  [sp, #368]

    ldp     x4,  x5,  [sp, #192]
    ldp     x6,  x7,  [sp, #208]
    ldp     x8,  x9,  [sp, #224]
    ldp     x10, x11, [sp, #240]
    ldp     x19, x20, [x2, #64]
    ldp     x21, x22, [x2, #80]
    ldp     x23, x24, [x2, #96]
    ldp     x25, x26, [x2, #112]

    sbcs    x12, x4,  x19
    sbcs    x13, x5,  x20
    sbcs    x14, x6,  x21
    sbcs    x15, x7,  x22
    sbcs    x16, x8,  x23
    sbcs    x27, x9,  x24
    sbcs    x28, x10, x25
    sbcs    x1,  x11, x26
    sbcs    xzr, x17, xzr           // C == 1 (cs) iff res >= mod

    ldr     x0,  [sp, #464]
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
    ldr     x12, [sp, #488]
    cbz     x12, L_mont16_epilogue
    sub     x12, x12, #1
    str     x12, [sp, #488]
    b       L_sqr16_body_lo_loaded

L_mont16_epilogue:
    ldp     x27, x28, [sp, #448]
    ldp     x25, x26, [sp, #432]
    ldp     x23, x24, [sp, #416]
    ldp     x21, x22, [sp, #400]
    ldp     x19, x20, [sp, #384]
    add     sp, sp, #496
L_sqrn16_zero:
    ret

// -----------------------------------------------------------------------------
// void fsus_mont_mul16_arm64(uint64_t out[16], const uint64_t a[16],
//                            const uint64_t b[16], const uint64_t mod[16], uint64_t inv)
//   x0 = out, x1 = a, x2 = b, x3 = mod, x4 = inv. Requires a, b < mod < 2^1024.
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mont_mul16_arm64)
SYM(fsus_mont_mul16_arm64):
    sub     sp, sp, #496
    stp     x19, x20, [sp, #384]
    stp     x21, x22, [sp, #400]
    stp     x23, x24, [sp, #416]
    stp     x25, x26, [sp, #432]
    stp     x27, x28, [sp, #448]
    stp     x0,  x1,  [sp, #464]    // out, a
    stp     x3,  xzr, [sp, #480]    // mod, extra_count = 0
    mov     x3,  x4                 // x3 = inv

    // Stripe 0: a[0..15] * b[0..7] -> w[0..23] ([sp, #0..#184])
    ldp     x19, x20, [x2, #0]
    ldp     x21, x22, [x2, #16]
    ldp     x23, x24, [x2, #32]
    ldp     x25, x26, [x2, #48]

    ldr     x12, [x1, #0]
    mul     x13, x12, x19
    mul     x5,  x12, x20
    mul     x6,  x12, x21
    mul     x7,  x12, x22
    mul     x8,  x12, x23
    mul     x9,  x12, x24
    mul     x10, x12, x25
    mul     x11, x12, x26
    str     x13, [sp, #0]
    umulh   x13, x12, x19
    umulh   x14, x12, x20
    umulh   x15, x12, x21
    umulh   x16, x12, x22
    adds    x5,  x5,  x13
    adcs    x6,  x6,  x14
    adcs    x7,  x7,  x15
    adcs    x8,  x8,  x16
    umulh   x13, x12, x23
    umulh   x14, x12, x24
    umulh   x15, x12, x25
    umulh   x16, x12, x26
    adcs    x9,  x9,  x13
    adcs    x10, x10, x14
    adcs    x11, x11, x15
    adc     x4,  x16, xzr

    MUL8_ROW_AT x1, 8,   8,   x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MUL8_ROW_AT x1, 16,  16,  x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MUL8_ROW_AT x1, 24,  24,  x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MUL8_ROW_AT x1, 32,  32,  x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MUL8_ROW_AT x1, 40,  40,  x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MUL8_ROW_AT x1, 48,  48,  x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MUL8_ROW_AT x1, 56,  56,  x11, x4,  x5,  x6,  x7,  x8,  x9,  x10
    MUL8_ROW_AT x1, 64,  64,  x4,  x5,  x6,  x7,  x8,  x9,  x10, x11
    MUL8_ROW_AT x1, 72,  72,  x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MUL8_ROW_AT x1, 80,  80,  x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MUL8_ROW_AT x1, 88,  88,  x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MUL8_ROW_AT x1, 96,  96,  x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MUL8_ROW_AT x1, 104, 104, x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MUL8_ROW_AT x1, 112, 112, x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MUL8_ROW_AT x1, 120, 120, x11, x4,  x5,  x6,  x7,  x8,  x9,  x10
    stp     x4,  x5,  [sp, #128]
    stp     x6,  x7,  [sp, #144]
    stp     x8,  x9,  [sp, #160]
    stp     x10, x11, [sp, #176]

    // Stripe 1: + a[0..15] * b[8..15] into w[8..23] and write w[24..31]
    ldp     x19, x20, [x2, #64]
    ldp     x21, x22, [x2, #80]
    ldp     x23, x24, [x2, #96]
    ldp     x25, x26, [x2, #112]
    ldr     x2,  [sp, #480]         // x2 = mod (ready for L_mont_red16_tail!)

    ldr     x12, [x1, #0]
    mul     x13, x12, x19
    mul     x5,  x12, x20
    mul     x6,  x12, x21
    mul     x7,  x12, x22
    mul     x8,  x12, x23
    mul     x9,  x12, x24
    mul     x10, x12, x25
    mul     x11, x12, x26
    ldr     x14, [sp, #64]
    adds    x14, x14, x13
    adc     x27, xzr, xzr
    str     x14, [sp, #64]
    umulh   x13, x12, x19
    umulh   x14, x12, x20
    umulh   x15, x12, x21
    umulh   x16, x12, x22
    adds    x5,  x5,  x13
    adcs    x6,  x6,  x14
    adcs    x7,  x7,  x15
    adcs    x8,  x8,  x16
    umulh   x13, x12, x23
    umulh   x14, x12, x24
    umulh   x15, x12, x25
    umulh   x16, x12, x26
    adcs    x9,  x9,  x13
    adcs    x10, x10, x14
    adcs    x11, x11, x15
    adc     x4,  x16, xzr

    MUL8_ROW_ACC x1, 8,   72,  x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MUL8_ROW_ACC x1, 16,  80,  x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MUL8_ROW_ACC x1, 24,  88,  x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MUL8_ROW_ACC x1, 32,  96,  x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MUL8_ROW_ACC x1, 40,  104, x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MUL8_ROW_ACC x1, 48,  112, x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MUL8_ROW_ACC x1, 56,  120, x11, x4,  x5,  x6,  x7,  x8,  x9,  x10
    MUL8_ROW_ACC x1, 64,  128, x4,  x5,  x6,  x7,  x8,  x9,  x10, x11
    MUL8_ROW_ACC x1, 72,  136, x5,  x6,  x7,  x8,  x9,  x10, x11, x4
    MUL8_ROW_ACC x1, 80,  144, x6,  x7,  x8,  x9,  x10, x11, x4,  x5
    MUL8_ROW_ACC x1, 88,  152, x7,  x8,  x9,  x10, x11, x4,  x5,  x6
    MUL8_ROW_ACC x1, 96,  160, x8,  x9,  x10, x11, x4,  x5,  x6,  x7
    MUL8_ROW_ACC x1, 104, 168, x9,  x10, x11, x4,  x5,  x6,  x7,  x8
    MUL8_ROW_ACC x1, 112, 176, x10, x11, x4,  x5,  x6,  x7,  x8,  x9
    MUL8_ROW_ACC x1, 120, 184, x11, x4,  x5,  x6,  x7,  x8,  x9,  x10

    adds    x4,  x4,  x27
    adcs    x5,  x5,  xzr
    adcs    x6,  x6,  xzr
    adcs    x7,  x7,  xzr
    adcs    x8,  x8,  xzr
    adcs    x9,  x9,  xzr
    adcs    x10, x10, xzr
    adc     x11, x11, xzr
    stp     x4,  x5,  [sp, #192]
    stp     x6,  x7,  [sp, #208]
    stp     x8,  x9,  [sp, #224]
    stp     x10, x11, [sp, #240]

    b       L_mont_red16_tail

#endif // __aarch64__

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
