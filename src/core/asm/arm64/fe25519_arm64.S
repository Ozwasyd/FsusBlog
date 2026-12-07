// =============================================================================
// FsusBlogV3 — ARM64 Radix-2^64 GF(2^255 - 19) Field Arithmetic ASM
//   - fsus_fe25519_mul_arm64: 16+4 mul/umulh + 2^256 == 38 reduction
//   - fsus_fe25519_sq_arm64:  10+4 mul/umulh symmetric squaring (ZERO spills!)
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

// -----------------------------------------------------------------------------
// void fsus_fe25519_mul_arm64(uint64_t out[4], const uint64_t a[4], const uint64_t b[4])
//   x0 = out, x1 = a, x2 = b. Computes out = a * b mod (2^255 - 19) in [0, 2^256 - 1].
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_fe25519_mul_arm64)
SYM(fsus_fe25519_mul_arm64):
    stp     x19, x20, [sp, #-32]!
    stp     x21, x22, [sp, #16]

    ldp     x3,  x4,  [x1, #0]      // a0, a1
    ldp     x5,  x6,  [x1, #16]     // a2, a3
    ldp     x19, x20, [x2, #0]      // b0, b1
    ldp     x21, x22, [x2, #16]     // b2, b3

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
    mul     x13, x4, x20
    mul     x14, x4, x21
    mul     x15, x4, x22
    adds    x8,  x8,  x12
    adcs    x9,  x9,  x13
    adcs    x10, x10, x14
    adcs    x11, x11, x15
    adc     x1,  xzr, xzr
    umulh   x12, x4, x19
    umulh   x13, x4, x20
    umulh   x14, x4, x21
    umulh   x15, x4, x22
    adds    x9,  x9,  x12
    adcs    x10, x10, x13
    adcs    x11, x11, x14
    adc     x1,  x1,  x15

    // Row 2: + a2 * b[0..3] -> t2..t6 (x9..x11, x1, x2)
    mul     x12, x5, x19
    mul     x13, x5, x20
    mul     x14, x5, x21
    mul     x15, x5, x22
    adds    x9,  x9,  x12
    adcs    x10, x10, x13
    adcs    x11, x11, x14
    adcs    x1,  x1,  x15
    adc     x2,  xzr, xzr
    umulh   x12, x5, x19
    umulh   x13, x5, x20
    umulh   x14, x5, x21
    umulh   x15, x5, x22
    adds    x10, x10, x12
    adcs    x11, x11, x13
    adcs    x1,  x1,  x14
    adc     x2,  x2,  x15

    // Row 3: + a3 * b[0..3] -> t3..t7 (x10, x11, x1, x2, x16)
    mul     x12, x6, x19
    mul     x13, x6, x20
    mul     x14, x6, x21
    mul     x15, x6, x22
    adds    x10, x10, x12
    adcs    x11, x11, x13
    adcs    x1,  x1,  x14
    adcs    x2,  x2,  x15
    adc     x16, xzr, xzr
    umulh   x12, x6, x19
    umulh   x13, x6, x20
    umulh   x14, x6, x21
    umulh   x15, x6, x22
    adds    x11, x11, x12
    adcs    x1,  x1,  x13
    adcs    x2,  x2,  x14
    adc     x16, x16, x15

    // Fold upper 256 bits (x11, x1, x2, x16) * 38 into lower 256 bits (x7, x8, x9, x10)
    mov     x17, #38
    mul     x12, x11, x17
    mul     x13, x1,  x17
    mul     x14, x2,  x17
    mul     x15, x16, x17
    adds    x7,  x7,  x12
    adcs    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adc     x3,  xzr, xzr           // carry_lo in {0, 1}
    umulh   x12, x11, x17
    umulh   x13, x1,  x17
    umulh   x14, x2,  x17
    umulh   x15, x16, x17
    adds    x8,  x8,  x12
    adcs    x9,  x9,  x13
    adcs    x10, x10, x14
    adc     x3,  x3,  x15           // total top carry <= 39

    // Fold top carry * 38 (<= 1482) back into (x7..x10), then single branchless +38 if carry
    mul     x3,  x3,  x17
    adds    x7,  x7,  x3
    adcs    x8,  x8,  xzr
    adcs    x9,  x9,  xzr
    adcs    x10, x10, xzr
    csel    x3,  x17, xzr, cs
    add     x7,  x7,  x3

    stp     x7,  x8,  [x0, #0]
    stp     x9,  x10, [x0, #16]

    ldp     x21, x22, [sp, #16]
    ldp     x19, x20, [sp], #32
    ret

// -----------------------------------------------------------------------------
// void fsus_fe25519_sq_arm64(uint64_t out[4], const uint64_t a[4])
// void fsus_fe25519_sqn_arm64(uint64_t out[4], const uint64_t a[4], uint64_t count)
//   100% leaf function: ZERO callee-saved spills, ZERO stack frame!
//   Uses only x0..x17 (never touches x18).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_fe25519_sq_arm64)
SYM(fsus_fe25519_sq_arm64):
    mov     x2, #1
    .globl SYM(fsus_fe25519_sqn_arm64)
SYM(fsus_fe25519_sqn_arm64):
    ldp     x3, x4, [x1, #0]        // a0, a1
    ldp     x5, x6, [x1, #16]       // a2, a3
    mov     x17, #38

    .p2align 4
L_fe25519_sq_loop:
    // 6 off-diagonal products -> t1..t6 (x8..x13)
    mul     x8,  x3, x4             // lo(a0*a1) -> t1
    umulh   x15, x3, x4
    mul     x1,  x3, x5             // lo(a0*a2)
    umulh   x16, x3, x5
    adds    x9,  x1, x15            // t2
    mul     x1,  x3, x6             // lo(a0*a3)
    umulh   x15, x3, x6
    adcs    x10, x1, x16            // t3
    adc     x11, x15, xzr           // t4

    mul     x1,  x4, x5
    mul     x15, x4, x6
    adds    x10, x10, x1
    adcs    x11, x11, x15
    adc     x12, xzr, xzr           // t5
    umulh   x1,  x4, x5
    umulh   x15, x4, x6
    adds    x11, x11, x1
    adc     x12, x12, x15

    mul     x1,  x5, x6
    umulh   x15, x5, x6
    adds    x12, x12, x1
    adc     x13, x15, xzr           // t6

    // Double off-diagonal t1..t6 -> t1..t7 (x8..x14)
    adds    x8,  x8,  x8
    adcs    x9,  x9,  x9
    adcs    x10, x10, x10
    adcs    x11, x11, x11
    adcs    x12, x12, x12
    adcs    x13, x13, x13
    adc     x14, xzr, xzr           // t7

    // Add 4 diagonal squares a[0..3]^2
    mul     x7,  x3, x3             // t0
    umulh   x1,  x3, x3
    mul     x15, x4, x4
    umulh   x16, x4, x4
    adds    x8,  x8,  x1
    adcs    x9,  x9,  x15
    mul     x1,  x5, x5
    umulh   x15, x5, x5
    adcs    x10, x10, x16
    adcs    x11, x11, x1
    mul     x16, x6, x6
    umulh   x1,  x6, x6
    adcs    x12, x12, x15
    adcs    x13, x13, x16
    adc     x14, x14, x1

    // Fold upper 256 bits (x11..x14) * 38 into lower 256 bits (x7..x10)
    mul     x3,  x11, x17
    mul     x4,  x12, x17
    mul     x5,  x13, x17
    mul     x6,  x14, x17
    adds    x7,  x7,  x3
    adcs    x8,  x8,  x4
    adcs    x9,  x9,  x5
    adcs    x10, x10, x6
    adc     x1,  xzr, xzr
    umulh   x3,  x11, x17
    umulh   x4,  x12, x17
    umulh   x5,  x13, x17
    umulh   x6,  x14, x17
    adds    x8,  x8,  x3
    adcs    x9,  x9,  x4
    adcs    x10, x10, x5
    adc     x1,  x1,  x6

    // Fold carry * 38 directly into (x3..x6) for next iteration or final store!
    mul     x1,  x1,  x17
    adds    x3,  x7,  x1
    adcs    x4,  x8,  xzr
    adcs    x5,  x9,  xzr
    adcs    x6,  x10, xzr
    csel    x1,  x17, xzr, cs
    add     x3,  x3,  x1

    subs    x2,  x2,  #1
    b.ne    L_fe25519_sq_loop

    stp     x3, x4, [x0, #0]
    stp     x5, x6, [x0, #16]
    ret

// =============================================================================
// Phase 50: Single-Frame Constant-Time ARM64 X25519 Montgomery Ladder
// void fsus_x25519_ladder_arm64(
//     uint64_t x2_out[4], uint64_t z2_out[4],
//     const uint8_t scalar[32], const uint64_t x1[4])
//   Eliminates 2,295 C-ABI calls & 1,275 callee-saved spills across 255 steps!
//   Strictly constant-time (zero secret branches/indexing; scrubs stack on exit).
// =============================================================================

// Internal leaf: dst = a * b mod (2^255 - 19). Clobbers x1..x17, x19..x22. Preserves x23..x28!
    .p2align 4
L_fe25519_mul_in:
    ldp     x3,  x4,  [x1, #0]
    ldp     x5,  x6,  [x1, #16]
    ldp     x19, x20, [x2, #0]
    ldp     x21, x22, [x2, #16]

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

    mul     x12, x4, x19
    mul     x13, x4, x20
    mul     x14, x4, x21
    mul     x15, x4, x22
    adds    x8,  x8,  x12
    adcs    x9,  x9,  x13
    adcs    x10, x10, x14
    adcs    x11, x11, x15
    adc     x1,  xzr, xzr
    umulh   x12, x4, x19
    umulh   x13, x4, x20
    umulh   x14, x4, x21
    umulh   x15, x4, x22
    adds    x9,  x9,  x12
    adcs    x10, x10, x13
    adcs    x11, x11, x14
    adc     x1,  x1,  x15

    mul     x12, x5, x19
    mul     x13, x5, x20
    mul     x14, x5, x21
    mul     x15, x5, x22
    adds    x9,  x9,  x12
    adcs    x10, x10, x13
    adcs    x11, x11, x14
    adcs    x1,  x1,  x15
    adc     x2,  xzr, xzr
    umulh   x12, x5, x19
    umulh   x13, x5, x20
    umulh   x14, x5, x21
    umulh   x15, x5, x22
    adds    x10, x10, x12
    adcs    x11, x11, x13
    adcs    x1,  x1,  x14
    adc     x2,  x2,  x15

    mul     x12, x6, x19
    mul     x13, x6, x20
    mul     x14, x6, x21
    mul     x15, x6, x22
    adds    x10, x10, x12
    adcs    x11, x11, x13
    adcs    x1,  x1,  x14
    adcs    x2,  x2,  x15
    adc     x16, xzr, xzr
    umulh   x12, x6, x19
    umulh   x13, x6, x20
    umulh   x14, x6, x21
    umulh   x15, x6, x22
    adds    x11, x11, x12
    adcs    x1,  x1,  x13
    adcs    x2,  x2,  x14
    adc     x16, x16, x15

    mov     x17, #38
    mul     x12, x11, x17
    mul     x13, x1,  x17
    mul     x14, x2,  x17
    mul     x15, x16, x17
    adds    x7,  x7,  x12
    adcs    x8,  x8,  x13
    adcs    x9,  x9,  x14
    adcs    x10, x10, x15
    adc     x3,  xzr, xzr
    umulh   x12, x11, x17
    umulh   x13, x1,  x17
    umulh   x14, x2,  x17
    umulh   x15, x16, x17
    adds    x8,  x8,  x12
    adcs    x9,  x9,  x13
    adcs    x10, x10, x14
    adc     x3,  x3,  x15

    mul     x3,  x3,  x17
    adds    x7,  x7,  x3
    adcs    x8,  x8,  xzr
    adcs    x9,  x9,  xzr
    adcs    x10, x10, xzr
    csel    x3,  x17, xzr, cs
    add     x7,  x7,  x3
    stp     x7,  x8,  [x0, #0]
    stp     x9,  x10, [x0, #16]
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

#endif // __aarch64__

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
