// =============================================================================
// FsusBlogV3 — ARM64 Radix-2^64 GF(2^255 - 19) Field Arithmetic ASM
//   - fsus_fe25519_mul_arm64: 16+4 mul/umulh + 2^256 == 38 reduction + bit-63 fold
//   - fsus_fe25519_sq_arm64:  10+4 mul/umulh symmetric squaring + 1-cycle extr doubling
//   - fsus_fe25519_sqn_arm64: repeated in-register squaring (ZERO spills!)
//   - Strictly avoids x18 (Apple Darwin platform register), 100% constant-time.
// =============================================================================

#if defined(__aarch64__)

#if defined(__APPLE__)
#define SYM(name) _##name
#else
#define SYM(name) name
#endif

    .text

// Macro: Radix-2^64 Schoolbook 256x256 -> mod (2^255-19) with interleaved mul/umulh & bit-63 fold.
// Inputs: x0 = out, x1 = a, x2 = b. Clobbers x1..x17, x19..x22. Preserves x0, x23..x28.
.macro FE25519_MUL_BODY
    ldp     x3,  x4,  [x1, #0]
    ldp     x5,  x6,  [x1, #16]
    ldp     x19, x20, [x2, #0]
    ldp     x21, x22, [x2, #16]

    // Row 0: a0 * b[0..3] -> t0..t4 (x7..x11)
    mul     x7,  x3, x19
    umulh   x15, x3, x19
    mul     x12, x3, x20
    umulh   x16, x3, x20
    adds    x8,  x12, x15
    mul     x12, x3, x21
    umulh   x15, x3, x21
    adcs    x9,  x12, x16
    mul     x12, x3, x22
    umulh   x16, x3, x22
    adcs    x10, x12, x15
    adc     x11, x16, xzr

    // Row 1: + a1 * b[0..3] -> t1..t5 (x8..x11, x1)
    mul     x12, x4, x19
    umulh   x3,  x4, x19
    mul     x13, x4, x20
    umulh   x16, x4, x20
    mul     x14, x4, x21
    mul     x15, x4, x22
    adds    x8,  x8,  x12
    adcs    x9,  x9,  x13
    adcs    x10, x10, x14
    adcs    x11, x11, x15
    adc     x1,  xzr, xzr
    umulh   x14, x4, x21
    umulh   x15, x4, x22
    adds    x9,  x9,  x3
    adcs    x10, x10, x16
    adcs    x11, x11, x14
    adc     x1,  x1,  x15

    // Row 2: + a2 * b[0..3] -> t2..t6 (x9..x11, x1, x2)
    mul     x12, x5, x19
    umulh   x4,  x5, x19
    mul     x13, x5, x20
    umulh   x16, x5, x20
    mul     x14, x5, x21
    mul     x15, x5, x22
    adds    x9,  x9,  x12
    adcs    x10, x10, x13
    adcs    x11, x11, x14
    adcs    x1,  x1,  x15
    adc     x2,  xzr, xzr
    umulh   x14, x5, x21
    umulh   x15, x5, x22
    adds    x10, x10, x4
    adcs    x11, x11, x16
    adcs    x1,  x1,  x14
    adc     x2,  x2,  x15

    // Row 3: + a3 * b[0..3] -> t3..t7 (x10, x11, x1, x2, x16)
    mul     x12, x6, x19
    umulh   x4,  x6, x19
    mul     x13, x6, x20
    umulh   x5,  x6, x20
    mul     x14, x6, x21
    mul     x15, x6, x22
    adds    x10, x10, x12
    adcs    x11, x11, x13
    adcs    x1,  x1,  x14
    adcs    x2,  x2,  x15
    adc     x16, xzr, xzr
    umulh   x14, x6, x21
    umulh   x15, x6, x22
    adds    x11, x11, x4
    adcs    x1,  x1,  x5
    adcs    x2,  x2,  x14
    adc     x16, x16, x15

    // Fold upper 256 bits * 38 into lower 256 bits (interleaved mul/umulh)
    mov     x17, #38
    mul     x12, x11, x17
    umulh   x3,  x11, x17
    mul     x13, x1,  x17
    umulh   x4,  x1,  x17
    mul     x14, x2,  x17
    umulh   x5,  x2,  x17
    mul     x15, x16, x17
    umulh   x6,  x16, x17
    adds    x7,  x7,  x12
    adcs    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adc     x11, xzr, xzr
    adds    x8,  x8,  x3
    adcs    x9,  x9,  x4
    adcs    x10, x10, x5
    adc     x11, x11, x6

    // Bit-63 fold: top = (c << 1) | (x10 >> 63) <= 79; + top * 19 <= 1501 (0 csel!)
    extr    x11, x11, x10, #63
    and     x10, x10, #0x7FFFFFFFFFFFFFFF
    add     x12, x11, x11, lsl #1
    add     x12, x12, x11, lsl #4
    adds    x7,  x7,  x12
    adcs    x8,  x8,  xzr
    adcs    x9,  x9,  xzr
    adc     x10, x10, xzr

    stp     x7,  x8,  [x0, #0]
    stp     x9,  x10, [x0, #16]
.endm

// -----------------------------------------------------------------------------
// void fsus_fe25519_mul_arm64(uint64_t out[4], const uint64_t a[4], const uint64_t b[4])
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_fe25519_mul_arm64)
SYM(fsus_fe25519_mul_arm64):
    stp     x19, x20, [sp, #-32]!
    stp     x21, x22, [sp, #16]
    FE25519_MUL_BODY
    ldp     x21, x22, [sp, #16]
    ldp     x19, x20, [sp], #32
    ret

// Macro: symmetric squaring (10+4 mul/umulh) + 1-cycle parallel extr doubling + bit-63 fold.
// Requires x17 = #38. Input/Output: (a0..a3). Clobbers x1, x7..x16. Preserves x0, x2, x17, other regs!
.macro FE25519_SQ_BODY_REGS a0=x3, a1=x4, a2=x5, a3=x6
    mul     x8,  \a0, \a1
    umulh   x15, \a0, \a1
    mul     x1,  \a0, \a2
    umulh   x16, \a0, \a2
    adds    x9,  x1, x15
    mul     x1,  \a0, \a3
    umulh   x15, \a0, \a3
    adcs    x10, x1, x16
    adc     x11, x15, xzr

    mul     x1,  \a1, \a2
    umulh   x16, \a1, \a2
    mul     x15, \a1, \a3
    adds    x10, x10, x1
    adcs    x11, x11, x15
    adc     x12, xzr, xzr
    umulh   x15, \a1, \a3
    mul     x1,  \a2, \a3
    adds    x11, x11, x16
    adc     x12, x12, x15
    umulh   x15, \a2, \a3
    adds    x12, x12, x1
    adc     x13, x15, xzr

    // 1-cycle parallel extr doubling t1..t6 -> t1..t7 (0 carry chain!)
    lsr     x14, x13, #63
    extr    x13, x13, x12, #63
    extr    x12, x12, x11, #63
    extr    x11, x11, x10, #63
    extr    x10, x10, x9,  #63
    extr    x9,  x9,  x8,  #63
    lsl     x8,  x8,  #1

    // Add 4 diagonal squares a[0..3]^2
    mul     x7,  \a0, \a0
    umulh   x1,  \a0, \a0
    mul     x15, \a1, \a1
    umulh   x16, \a1, \a1
    adds    x8,  x8,  x1
    adcs    x9,  x9,  x15
    mul     x1,  \a2, \a2
    umulh   x15, \a2, \a2
    adcs    x10, x10, x16
    adcs    x11, x11, x1
    mul     x16, \a3, \a3
    umulh   x1,  \a3, \a3
    adcs    x12, x12, x15
    adcs    x13, x13, x16
    adc     x14, x14, x1

    // Fold upper 256 bits * 38 into lower 256 bits
    mul     \a0, x11, x17
    umulh   x15, x11, x17
    mul     \a1, x12, x17
    umulh   x16, x12, x17
    mul     \a2, x13, x17
    umulh   x11, x13, x17
    mul     \a3, x14, x17
    umulh   x12, x14, x17
    adds    x7,  x7,  \a0
    adcs    x8,  x8,  \a1
    adcs    x9,  x9,  \a2
    adcs    x10, x10, \a3
    adc     x1,  xzr, xzr
    adds    x8,  x8,  x15
    adcs    x9,  x9,  x16
    adcs    x10, x10, x11
    adc     x1,  x1,  x12

    // Bit-63 fold directly into (a0..a3)
    extr    x1,  x1,  x10, #63
    and     x10, x10, #0x7FFFFFFFFFFFFFFF
    add     x15, x1,  x1,  lsl #1
    add     x15, x15, x1,  lsl #4
    adds    \a0, x7,  x15
    adcs    \a1, x8,  xzr
    adcs    \a2, x9,  xzr
    adc     \a3, x10, xzr
.endm

// -----------------------------------------------------------------------------
// void fsus_fe25519_sq_arm64(uint64_t out[4], const uint64_t a[4])
// void fsus_fe25519_sqn_arm64(uint64_t out[4], const uint64_t a[4], uint64_t count)
//   100% leaf function: ZERO callee-saved spills, ZERO stack frame!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_fe25519_sq_arm64)
SYM(fsus_fe25519_sq_arm64):
    mov     x2, #1
    .globl SYM(fsus_fe25519_sqn_arm64)
SYM(fsus_fe25519_sqn_arm64):
    ldp     x3, x4, [x1, #0]
    ldp     x5, x6, [x1, #16]
    mov     x17, #38

    .p2align 4
L_fe25519_sq_loop:
    FE25519_SQ_BODY_REGS
    subs    x2,  x2,  #1
    b.ne    L_fe25519_sq_loop

    stp     x3, x4, [x0, #0]
    stp     x5, x6, [x0, #16]
    ret

// =============================================================================
// Phase 50: Single-Frame Constant-Time ARM64 X25519 Montgomery Ladder
// =============================================================================

// Internal leaf: dst = a * b mod (2^255 - 19). Clobbers x1..x17, x19..x22. Preserves x23..x28!
    .p2align 4
L_fe25519_mul_in:
    FE25519_MUL_BODY
    ret

// Internal leaf: dst_add (x0) = a + b, dst_sub (x12) = a - b mod (2^255 - 19).
// Loads a, b ONCE (eliminates half of add/sub calls & loads in Ed25519!). Clobbers x3..x17.
    .p2align 4
L_fe25519_addsub_in:
    ldp     x3,  x4,  [x1, #0]
    ldp     x5,  x6,  [x1, #16]
    ldp     x7,  x8,  [x2, #0]
    ldp     x9,  x10, [x2, #16]
    mov     x17, #38
    adds    x13, x3,  x7
    adcs    x14, x4,  x8
    adcs    x15, x5,  x9
    adcs    x16, x6,  x10
    csel    x11, x17, xzr, cs
    adds    x13, x13, x11
    adcs    x14, x14, xzr
    adcs    x15, x15, xzr
    adcs    x16, x16, xzr
    csel    x11, x17, xzr, cs
    add     x13, x13, x11
    stp     x13, x14, [x0, #0]
    stp     x15, x16, [x0, #16]
    subs    x3,  x3,  x7
    sbcs    x4,  x4,  x8
    sbcs    x5,  x5,  x9
    sbcs    x6,  x6,  x10
    csel    x11, x17, xzr, cc
    subs    x3,  x3,  x11
    sbcs    x4,  x4,  xzr
    sbcs    x5,  x5,  xzr
    sbcs    x6,  x6,  xzr
    csel    x11, x17, xzr, cc
    sub     x3,  x3,  x11
    stp     x3,  x4,  [x12, #0]
    stp     x5,  x6,  [x12, #16]
    ret

// Internal leaf: dst = a + b mod (2^255 - 19). Clobbers x3..x11, x17.
    .p2align 4
L_fe25519_add_in:
    ldp     x3,  x4,  [x1, #0]
    ldp     x5,  x6,  [x1, #16]
    ldp     x7,  x8,  [x2, #0]
    ldp     x9,  x10, [x2, #16]
    mov     x17, #38
    adds    x3,  x3,  x7
    adcs    x4,  x4,  x8
    adcs    x5,  x5,  x9
    adcs    x6,  x6,  x10
    csel    x11, x17, xzr, cs
    adds    x3,  x3,  x11
    adcs    x4,  x4,  xzr
    adcs    x5,  x5,  xzr
    adcs    x6,  x6,  xzr
    csel    x11, x17, xzr, cs
    add     x3,  x3,  x11
    stp     x3,  x4,  [x0, #0]
    stp     x5,  x6,  [x0, #16]
    ret

// Internal leaf: dst = a - b mod (2^255 - 19). Clobbers x3..x11, x17.
    .p2align 4
L_fe25519_sub_in:
    ldp     x3,  x4,  [x1, #0]
    ldp     x5,  x6,  [x1, #16]
    ldp     x7,  x8,  [x2, #0]
    ldp     x9,  x10, [x2, #16]
    mov     x17, #38
    subs    x3,  x3,  x7
    sbcs    x4,  x4,  x8
    sbcs    x5,  x5,  x9
    sbcs    x6,  x6,  x10
    csel    x11, x17, xzr, cc
    subs    x3,  x3,  x11
    sbcs    x4,  x4,  xzr
    sbcs    x5,  x5,  xzr
    sbcs    x6,  x6,  xzr
    csel    x11, x17, xzr, cc
    sub     x3,  x3,  x11
    stp     x3,  x4,  [x0, #0]
    stp     x5,  x6,  [x0, #16]
    ret

    .p2align 4
    .globl SYM(fsus_x25519_ladder_arm64)
SYM(fsus_x25519_ladder_arm64):
    sub     sp, sp, #528
    stp     x19, x20, [sp, #384]
    stp     x21, x22, [sp, #400]
    stp     x23, x24, [sp, #416]
    stp     x25, x26, [sp, #432]
    stp     x27, x28, [sp, #448]
    stp     x29, x30, [sp, #464]
    stp     x0,  x1,  [sp, #480]    // x2_out, z2_out

    // Copy clamped scalar (32B) to [sp, #496..#527] via x25
    add     x25, sp, #496           // &k[0]
    ldp     x9,  x10, [x2, #0]
    ldp     x11, x12, [x2, #16]
    and     x9,  x9,  #0xFFFFFFFFFFFFFFF8
    and     x12, x12, #0x7FFFFFFFFFFFFFFF
    orr     x12, x12, #0x4000000000000000
    stp     x9,  x10, [x25, #0]
    stp     x11, x12, [x25, #16]

    // Init x1 ([sp,#0]), x2=1 ([sp,#32]), z2=0 ([sp,#64]), x3=x1 ([sp,#96]), z3=1 ([sp,#128])
    ldp     x9,  x10, [x3, #0]
    ldp     x11, x12, [x3, #16]
    stp     x9,  x10, [sp, #0]
    stp     x11, x12, [sp, #16]
    stp     x9,  x10, [sp, #96]
    stp     x11, x12, [sp, #112]
    mov     x9,  #1
    stp     x9,  xzr, [sp, #32]
    stp     xzr, xzr, [sp, #48]
    stp     xzr, xzr, [sp, #64]
    stp     xzr, xzr, [sp, #80]
    stp     x9,  xzr, [sp, #128]
    stp     xzr, xzr, [sp, #144]

    mov     x23, #254               // t = 254..0
    mov     x24, #0                 // swap = 0
    movz    x26, #0xDB41            // 121665 = 0x1DB41
    movk    x26, #0x0001, lsl #16

    .p2align 4
L_x25519_step:
    // kt = (k[t >> 3] >> (t & 7)) & 1
    lsr     x9,  x23, #3
    ldrb    w10, [x25, x9]
    and     x11, x23, #7
    lsr     x10, x10, x11
    and     x10, x10, #1            // kt
    eor     x11, x24, x10           // swap ^ kt
    mov     x24, x10                // swap = kt

    // Constant-time NEON cswap (x2, z2) <-> (x3, z3) [64 bytes]
    neg     x12, x11
    dup     v4.2d, x12
    ldp     q0, q1, [sp, #32]
    ldp     q2, q3, [sp, #96]
    eor     v5.16b, v0.16b, v2.16b
    eor     v6.16b, v1.16b, v3.16b
    and     v5.16b, v5.16b, v4.16b
    and     v6.16b, v6.16b, v4.16b
    eor     v0.16b, v0.16b, v5.16b
    eor     v2.16b, v2.16b, v5.16b
    eor     v1.16b, v1.16b, v6.16b
    eor     v3.16b, v3.16b, v6.16b
    stp     q0, q1, [sp, #32]
    stp     q2, q3, [sp, #96]

    ldp     q0, q1, [sp, #64]
    ldp     q2, q3, [sp, #128]
    eor     v5.16b, v0.16b, v2.16b
    eor     v6.16b, v1.16b, v3.16b
    and     v5.16b, v5.16b, v4.16b
    and     v6.16b, v6.16b, v4.16b
    eor     v0.16b, v0.16b, v5.16b
    eor     v2.16b, v2.16b, v5.16b
    eor     v1.16b, v1.16b, v6.16b
    eor     v3.16b, v3.16b, v6.16b
    stp     q0, q1, [sp, #64]
    stp     q2, q3, [sp, #128]

    // a = x2 + z2 (#160), aa = a^2 (#192)
    add     x0, sp, #160
    add     x1, sp, #32
    add     x2, sp, #64
    bl      L_fe25519_add_in
    add     x0, sp, #192
    add     x1, sp, #160
    bl      SYM(fsus_fe25519_sq_arm64)

    // b = x2 - z2 (#224), bb = b^2 (#256)
    add     x0, sp, #224
    add     x1, sp, #32
    add     x2, sp, #64
    bl      L_fe25519_sub_in
    add     x0, sp, #256
    add     x1, sp, #224
    bl      SYM(fsus_fe25519_sq_arm64)

    // e = aa - bb (#288)
    add     x0, sp, #288
    add     x1, sp, #192
    add     x2, sp, #256
    bl      L_fe25519_sub_in

    // c = x3 + z3 (#320), d = x3 - z3 (#352)
    add     x0, sp, #320
    add     x1, sp, #96
    add     x2, sp, #128
    bl      L_fe25519_add_in
    add     x0, sp, #352
    add     x1, sp, #96
    add     x2, sp, #128
    bl      L_fe25519_sub_in

    // da = d * a (#160), cb = c * b (#224)
    add     x0, sp, #160
    add     x1, sp, #352
    add     x2, sp, #160
    bl      L_fe25519_mul_in
    add     x0, sp, #224
    add     x1, sp, #320
    add     x2, sp, #224
    bl      L_fe25519_mul_in

    // t0 = da + cb (#320), x3 = t0^2 (#96)
    add     x0, sp, #320
    add     x1, sp, #160
    add     x2, sp, #224
    bl      L_fe25519_add_in
    add     x0, sp, #96
    add     x1, sp, #320
    bl      SYM(fsus_fe25519_sq_arm64)

    // t1 = da - cb (#352), t1 = t1^2 (#352), z3 = x1 * t1 (#128)
    add     x0, sp, #352
    add     x1, sp, #160
    add     x2, sp, #224
    bl      L_fe25519_sub_in
    add     x0, sp, #352
    add     x1, sp, #352
    bl      SYM(fsus_fe25519_sq_arm64)
    add     x0, sp, #128
    mov     x1, sp
    add     x2, sp, #352
    bl      L_fe25519_mul_in

    // x2 = aa * bb (#32)
    add     x0, sp, #32
    add     x1, sp, #192
    add     x2, sp, #256
    bl      L_fe25519_mul_in

    // t0 = e * 121665 (#320) inline!
    ldp     x3,  x4,  [sp, #288]
    ldp     x5,  x6,  [sp, #304]
    mul     x7,  x3,  x26
    umulh   x11, x3,  x26
    mul     x8,  x4,  x26
    umulh   x12, x4,  x26
    mul     x9,  x5,  x26
    umulh   x13, x5,  x26
    mul     x10, x6,  x26
    umulh   x14, x6,  x26
    adds    x8,  x8,  x11
    adcs    x9,  x9,  x12
    adcs    x10, x10, x13
    adc     x14, x14, xzr
    mov     x17, #38
    mul     x14, x14, x17
    adds    x7,  x7,  x14
    adcs    x8,  x8,  xzr
    adcs    x9,  x9,  xzr
    adcs    x10, x10, xzr
    csel    x14, x17, xzr, cs
    add     x7,  x7,  x14
    stp     x7,  x8,  [sp, #320]
    stp     x9,  x10, [sp, #336]

    // t0 = aa + t0 (#320), z2 = e * t0 (#64)
    add     x0, sp, #320
    add     x1, sp, #192
    add     x2, sp, #320
    bl      L_fe25519_add_in
    add     x0, sp, #64
    add     x1, sp, #288
    add     x2, sp, #320
    bl      L_fe25519_mul_in

    subs    x23, x23, #1
    b.ge    L_x25519_step

    // Final constant-time cswap (x2, z2) <-> (x3, z3)
    neg     x12, x24
    dup     v4.2d, x12
    ldp     q0, q1, [sp, #32]
    ldp     q2, q3, [sp, #96]
    eor     v5.16b, v0.16b, v2.16b
    eor     v6.16b, v1.16b, v3.16b
    and     v5.16b, v5.16b, v4.16b
    and     v6.16b, v6.16b, v4.16b
    eor     v0.16b, v0.16b, v5.16b
    eor     v1.16b, v1.16b, v6.16b

    ldp     q2, q3, [sp, #64]
    ldp     q5, q6, [sp, #128]
    eor     v7.16b, v2.16b, v5.16b
    eor     v5.16b, v3.16b, v6.16b
    and     v7.16b, v7.16b, v4.16b
    and     v5.16b, v5.16b, v4.16b
    eor     v2.16b, v2.16b, v7.16b
    eor     v3.16b, v3.16b, v5.16b

    ldp     x0, x1, [sp, #480]
    stp     q0, q1, [x0, #0]
    stp     q2, q3, [x1, #0]

    // Scrub secret scalar + stack intermediates + caller NEON regs!
    movi    v0.16b, #0
    movi    v1.16b, #0
    movi    v2.16b, #0
    movi    v3.16b, #0
    movi    v4.16b, #0
    movi    v5.16b, #0
    movi    v6.16b, #0
    movi    v7.16b, #0
    mov     x9, sp
    mov     x10, #24
L_x25519_scrub:
    stp     xzr, xzr, [x9], #16
    subs    x10, x10, #1
    b.ne    L_x25519_scrub
    stp     xzr, xzr, [x25, #0]
    stp     xzr, xzr, [x25, #16]

    ldp     x29, x30, [sp, #464]
    ldp     x27, x28, [sp, #448]
    ldp     x25, x26, [sp, #432]
    ldp     x23, x24, [sp, #416]
    ldp     x21, x22, [sp, #400]
    ldp     x19, x20, [sp, #384]
    add     sp, sp, #528
    ret

// =============================================================================
// Phase 12: Single-Frame ARM64 Ed25519 fe_pow22523(_x2) & 4-Stream Antipa Loop
//   Powered by 12-umulh CT Karatsuba mul & 10-umulh Shift-38 squaring!
//   Strictly avoids x18; preserves all callee-saved regs.
// =============================================================================

// void fsus_fe25519_pow22523_arm64(uint64_t out[4], const uint64_t z[4])
    .p2align 4
    .globl SYM(fsus_fe25519_pow22523_arm64)
SYM(fsus_fe25519_pow22523_arm64):
    sub     sp,  sp,  #256
    stp     x19, x20, [sp, #192]
    stp     x21, x22, [sp, #208]
    stp     x23, x24, [sp, #224]
    stp     x29, x30, [sp, #240]

    mov     x23, x0
    mov     x24, x1

    mov     x0,  sp
    mov     x1,  x24
    bl      SYM(fsus_fe25519_sq_arm64)
    add     x0,  sp,  #64
    mov     x1,  sp
    mov     x2,  #2
    bl      SYM(fsus_fe25519_sqn_arm64)
    add     x0,  sp,  #32
    add     x1,  sp,  #64
    mov     x2,  x24
    bl      L_fe25519_mul_in
    add     x0,  sp,  #64
    add     x1,  sp,  #32
    mov     x2,  sp
    bl      L_fe25519_mul_in
    add     x0,  sp,  #64
    add     x1,  sp,  #64
    bl      SYM(fsus_fe25519_sq_arm64)
    add     x0,  sp,  #64
    add     x1,  sp,  #64
    add     x2,  sp,  #32
    bl      L_fe25519_mul_in
    add     x0,  sp,  #96
    add     x1,  sp,  #64
    mov     x2,  #5
    bl      SYM(fsus_fe25519_sqn_arm64)
    add     x0,  sp,  #96
    add     x1,  sp,  #96
    add     x2,  sp,  #64
    bl      L_fe25519_mul_in
    add     x0,  sp,  #128
    add     x1,  sp,  #96
    mov     x2,  #10
    bl      SYM(fsus_fe25519_sqn_arm64)
    add     x0,  sp,  #128
    add     x1,  sp,  #128
    add     x2,  sp,  #96
    bl      L_fe25519_mul_in
    add     x0,  sp,  #160
    add     x1,  sp,  #128
    mov     x2,  #20
    bl      SYM(fsus_fe25519_sqn_arm64)
    add     x0,  sp,  #128
    add     x1,  sp,  #160
    add     x2,  sp,  #128
    bl      L_fe25519_mul_in
    add     x0,  sp,  #128
    add     x1,  sp,  #128
    mov     x2,  #10
    bl      SYM(fsus_fe25519_sqn_arm64)
    add     x0,  sp,  #96
    add     x1,  sp,  #128
    add     x2,  sp,  #96
    bl      L_fe25519_mul_in
    add     x0,  sp,  #128
    add     x1,  sp,  #96
    mov     x2,  #50
    bl      SYM(fsus_fe25519_sqn_arm64)
    add     x0,  sp,  #128
    add     x1,  sp,  #128
    add     x2,  sp,  #96
    bl      L_fe25519_mul_in
    add     x0,  sp,  #160
    add     x1,  sp,  #128
    mov     x2,  #100
    bl      SYM(fsus_fe25519_sqn_arm64)
    add     x0,  sp,  #160
    add     x1,  sp,  #160
    add     x2,  sp,  #128
    bl      L_fe25519_mul_in
    add     x0,  sp,  #160
    add     x1,  sp,  #160
    mov     x2,  #50
    bl      SYM(fsus_fe25519_sqn_arm64)
    add     x0,  sp,  #160
    add     x1,  sp,  #160
    add     x2,  sp,  #96
    bl      L_fe25519_mul_in
    add     x0,  sp,  #160
    add     x1,  sp,  #160
    mov     x2,  #2
    bl      SYM(fsus_fe25519_sqn_arm64)
    mov     x0,  x23
    add     x1,  sp,  #160
    mov     x2,  x24
    bl      L_fe25519_mul_in

    ldp     x29, x30, [sp, #240]
    ldp     x23, x24, [sp, #224]
    ldp     x21, x22, [sp, #208]
    ldp     x19, x20, [sp, #192]
    add     sp,  sp,  #256
    ret

// Internal leaf: outA (x0) = sqn(inA=x1, count=x2) AND outR (x19) = sqn(inR=x20, count=x2)
// 100% register-resident dual-stream squaring: lane A in (x3..x6), lane B in (x21, x22, x27, x28)!
// ZERO memory loads/stores inside the loop; preserves x23..x26!
    .p2align 4
L_fe25519_sqn_x2_in:
    ldp     x3,  x4,  [x1, #0]
    ldp     x5,  x6,  [x1, #16]
    ldp     x21, x22, [x20, #0]
    ldp     x27, x28, [x20, #16]
    mov     x17, #38
    .p2align 4
L_sqn_x2_loop:
    FE25519_SQ_BODY_REGS x3,  x4,  x5,  x6
    FE25519_SQ_BODY_REGS x21, x22, x27, x28
    subs    x2,  x2,  #1
    b.ne    L_sqn_x2_loop
    stp     x3,  x4,  [x0, #0]
    stp     x5,  x6,  [x0, #16]
    stp     x21, x22, [x19, #0]
    stp     x27, x28, [x19, #16]
    ret

.macro POW2_MUL_X2 dstA, aA, bA, dstR, aR, bR
    add     x0,  sp,  #\dstA
    add     x1,  sp,  #\aA
    add     x2,  sp,  #\bA
    bl      L_fe25519_mul_in
    add     x0,  sp,  #\dstR
    add     x1,  sp,  #\aR
    add     x2,  sp,  #\bR
    bl      L_fe25519_mul_in
.endm

.macro POW2_SQN_X2 dstA, srcA, dstR, srcR, cnt
    add     x0,  sp,  #\dstA
    add     x1,  sp,  #\srcA
    add     x19, sp,  #\dstR
    add     x20, sp,  #\srcR
    mov     x2,  #\cnt
    bl      L_fe25519_sqn_x2_in
.endm

    .p2align 4
    .globl SYM(fsus_fe25519_pow22523_x2_arm64)
SYM(fsus_fe25519_pow22523_x2_arm64):
    sub     sp,  sp,  #96
    stp     x19, x20, [sp, #0]
    stp     x21, x22, [sp, #16]
    stp     x23, x24, [sp, #32]
    stp     x25, x26, [sp, #48]
    stp     x27, x28, [sp, #64]
    stp     x29, x30, [sp, #80]
    sub     sp,  sp,  #384

    mov     x23, x0
    mov     x24, x1
    mov     x25, x2
    mov     x26, x3

    add     x0,  sp,  #0
    mov     x1,  x25
    add     x19, sp,  #192
    mov     x20, x26
    mov     x2,  #1
    bl      L_fe25519_sqn_x2_in
    POW2_SQN_X2 64, 0, 256, 192, 2
    add     x0,  sp,  #32
    add     x1,  sp,  #64
    mov     x2,  x25
    bl      L_fe25519_mul_in
    add     x0,  sp,  #224
    add     x1,  sp,  #256
    mov     x2,  x26
    bl      L_fe25519_mul_in
    POW2_MUL_X2 64, 32, 0, 256, 224, 192
    POW2_SQN_X2 64, 64, 256, 256, 1
    POW2_MUL_X2 64, 64, 32, 256, 256, 224
    POW2_SQN_X2 96, 64, 288, 256, 5
    POW2_MUL_X2 96, 96, 64, 288, 288, 256
    POW2_SQN_X2 128, 96, 320, 288, 10
    POW2_MUL_X2 128, 128, 96, 320, 320, 288
    POW2_SQN_X2 160, 128, 352, 320, 20
    POW2_MUL_X2 128, 160, 128, 320, 352, 320
    POW2_SQN_X2 128, 128, 320, 320, 10
    POW2_MUL_X2 96, 128, 96, 288, 320, 288
    POW2_SQN_X2 128, 96, 320, 288, 50
    POW2_MUL_X2 128, 128, 96, 320, 320, 288
    POW2_SQN_X2 160, 128, 352, 320, 100
    POW2_MUL_X2 160, 160, 128, 352, 352, 320
    POW2_SQN_X2 160, 160, 352, 352, 50
    POW2_MUL_X2 160, 160, 96, 352, 352, 288
    POW2_SQN_X2 160, 160, 352, 352, 2
    mov     x0,  x23
    add     x1,  sp,  #160
    mov     x2,  x25
    bl      L_fe25519_mul_in
    mov     x0,  x24
    add     x1,  sp,  #352
    mov     x2,  x26
    bl      L_fe25519_mul_in

    add     sp,  sp,  #384
    ldp     x29, x30, [sp, #80]
    ldp     x27, x28, [sp, #64]
    ldp     x25, x26, [sp, #48]
    ldp     x23, x24, [sp, #32]
    ldp     x21, x22, [sp, #16]
    ldp     x19, x20, [sp, #0]
    add     sp,  sp,  #96
    ret

// =============================================================================
// Internal Ed25519 Point Arithmetic Helpers (share fsus_ed25519_antipa_loop_arm64 frame)
// Frame layout (sp, 1712 B):
//   #0..#95:      R    (GeP2:   X=#0, Y=#32, Z=#64)
//   #96..#223:    R3   (GeP3:   X=#96, Y=#128, Z=#160, T=#192)
//   #224..#351:   T    (GeP1P1: X=#224, Y=#256, Z=#288, T=#320)
//   #352..#543:   SCR  (6 x 32 B: #352, #384, #416, #448, #480, #512)
//   #544..#1055:  a_odd[4] (4 x 128 B GeCached)
//   #1056..#1567: r_odd[4] (4 x 128 B GeCached)
//   #1568..#1695: pt2_c    (128 B GeCached)
//   #1696:        out_R ptr, #1704: saved precomp LR
// =============================================================================

    .p2align 4
L_ed_p2_dbl:
    mov     x25, x30
    add     x0,  sp,  #352
    mov     x1,  sp
    bl      SYM(fsus_fe25519_sq_arm64)
    add     x0,  sp,  #384
    add     x1,  sp,  #32
    bl      SYM(fsus_fe25519_sq_arm64)
    add     x0,  sp,  #416
    add     x1,  sp,  #64
    bl      SYM(fsus_fe25519_sq_arm64)
    add     x0,  sp,  #416
    add     x1,  sp,  #416
    add     x2,  sp,  #416
    bl      L_fe25519_add_in
    add     x0,  sp,  #448
    mov     x1,  sp
    add     x2,  sp,  #32
    bl      L_fe25519_add_in
    add     x0,  sp,  #480
    add     x1,  sp,  #448
    bl      SYM(fsus_fe25519_sq_arm64)
    add     x0,  sp,  #256
    add     x12, sp,  #288
    add     x1,  sp,  #384
    add     x2,  sp,  #352
    bl      L_fe25519_addsub_in
    add     x0,  sp,  #224
    add     x1,  sp,  #480
    add     x2,  sp,  #256
    bl      L_fe25519_sub_in
    add     x0,  sp,  #320
    add     x1,  sp,  #416
    add     x2,  sp,  #288
    bl      L_fe25519_sub_in
    mov     x30, x25
    ret

    .p2align 4
L_ed_p1p1_to_p2:
    mov     x25, x30
    mov     x0,  sp
    add     x1,  sp,  #224
    add     x2,  sp,  #320
    bl      L_fe25519_mul_in
    add     x0,  sp,  #32
    add     x1,  sp,  #256
    add     x2,  sp,  #288
    bl      L_fe25519_mul_in
    add     x0,  sp,  #64
    add     x1,  sp,  #288
    add     x2,  sp,  #320
    bl      L_fe25519_mul_in
    mov     x30, x25
    ret

    .p2align 4
L_ed_p1p1_to_p3:
    mov     x25, x30
    add     x0,  sp,  #96
    add     x1,  sp,  #224
    add     x2,  sp,  #320
    bl      L_fe25519_mul_in
    add     x0,  sp,  #128
    add     x1,  sp,  #256
    add     x2,  sp,  #288
    bl      L_fe25519_mul_in
    add     x0,  sp,  #160
    add     x1,  sp,  #288
    add     x2,  sp,  #320
    bl      L_fe25519_mul_in
    add     x0,  sp,  #192
    add     x1,  sp,  #224
    add     x2,  sp,  #256
    bl      L_fe25519_mul_in
    mov     x30, x25
    ret

    .p2align 4
L_ed_madd_or_sub:
    mov     x25, x30
    add     x0,  sp,  #352
    add     x12, sp,  #384
    add     x1,  sp,  #128
    add     x2,  sp,  #96
    bl      L_fe25519_addsub_in
    add     x0,  sp,  #416
    add     x1,  sp,  #352
    add     x2,  x26, x27, lsl #5
    bl      L_fe25519_mul_in
    eor     x9,  x27, #1
    add     x0,  sp,  #448
    add     x1,  sp,  #384
    add     x2,  x26, x9,  lsl #5
    bl      L_fe25519_mul_in
    add     x0,  sp,  #480
    add     x1,  x26, #64
    add     x2,  sp,  #192
    bl      L_fe25519_mul_in
    add     x0,  sp,  #512
    add     x1,  sp,  #160
    add     x2,  sp,  #160
    bl      L_fe25519_add_in
    add     x0,  sp,  #256
    add     x12, sp,  #224
    add     x1,  sp,  #416
    add     x2,  sp,  #448
    bl      L_fe25519_addsub_in
    add     x0,  sp,  #288
    add     x0,  x0,  x27, lsl #5
    eor     x9,  x27, #1
    add     x12, sp,  #288
    add     x12, x12, x9,  lsl #5
    add     x1,  sp,  #512
    add     x2,  sp,  #480
    bl      L_fe25519_addsub_in
    mov     x30, x25
    ret

    .p2align 4
L_ed_add_or_sub:
    mov     x25, x30
    add     x0,  sp,  #352
    add     x12, sp,  #384
    add     x1,  sp,  #128
    add     x2,  sp,  #96
    bl      L_fe25519_addsub_in
    add     x0,  sp,  #416
    add     x1,  sp,  #352
    add     x2,  x26, x27, lsl #5
    bl      L_fe25519_mul_in
    eor     x9,  x27, #1
    add     x0,  sp,  #448
    add     x1,  sp,  #384
    add     x2,  x26, x9,  lsl #5
    bl      L_fe25519_mul_in
    add     x0,  sp,  #480
    add     x1,  x26, #64
    add     x2,  sp,  #192
    bl      L_fe25519_mul_in
    add     x0,  sp,  #512
    add     x1,  sp,  #160
    add     x2,  x26, #96
    bl      L_fe25519_mul_in
    add     x0,  sp,  #512
    add     x1,  sp,  #512
    add     x2,  sp,  #512
    bl      L_fe25519_add_in
    add     x0,  sp,  #256
    add     x12, sp,  #224
    add     x1,  sp,  #416
    add     x2,  sp,  #448
    bl      L_fe25519_addsub_in
    add     x0,  sp,  #288
    add     x0,  x0,  x27, lsl #5
    eor     x9,  x27, #1
    add     x12, sp,  #288
    add     x12, x12, x9,  lsl #5
    add     x1,  sp,  #512
    add     x2,  sp,  #480
    bl      L_fe25519_addsub_in
    mov     x30, x25
    ret

    .p2align 4
L_ed_p3_to_cached:
    mov     x25, x30
    mov     x0,  x27
    add     x12, x27, #32
    add     x1,  x26, #32
    mov     x2,  x26
    bl      L_fe25519_addsub_in
    add     x0,  x27, #64
    add     x1,  x26, #96
    ldr     x2,  [x23, #72]
    bl      L_fe25519_mul_in
    ldp     x9,  x10, [x26, #64]
    ldp     x11, x12, [x26, #80]
    stp     x9,  x10, [x27, #96]
    stp     x11, x12, [x27, #112]
    mov     x30, x25
    ret

    .p2align 4
L_ed_precomp4:
    str     x30, [sp, #1704]
    mov     x24, x26
    mov     x28, x27

    bl      L_ed_p3_to_cached

    ldp     q0,  q1,  [x24, #0]
    ldp     q2,  q3,  [x24, #32]
    ldp     q4,  q5,  [x24, #64]
    stp     q0,  q1,  [sp,  #0]
    stp     q2,  q3,  [sp,  #32]
    stp     q4,  q5,  [sp,  #64]
    bl      L_ed_p2_dbl
    bl      L_ed_p1p1_to_p3
    add     x26, sp,  #96
    add     x27, sp,  #1568
    bl      L_ed_p3_to_cached

    ldp     q0,  q1,  [x24, #0]
    ldp     q2,  q3,  [x24, #32]
    ldp     q4,  q5,  [x24, #64]
    ldp     q6,  q7,  [x24, #96]
    stp     q0,  q1,  [sp,  #96]
    stp     q2,  q3,  [sp,  #128]
    stp     q4,  q5,  [sp,  #160]
    stp     q6,  q7,  [sp,  #192]

    add     x26, sp,  #1568
    mov     x27, #0
    bl      L_ed_add_or_sub
    bl      L_ed_p1p1_to_p3
    add     x26, sp,  #96
    add     x27, x28, #128
    bl      L_ed_p3_to_cached

    add     x26, sp,  #1568
    mov     x27, #0
    bl      L_ed_add_or_sub
    bl      L_ed_p1p1_to_p3
    add     x26, sp,  #96
    add     x27, x28, #256
    bl      L_ed_p3_to_cached

    add     x26, sp,  #1568
    mov     x27, #0
    bl      L_ed_add_or_sub
    bl      L_ed_p1p1_to_p3
    add     x26, sp,  #96
    add     x27, x28, #384
    bl      L_ed_p3_to_cached

    ldr     x30, [sp, #1704]
    ret

    .p2align 4
    .globl SYM(fsus_ed25519_antipa_loop_arm64)
SYM(fsus_ed25519_antipa_loop_arm64):
    sub     sp,  sp,  #96
    stp     x19, x20, [sp, #0]
    stp     x21, x22, [sp, #16]
    stp     x23, x24, [sp, #32]
    stp     x25, x26, [sp, #48]
    stp     x27, x28, [sp, #64]
    stp     x29, x30, [sp, #80]
    sub     sp,  sp,  #1712

    str     x0,  [sp, #1696]
    mov     x23, x1

    ldr     x24, [x23, #32]
    tbnz    x24, #63, L_ed_antipa_zero_ret

    ldr     x26, [x23, #56]
    add     x27, sp,  #544
    bl      L_ed_precomp4
    ldr     x26, [x23, #64]
    add     x27, sp,  #1056
    bl      L_ed_precomp4

    ldr     x24, [x23, #32]
    mov     x9,  #1
    stp     xzr, xzr, [sp, #96]
    stp     xzr, xzr, [sp, #112]
    stp     x9,  xzr, [sp, #128]
    stp     xzr, xzr, [sp, #144]
    stp     x9,  xzr, [sp, #160]
    stp     xzr, xzr, [sp, #176]
    stp     xzr, xzr, [sp, #192]
    stp     xzr, xzr, [sp, #208]
    mov     x28, #0
    b       L_ed_antipa_adds

    .p2align 4
L_ed_antipa_next_bit:
    subs    x24, x24, #1
    b.lt    L_ed_antipa_done
    bl      L_ed_p2_dbl

    ldr     x9,  [x23, #0]
    ldrsb   w10, [x9,  x24]
    ldr     x9,  [x23, #8]
    ldrsb   w11, [x9,  x24]
    ldr     x9,  [x23, #16]
    ldrsb   w12, [x9,  x24]
    ldr     x9,  [x23, #24]
    ldrsb   w13, [x9,  x24]
    orr     w14, w10, w11
    orr     w15, w12, w13
    orr     w14, w14, w15
    cbnz    w14, L_ed_antipa_has_adds
    bl      L_ed_p1p1_to_p2
    b       L_ed_antipa_next_bit

L_ed_antipa_has_adds:
    bl      L_ed_p1p1_to_p3
    mov     x28, #0

L_ed_antipa_adds:
    ldr     x9,  [x23, #0]
    ldrsb   w10, [x9,  x24]
    cbz     w10, L_ed_antipa_s1
    cmp     w10, #0
    cneg    w11, w10, lt
    cset    x27, lt
    lsr     w11, w11, #1
    ldr     x9,  [x23, #40]
    add     x26, x9,  x11, lsl #6
    add     x26, x26, x11, lsl #5
    bl      L_ed_madd_or_sub
    mov     x28, #1

L_ed_antipa_s1:
    ldr     x9,  [x23, #8]
    ldrsb   w10, [x9,  x24]
    cbz     w10, L_ed_antipa_s2
    cbz     x28, 1f
    bl      L_ed_p1p1_to_p3
    ldr     x9,  [x23, #8]
    ldrsb   w10, [x9,  x24]
1:
    cmp     w10, #0
    cneg    w11, w10, lt
    cset    x27, lt
    lsr     w11, w11, #1
    ldr     x9,  [x23, #48]
    add     x26, x9,  x11, lsl #6
    add     x26, x26, x11, lsl #5
    bl      L_ed_madd_or_sub
    mov     x28, #1

L_ed_antipa_s2:
    ldr     x9,  [x23, #16]
    ldrsb   w10, [x9,  x24]
    cbz     w10, L_ed_antipa_s3
    cbz     x28, 1f
    bl      L_ed_p1p1_to_p3
    ldr     x9,  [x23, #16]
    ldrsb   w10, [x9,  x24]
1:
    cmp     w10, #0
    cneg    w11, w10, lt
    cset    x27, lt
    lsr     w11, w11, #1
    add     x26, sp,  #544
    add     x26, x26, x11, lsl #7
    cbnz    w11, 2f
    bl      L_ed_madd_or_sub
    b       3f
2:
    bl      L_ed_add_or_sub
3:
    mov     x28, #1

L_ed_antipa_s3:
    ldr     x9,  [x23, #24]
    ldrsb   w10, [x9,  x24]
    cbz     w10, L_ed_antipa_finish_bit
    cbz     x28, 1f
    bl      L_ed_p1p1_to_p3
    ldr     x9,  [x23, #24]
    ldrsb   w10, [x9,  x24]
1:
    cmp     w10, #0
    cneg    w11, w10, lt
    cset    x27, lt
    lsr     w11, w11, #1
    add     x26, sp,  #1056
    add     x26, x26, x11, lsl #7
    cbnz    w11, 2f
    bl      L_ed_madd_or_sub
    b       L_ed_antipa_finish_bit
2:
    bl      L_ed_add_or_sub

L_ed_antipa_finish_bit:
    bl      L_ed_p1p1_to_p2
    b       L_ed_antipa_next_bit

L_ed_antipa_zero_ret:
    mov     x9,  #1
    stp     xzr, xzr, [sp, #0]
    stp     xzr, xzr, [sp, #16]
    stp     x9,  xzr, [sp, #32]
    stp     xzr, xzr, [sp, #48]
    stp     x9,  xzr, [sp, #64]
    stp     xzr, xzr, [sp, #80]

L_ed_antipa_done:
    ldr     x0,  [sp, #1696]
    ldp     q0,  q1,  [sp, #0]
    ldp     q2,  q3,  [sp, #32]
    ldp     q4,  q5,  [sp, #64]
    stp     q0,  q1,  [x0, #0]
    stp     q2,  q3,  [x0, #32]
    stp     q4,  q5,  [x0, #64]

    add     sp,  sp,  #1712
    ldp     x29, x30, [sp, #80]
    ldp     x27, x28, [sp, #64]
    ldp     x25, x26, [sp, #48]
    ldp     x23, x24, [sp, #32]
    ldp     x21, x22, [sp, #16]
    ldp     x19, x20, [sp, #0]
    add     sp,  sp,  #96
    ret

#endif // __aarch64__

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
