// Hand-written ARM64 (Apple Silicon / ARMv8.2-A FEAT_SHA3) Keccak-f[1600] kernels.
// All 2-way and 1-way entry points share ONE single L1-I-cache-hot 6-round zero-mov core each
// (total hot permutation code < 3.4 KiB instead of > 16 KiB!).
// Strictly constant-time (zero secret-dependent branches or memory accesses).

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
    .p2align 6

// -----------------------------------------------------------------------------
// Row-grouped zero-mov Keccak-f[1600] single-round macro (period-6 cyclic map).
// Interleaves Row y Chi (bcax, 4 NEON pipes) with Row y+1 Rho+Pi (xar, 2 pipes)
// to saturate all 4 Apple Silicon / ARMv8.2-A NEON execution pipes (0 movs!).
// Inputs:  5 rows (r00..r44) + 5 free scratch regs (f0..f4); v30, v31 always free.
// Outputs (period-6):
//   NewRow0 = (f0,  f4,  r22, r33, r44)   NewRow1 = (r03, r00, r11, r31, r42)
//   NewRow2 = (r20, r12, r23, r34, r14)   NewRow3 = (r04, r10, r30, r41, r43)
//   NewRow4 = (r02, r13, r24, r40, r01)   NewFree = (f1,  r21, f2,  f3,  r32)
// -----------------------------------------------------------------------------
.macro KECCAK_ROUND r00,r01,r02,r03,r04, r10,r11,r12,r13,r14, r20,r21,r22,r23,r24, r30,r31,r32,r33,r34, r40,r41,r42,r43,r44, f0,f1,f2,f3,f4, is_x2
    // Theta: column parities C[0..4] -> f0..f4
    eor3    \f0\().16b, \r00\().16b, \r10\().16b, \r20\().16b
    eor3    \f1\().16b, \r01\().16b, \r11\().16b, \r21\().16b
    eor3    \f2\().16b, \r02\().16b, \r12\().16b, \r22\().16b
    eor3    \f3\().16b, \r03\().16b, \r13\().16b, \r23\().16b
    eor3    \f4\().16b, \r04\().16b, \r14\().16b, \r24\().16b

    eor3    \f0\().16b, \f0\().16b,  \r30\().16b, \r40\().16b
    eor3    \f1\().16b, \f1\().16b,  \r31\().16b, \r41\().16b
    eor3    \f2\().16b, \f2\().16b,  \r32\().16b, \r42\().16b
    eor3    \f3\().16b, \f3\().16b,  \r33\().16b, \r43\().16b
    eor3    \f4\().16b, \f4\().16b,  \r34\().16b, \r44\().16b

    // D[0..4] -> v30, v31, f1, f2, f3 (f0, f4 free for Row 0 Chi)
    rax1    v30.2d,     \f4\().2d,   \f1\().2d
    rax1    v31.2d,     \f0\().2d,   \f2\().2d
    rax1    \f1\().2d,  \f1\().2d,   \f3\().2d
    rax1    \f2\().2d,  \f2\().2d,   \f4\().2d
    rax1    \f3\().2d,  \f3\().2d,   \f0\().2d

    // Row 0 Rho+Pi in-place: (r00, r11, r22, r33, r44)
    eor     \r00\().16b, \r00\().16b, v30.16b
    xar     \r11\().2d,  \r11\().2d,  v31.2d,    #20
    xar     \r22\().2d,  \r22\().2d,  \f1\().2d, #21
    xar     \r33\().2d,  \r33\().2d,  \f2\().2d, #43
    xar     \r44\().2d,  \r44\().2d,  \f3\().2d, #50

    // Interleaved Row 0 Chi (shift 0 -> f0,f4,r22,r33,r44; frees r00,r11) + Row 1 Rho+Pi
    bcax    \f0\().16b,  \r00\().16b, \r22\().16b, \r11\().16b
    xar     \r03\().2d,  \r03\().2d,  \f2\().2d,   #36
    bcax    \f4\().16b,  \r11\().16b, \r33\().16b, \r22\().16b
    xar     \r14\().2d,  \r14\().2d,  \f3\().2d,   #44
    bcax    \r22\().16b, \r22\().16b, \r44\().16b, \r33\().16b
    xar     \r20\().2d,  \r20\().2d,  v30.2d,      #61
    bcax    \r33\().16b, \r33\().16b, \r00\().16b, \r44\().16b
    xar     \r31\().2d,  \r31\().2d,  v31.2d,      #19
    bcax    \r44\().16b, \r44\().16b, \r11\().16b, \r00\().16b
    xar     \r42\().2d,  \r42\().2d,  \f1\().2d,   #3
    // Early Iota (50 insns before next Theta!): r00 is dead until Row 1 Chi!
    .if \is_x2 == 1
    ld1r    {\r00\().2d}, [x1], #8
    eor     \f0\().16b,  \f0\().16b,  \r00\().16b
    .else
    ld1     {\r00\().d}[0], [x1], #8
    eor     \f0\().8b,   \f0\().8b,   \r00\().8b
    .endif

    // Interleaved Row 1 Chi (shift 1 -> r03,r00,r11,r31,r42; frees r14,r20) + Row 2 Rho+Pi
    bcax    \r00\().16b, \r14\().16b, \r31\().16b, \r20\().16b
    xar     \r01\().2d,  \r01\().2d,  v31.2d,      #63
    bcax    \r11\().16b, \r20\().16b, \r42\().16b, \r31\().16b
    xar     \r12\().2d,  \r12\().2d,  \f1\().2d,   #58
    bcax    \r31\().16b, \r31\().16b, \r03\().16b, \r42\().16b
    xar     \r23\().2d,  \r23\().2d,  \f2\().2d,   #39
    bcax    \r42\().16b, \r42\().16b, \r14\().16b, \r03\().16b
    xar     \r34\().2d,  \r34\().2d,  \f3\().2d,   #56
    bcax    \r03\().16b, \r03\().16b, \r20\().16b, \r14\().16b
    xar     \r40\().2d,  \r40\().2d,  v30.2d,      #46

    // Interleaved Row 2 Chi (shift 4 -> r20,r12,r23,r34,r14; frees r40,r01) + Row 4 Rho+Pi
    bcax    \r14\().16b, \r40\().16b, \r12\().16b, \r01\().16b
    xar     \r02\().2d,  \r02\().2d,  \f1\().2d,   #2
    bcax    \r20\().16b, \r01\().16b, \r23\().16b, \r12\().16b
    xar     \r13\().2d,  \r13\().2d,  \f2\().2d,   #9
    bcax    \r12\().16b, \r12\().16b, \r34\().16b, \r23\().16b
    xar     \r24\().2d,  \r24\().2d,  \f3\().2d,   #25
    bcax    \r23\().16b, \r23\().16b, \r40\().16b, \r34\().16b
    xar     \r30\().2d,  \r30\().2d,  v30.2d,      #23
    bcax    \r34\().16b, \r34\().16b, \r01\().16b, \r40\().16b
    xar     \r41\().2d,  \r41\().2d,  v31.2d,      #62

    // Interleaved Row 4 Chi (shift 3 -> r02,r13,r24,r40,r01; frees r30,r41) + Row 3 Rho+Pi
    bcax    \r40\().16b, \r30\().16b, \r02\().16b, \r41\().16b
    xar     \r04\().2d,  \r04\().2d,  \f3\().2d,   #37
    bcax    \r01\().16b, \r41\().16b, \r13\().16b, \r02\().16b
    xar     \r10\().2d,  \r10\().2d,  v30.2d,      #28
    bcax    \r02\().16b, \r02\().16b, \r24\().16b, \r13\().16b
    xar     \r21\().2d,  \r21\().2d,  v31.2d,      #54
    bcax    \r13\().16b, \r13\().16b, \r30\().16b, \r24\().16b
    xar     \r32\().2d,  \r32\().2d,  \f1\().2d,   #49
    bcax    \r24\().16b, \r24\().16b, \r41\().16b, \r30\().16b
    xar     \r43\().2d,  \r43\().2d,  \f2\().2d,   #8

    // Row 3 Chi (shift 2 -> r04,r10,r30,r41,r43; frees r21,r32)
    bcax    \r30\().16b, \r21\().16b, \r43\().16b, \r32\().16b
    bcax    \r41\().16b, \r32\().16b, \r04\().16b, \r43\().16b
    bcax    \r43\().16b, \r43\().16b, \r10\().16b, \r04\().16b
    bcax    \r04\().16b, \r04\().16b, \r21\().16b, \r10\().16b
    bcax    \r10\().16b, \r10\().16b, \r32\().16b, \r21\().16b
.endm

.macro KECCAK_6ROUNDS is_x2
    KECCAK_ROUND v0,v1,v2,v3,v4, v5,v6,v7,v8,v9, v10,v11,v12,v13,v14, v15,v16,v17,v18,v19, v20,v21,v22,v23,v24, v25,v26,v27,v28,v29, \is_x2
    KECCAK_ROUND v25,v29,v12,v18,v24, v3,v0,v6,v16,v22, v10,v7,v13,v19,v9, v4,v5,v15,v21,v23, v2,v8,v14,v20,v1, v26,v11,v27,v28,v17, \is_x2
    KECCAK_ROUND v26,v17,v13,v21,v1, v18,v25,v0,v5,v14, v10,v6,v19,v23,v22, v24,v3,v4,v8,v20, v12,v16,v9,v2,v29, v11,v7,v27,v28,v15, \is_x2
    KECCAK_ROUND v11,v15,v19,v8,v29, v21,v26,v25,v3,v9, v10,v0,v23,v20,v14, v1,v18,v24,v16,v2, v13,v5,v22,v12,v17, v7,v6,v27,v28,v4, \is_x2
    KECCAK_ROUND v7,v4,v23,v16,v17, v8,v11,v26,v18,v22, v10,v25,v20,v2,v9, v29,v21,v1,v5,v12, v19,v3,v14,v13,v15, v6,v0,v27,v28,v24, \is_x2
    KECCAK_ROUND v6,v24,v20,v5,v15, v16,v7,v11,v21,v14, v10,v26,v2,v12,v22, v17,v8,v29,v3,v13, v23,v18,v9,v19,v4, v0,v25,v27,v28,v1, \is_x2
.endm

.macro SCRUB_CALLER_VREGS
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

.macro STORE_X2_PAIR va, vb, p0, p1
    uzp1    v25.2d, \va\().2d, \vb\().2d
    uzp2    v26.2d, \va\().2d, \vb\().2d
    str     q25, [\p0], #16
    str     q26, [\p1], #16
.endm

// -----------------------------------------------------------------------------
// Shared L1-I-cache-hot 2-way Keccak-f[1600] core (1.6 KiB total).
// Input/output: v0..v24. Clobbers: x1, w15, v25..v31. Preserves all other GPRs!
// -----------------------------------------------------------------------------
    .p2align 6
L_keccak_f1600_x2_core:
    load_sym_addr x1, L_keccak_rc
    mov     w15, #4
    .p2align 4
L_k2_core_loop:
    KECCAK_6ROUNDS 1
    subs    w15, w15, #1
    b.ne    L_k2_core_loop
    ret

// -----------------------------------------------------------------------------
// Shared L1-I-cache-hot 1-way Keccak-f[1600] core (1.6 KiB total).
// Input/output: v0..v24 (low 64-bit lanes). Clobbers: x1, w15, v25..v31.
// -----------------------------------------------------------------------------
    .p2align 6
L_keccak_f1600_x1_core:
    load_sym_addr x1, L_keccak_rc
    mov     w15, #4
    .p2align 4
L_k1_core_loop:
    KECCAK_6ROUNDS 0
    subs    w15, w15, #1
    b.ne    L_k1_core_loop
    ret

// -----------------------------------------------------------------------------
// void fsus_keccak_f1600_x2_arm64(uint64_t state_x2[50])
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_keccak_f1600_x2_arm64)
SYM(fsus_keccak_f1600_x2_arm64):
    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    mov     x2, x0
    ld1     {v0.2d,  v1.2d,  v2.2d,  v3.2d},  [x2], #64
    ld1     {v4.2d,  v5.2d,  v6.2d,  v7.2d},  [x2], #64
    ld1     {v8.2d,  v9.2d,  v10.2d, v11.2d}, [x2], #64
    ld1     {v12.2d, v13.2d, v14.2d, v15.2d}, [x2], #64
    ld1     {v16.2d, v17.2d, v18.2d, v19.2d}, [x2], #64
    ld1     {v20.2d, v21.2d, v22.2d, v23.2d}, [x2], #64
    ld1     {v24.2d}, [x2]

    bl      L_keccak_f1600_x2_core

    mov     x2, x0
    st1     {v0.2d,  v1.2d,  v2.2d,  v3.2d},  [x2], #64
    st1     {v4.2d,  v5.2d,  v6.2d,  v7.2d},  [x2], #64
    st1     {v8.2d,  v9.2d,  v10.2d, v11.2d}, [x2], #64
    st1     {v12.2d, v13.2d, v14.2d, v15.2d}, [x2], #64
    st1     {v16.2d, v17.2d, v18.2d, v19.2d}, [x2], #64
    st1     {v20.2d, v21.2d, v22.2d, v23.2d}, [x2], #64
    st1     {v24.2d}, [x2]

    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
    ret

// -----------------------------------------------------------------------------
// void fsus_keccak_f1600_arm64(uint64_t state[25])
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_keccak_f1600_arm64)
SYM(fsus_keccak_f1600_arm64):
    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    ldp     d0,  d1,  [x0, #0]
    ldp     d2,  d3,  [x0, #16]
    ldp     d4,  d5,  [x0, #32]
    ldp     d6,  d7,  [x0, #48]
    ldp     d8,  d9,  [x0, #64]
    ldp     d10, d11, [x0, #80]
    ldp     d12, d13, [x0, #96]
    ldp     d14, d15, [x0, #112]
    ldp     d16, d17, [x0, #128]
    ldp     d18, d19, [x0, #144]
    ldp     d20, d21, [x0, #160]
    ldp     d22, d23, [x0, #176]
    ldr     d24,      [x0, #192]

    bl      L_keccak_f1600_x1_core

    stp     d0,  d1,  [x0, #0]
    stp     d2,  d3,  [x0, #16]
    stp     d4,  d5,  [x0, #32]
    stp     d6,  d7,  [x0, #48]
    stp     d8,  d9,  [x0, #64]
    stp     d10, d11, [x0, #80]
    stp     d12, d13, [x0, #96]
    stp     d14, d15, [x0, #112]
    stp     d16, d17, [x0, #128]
    stp     d18, d19, [x0, #144]
    stp     d20, d21, [x0, #160]
    stp     d22, d23, [x0, #176]
    str     d24,      [x0, #192]

    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
    ret

// -----------------------------------------------------------------------------
// void fsus_keccak_absorb_blocks_arm64(
//     uint64_t state[25], const uint8_t* data, size_t nblocks, size_t rate_words)
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_keccak_absorb_blocks_arm64)
SYM(fsus_keccak_absorb_blocks_arm64):
    cbz     x2, L_kabs_ret

    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    ldp     d0,  d1,  [x0, #0]
    ldp     d2,  d3,  [x0, #16]
    ldp     d4,  d5,  [x0, #32]
    ldp     d6,  d7,  [x0, #48]
    ldp     d8,  d9,  [x0, #64]
    ldp     d10, d11, [x0, #80]
    ldp     d12, d13, [x0, #96]
    ldp     d14, d15, [x0, #112]
    ldp     d16, d17, [x0, #128]
    ldp     d18, d19, [x0, #144]
    ldp     d20, d21, [x0, #160]
    ldp     d22, d23, [x0, #176]
    ldr     d24,      [x0, #192]

    mov     x4, x1

    .macro XOR_QUAD_OFF va, vb, vc, vd, off0, off1
        ldp     d25, d26, [x4, #\off0]
        ldp     d27, d28, [x4, #\off1]
        eor     \va\().8b, \va\().8b, v25.8b
        eor     \vb\().8b, \vb\().8b, v26.8b
        eor     \vc\().8b, \vc\().8b, v27.8b
        eor     \vd\().8b, \vd\().8b, v28.8b
    .endm

    cmp     x3, #17
    b.eq    L_kabs_loop_r17
    cmp     x3, #21
    b.eq    L_kabs_loop_r21
    cmp     x3, #13
    b.eq    L_kabs_loop_r13

    // rate_words == 9 (SHA3-512)
    .p2align 4
L_kabs_loop_r9:
    XOR_QUAD_OFF v0, v1, v2, v3, 0, 16
    XOR_QUAD_OFF v4, v5, v6, v7, 32, 48
    ldr     d25, [x4, #64]
    eor     v8.8b, v8.8b, v25.8b
    add     x4, x4, #72
    bl      L_keccak_f1600_x1_core
    subs    x2, x2, #1
    b.ne    L_kabs_loop_r9
    b       L_kabs_store

    // rate_words == 13 (SHA3-384)
    .p2align 4
L_kabs_loop_r13:
    XOR_QUAD_OFF v0, v1, v2, v3, 0, 16
    XOR_QUAD_OFF v4, v5, v6, v7, 32, 48
    XOR_QUAD_OFF v8, v9, v10, v11, 64, 80
    ldr     d25, [x4, #96]
    eor     v12.8b, v12.8b, v25.8b
    add     x4, x4, #104
    bl      L_keccak_f1600_x1_core
    subs    x2, x2, #1
    b.ne    L_kabs_loop_r13
    b       L_kabs_store

    // rate_words == 17 (SHAKE256 / SHA3-256)
    .p2align 4
L_kabs_loop_r17:
    XOR_QUAD_OFF v0, v1, v2, v3, 0, 16
    XOR_QUAD_OFF v4, v5, v6, v7, 32, 48
    XOR_QUAD_OFF v8, v9, v10, v11, 64, 80
    XOR_QUAD_OFF v12, v13, v14, v15, 96, 112
    ldr     d25, [x4, #128]
    eor     v16.8b, v16.8b, v25.8b
    add     x4, x4, #136
    bl      L_keccak_f1600_x1_core
    subs    x2, x2, #1
    b.ne    L_kabs_loop_r17
    b       L_kabs_store

    // rate_words == 21 (SHAKE128)
    .p2align 4
L_kabs_loop_r21:
    XOR_QUAD_OFF v0, v1, v2, v3, 0, 16
    XOR_QUAD_OFF v4, v5, v6, v7, 32, 48
    XOR_QUAD_OFF v8, v9, v10, v11, 64, 80
    XOR_QUAD_OFF v12, v13, v14, v15, 96, 112
    XOR_QUAD_OFF v16, v17, v18, v19, 128, 144
    ldr     d25, [x4, #160]
    eor     v20.8b, v20.8b, v25.8b
    add     x4, x4, #168
    bl      L_keccak_f1600_x1_core
    subs    x2, x2, #1
    b.ne    L_kabs_loop_r21

L_kabs_store:
    stp     d0,  d1,  [x0, #0]
    stp     d2,  d3,  [x0, #16]
    stp     d4,  d5,  [x0, #32]
    stp     d6,  d7,  [x0, #48]
    stp     d8,  d9,  [x0, #64]
    stp     d10, d11, [x0, #80]
    stp     d12, d13, [x0, #96]
    stp     d14, d15, [x0, #112]
    stp     d16, d17, [x0, #128]
    stp     d18, d19, [x0, #144]
    stp     d20, d21, [x0, #160]
    stp     d22, d23, [x0, #176]
    str     d24,      [x0, #192]

    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
L_kabs_ret:
    ret

// -----------------------------------------------------------------------------
// void fsus_keccak_squeeze_blocks_arm64(
//     uint64_t state[25], uint8_t* out, size_t nblocks, size_t rate_words, int permute_first)
// Keeps v0..v24 register-resident across all squeezed blocks (0 spills between blocks!).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_keccak_squeeze_blocks_arm64)
SYM(fsus_keccak_squeeze_blocks_arm64):
    cbz     x2, L_ksqz_ret

    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    ldp     d0,  d1,  [x0, #0]
    ldp     d2,  d3,  [x0, #16]
    ldp     d4,  d5,  [x0, #32]
    ldp     d6,  d7,  [x0, #48]
    ldp     d8,  d9,  [x0, #64]
    ldp     d10, d11, [x0, #80]
    ldp     d12, d13, [x0, #96]
    ldp     d14, d15, [x0, #112]
    ldp     d16, d17, [x0, #128]
    ldp     d18, d19, [x0, #144]
    ldp     d20, d21, [x0, #160]
    ldp     d22, d23, [x0, #176]
    ldr     d24,      [x0, #192]

    mov     x5, x1
    cbz     w4, L_ksqz_dispatch
    bl      L_keccak_f1600_x1_core

L_ksqz_dispatch:
    cmp     x3, #17
    b.eq    L_ksqz_r17_store
    cmp     x3, #21
    b.eq    L_ksqz_r21_store
    cmp     x3, #13
    b.eq    L_ksqz_r13_store

    // rate_words == 9
    .p2align 4
L_ksqz_r9_store:
    stp     d0,  d1,  [x5, #0]
    stp     d2,  d3,  [x5, #16]
    stp     d4,  d5,  [x5, #32]
    stp     d6,  d7,  [x5, #48]
    str     d8,       [x5, #64]
    add     x5,  x5,  #72
    subs    x2,  x2,  #1
    b.eq    L_ksqz_done
    bl      L_keccak_f1600_x1_core
    b       L_ksqz_r9_store

    // rate_words == 13
    .p2align 4
L_ksqz_r13_store:
    stp     d0,  d1,  [x5, #0]
    stp     d2,  d3,  [x5, #16]
    stp     d4,  d5,  [x5, #32]
    stp     d6,  d7,  [x5, #48]
    stp     d8,  d9,  [x5, #64]
    stp     d10, d11, [x5, #80]
    str     d12,      [x5, #96]
    add     x5,  x5,  #104
    subs    x2,  x2,  #1
    b.eq    L_ksqz_done
    bl      L_keccak_f1600_x1_core
    b       L_ksqz_r13_store

    // rate_words == 17 (SHAKE256)
    .p2align 4
L_ksqz_r17_store:
    stp     d0,  d1,  [x5, #0]
    stp     d2,  d3,  [x5, #16]
    stp     d4,  d5,  [x5, #32]
    stp     d6,  d7,  [x5, #48]
    stp     d8,  d9,  [x5, #64]
    stp     d10, d11, [x5, #80]
    stp     d12, d13, [x5, #96]
    stp     d14, d15, [x5, #112]
    str     d16,      [x5, #128]
    add     x5,  x5,  #136
    subs    x2,  x2,  #1
    b.eq    L_ksqz_done
    bl      L_keccak_f1600_x1_core
    b       L_ksqz_r17_store

    // rate_words == 21 (SHAKE128)
    .p2align 4
L_ksqz_r21_store:
    stp     d0,  d1,  [x5, #0]
    stp     d2,  d3,  [x5, #16]
    stp     d4,  d5,  [x5, #32]
    stp     d6,  d7,  [x5, #48]
    stp     d8,  d9,  [x5, #64]
    stp     d10, d11, [x5, #80]
    stp     d12, d13, [x5, #96]
    stp     d14, d15, [x5, #112]
    stp     d16, d17, [x5, #128]
    stp     d18, d19, [x5, #144]
    str     d20,      [x5, #160]
    add     x5,  x5,  #168
    subs    x2,  x2,  #1
    b.eq    L_ksqz_done
    bl      L_keccak_f1600_x1_core
    b       L_ksqz_r21_store

L_ksqz_done:
    stp     d0,  d1,  [x0, #0]
    stp     d2,  d3,  [x0, #16]
    stp     d4,  d5,  [x0, #32]
    stp     d6,  d7,  [x0, #48]
    stp     d8,  d9,  [x0, #64]
    stp     d10, d11, [x0, #80]
    stp     d12, d13, [x0, #96]
    stp     d14, d15, [x0, #112]
    stp     d16, d17, [x0, #128]
    stp     d18, d19, [x0, #144]
    stp     d20, d21, [x0, #160]
    stp     d22, d23, [x0, #176]
    str     d24,      [x0, #192]

    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
L_ksqz_ret:
    ret

// -----------------------------------------------------------------------------
// void fsus_shake256_x2_mask640_arm64(
//     const uint8_t rho_pp[64], uint16_t kappa0, uint16_t kappa1,
//     uint8_t out0[640], uint8_t out1[640])
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_shake256_x2_mask640_arm64)
SYM(fsus_shake256_x2_mask640_arm64):
    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    mov     x8, x0
    ld1r    {v0.2d}, [x8], #8
    ld1r    {v1.2d}, [x8], #8
    ld1r    {v2.2d}, [x8], #8
    ld1r    {v3.2d}, [x8], #8
    ld1r    {v4.2d}, [x8], #8
    ld1r    {v5.2d}, [x8], #8
    ld1r    {v6.2d}, [x8], #8
    ld1r    {v7.2d}, [x8]

    and     x9,  x1, #0xFFFF
    and     x10, x2, #0xFFFF
    movz    w11, #0x001F, lsl #16
    orr     x9,  x9,  x11
    orr     x10, x10, x11
    fmov    d8,  x9
    ins     v8.d[1], x10

    movi    v9.16b,  #0
    movi    v10.16b, #0
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movz    x9, #0x8000, lsl #48
    dup     v16.2d, x9
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    mov     w5, #4
    .p2align 4
L_m640x2_blk:
    bl      L_keccak_f1600_x2_core
    STORE_X2_PAIR v0,  v1,  x3, x4
    STORE_X2_PAIR v2,  v3,  x3, x4
    STORE_X2_PAIR v4,  v5,  x3, x4
    STORE_X2_PAIR v6,  v7,  x3, x4
    STORE_X2_PAIR v8,  v9,  x3, x4
    STORE_X2_PAIR v10, v11, x3, x4
    STORE_X2_PAIR v12, v13, x3, x4
    STORE_X2_PAIR v14, v15, x3, x4
    str     d16, [x3], #8
    ext     v25.16b, v16.16b, v16.16b, #8
    str     d25, [x4], #8
    subs    w5, w5, #1
    b.ne    L_m640x2_blk

    bl      L_keccak_f1600_x2_core
    STORE_X2_PAIR v0,  v1,  x3, x4
    STORE_X2_PAIR v2,  v3,  x3, x4
    STORE_X2_PAIR v4,  v5,  x3, x4
    STORE_X2_PAIR v6,  v7,  x3, x4
    STORE_X2_PAIR v8,  v9,  x3, x4
    STORE_X2_PAIR v10, v11, x3, x4

    SCRUB_CALLER_VREGS
    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
    ret

// -----------------------------------------------------------------------------
// void fsus_shake256_x1_mask640_arm64(const uint8_t rho_pp[64], uint16_t kappa, uint8_t out[640])
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_shake256_x1_mask640_arm64)
SYM(fsus_shake256_x1_mask640_arm64):
    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    ldp     d0, d1, [x0, #0]
    ldp     d2, d3, [x0, #16]
    ldp     d4, d5, [x0, #32]
    ldp     d6, d7, [x0, #48]

    and     x9, x1, #0xFFFF
    movz    w11, #0x001F, lsl #16
    orr     x9, x9, x11
    fmov    d8, x9

    movi    v9.16b,  #0
    movi    v10.16b, #0
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movz    x9, #0x8000, lsl #48
    fmov    d16, x9
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    mov     w5, #4
    .p2align 4
L_m640x1_blk:
    bl      L_keccak_f1600_x1_core
    stp     d0,  d1,  [x2, #0]
    stp     d2,  d3,  [x2, #16]
    stp     d4,  d5,  [x2, #32]
    stp     d6,  d7,  [x2, #48]
    stp     d8,  d9,  [x2, #64]
    stp     d10, d11, [x2, #80]
    stp     d12, d13, [x2, #96]
    stp     d14, d15, [x2, #112]
    str     d16,      [x2, #128]
    add     x2, x2, #136
    subs    w5, w5, #1
    b.ne    L_m640x1_blk

    bl      L_keccak_f1600_x1_core
    stp     d0,  d1,  [x2, #0]
    stp     d2,  d3,  [x2, #16]
    stp     d4,  d5,  [x2, #32]
    stp     d6,  d7,  [x2, #48]
    stp     d8,  d9,  [x2, #64]
    stp     d10, d11, [x2, #80]

    SCRUB_CALLER_VREGS
    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
    ret

// -----------------------------------------------------------------------------
// void fsus_slh_f_x2_arm64(
//     const uint8_t pk_seed[24], const uint8_t adrs0[32], const uint8_t adrs1[32],
//     const uint8_t m0[24], const uint8_t m1[24], uint8_t out0[24], uint8_t out1[24])
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_slh_f_x2_arm64)
SYM(fsus_slh_f_x2_arm64):
    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    mov     x8, x0
    ld1r    {v0.2d}, [x8], #8
    ld1r    {v1.2d}, [x8], #8
    ld1r    {v2.2d}, [x8]

    ld1     {v25.2d, v26.2d}, [x1]
    ld1     {v27.2d, v28.2d}, [x2]
    zip1    v3.2d, v25.2d, v27.2d
    zip2    v4.2d, v25.2d, v27.2d
    zip1    v5.2d, v26.2d, v28.2d
    zip2    v6.2d, v26.2d, v28.2d

    ldp     d25, d26, [x3]
    ldr     d27,      [x3, #16]
    ldp     d28, d29, [x4]
    ldr     d30,      [x4, #16]
    zip1    v7.2d, v25.2d, v28.2d
    zip1    v8.2d, v26.2d, v29.2d
    zip1    v9.2d, v27.2d, v30.2d

    mov     x9, #0x1F
    dup     v10.2d, x9
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movz    x9, #0x8000, lsl #48
    dup     v16.2d, x9
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x2_core

    uzp1    v25.2d, v0.2d, v1.2d
    uzp2    v26.2d, v0.2d, v1.2d
    str     q25, [x5]
    str     d2,  [x5, #16]
    str     q26, [x6]
    ext     v27.16b, v2.16b, v2.16b, #8
    str     d27, [x6, #16]

    SCRUB_CALLER_VREGS
    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
    ret

// -----------------------------------------------------------------------------
// void fsus_slh_h_x2_arm64(
//     const uint8_t pk_seed[24], const uint8_t adrs0[32], const uint8_t adrs1[32],
//     const uint8_t l0[24], const uint8_t l1[24],
//     const uint8_t r0[24], const uint8_t r1[24],
//     uint8_t out0[24], uint8_t out1[24])
//   x0..x7 = args 0..7, [sp+80] = out1.
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_slh_h_x2_arm64)
SYM(fsus_slh_h_x2_arm64):
    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    ldr     x9, [sp, #80]

    mov     x8, x0
    ld1r    {v0.2d}, [x8], #8
    ld1r    {v1.2d}, [x8], #8
    ld1r    {v2.2d}, [x8]

    ld1     {v25.2d, v26.2d}, [x1]
    ld1     {v27.2d, v28.2d}, [x2]
    zip1    v3.2d, v25.2d, v27.2d
    zip2    v4.2d, v25.2d, v27.2d
    zip1    v5.2d, v26.2d, v28.2d
    zip2    v6.2d, v26.2d, v28.2d

    ldp     d25, d26, [x3]
    ldr     d27,      [x3, #16]
    ldp     d28, d29, [x4]
    ldr     d30,      [x4, #16]
    zip1    v7.2d, v25.2d, v28.2d
    zip1    v8.2d, v26.2d, v29.2d
    zip1    v9.2d, v27.2d, v30.2d

    ldp     d25, d26, [x5]
    ldr     d27,      [x5, #16]
    ldp     d28, d29, [x6]
    ldr     d30,      [x6, #16]
    zip1    v10.2d, v25.2d, v28.2d
    zip1    v11.2d, v26.2d, v29.2d
    zip1    v12.2d, v27.2d, v30.2d

    mov     x10, #0x1F
    dup     v13.2d, x10
    movi    v14.16b, #0
    movi    v15.16b, #0
    movz    x10, #0x8000, lsl #48
    dup     v16.2d, x10
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x2_core

    uzp1    v25.2d, v0.2d, v1.2d
    uzp2    v26.2d, v0.2d, v1.2d
    str     q25, [x7]
    str     d2,  [x7, #16]
    str     q26, [x9]
    ext     v27.16b, v2.16b, v2.16b, #8
    str     d27, [x9, #16]

    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
    ret

// -----------------------------------------------------------------------------
// void fsus_slh_wots_chain_x2_arm64(
//     const uint8_t pk_seed[24], const uint8_t sk_seed[24],
//     const uint8_t prf_adrs0[32], const uint8_t prf_adrs1[32],
//     const uint8_t hash_adrs0[32], const uint8_t hash_adrs1[32],
//     uint8_t out0[24], uint8_t out1[24])
//   Fused PRF + 15 WOTS+ chain steps for 2 chains completely in NEON registers (16 perms)!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_slh_wots_chain_x2_arm64)
SYM(fsus_slh_wots_chain_x2_arm64):
    stp     x29, x30, [sp, #-176]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    mov     x8, x1                      // sk_seed

    // Hoist pk_seed (3 words) into x12..x14 and pre-zip hash_adrs0/1 onto L1 stack [sp, #80..143]
    ldp     x12, x13, [x0]
    ldr     x14,      [x0, #16]
    ld1     {v25.2d, v26.2d}, [x4]
    ld1     {v27.2d, v28.2d}, [x5]
    zip1    v3.2d, v25.2d, v27.2d
    zip2    v4.2d, v25.2d, v27.2d
    zip1    v5.2d, v26.2d, v28.2d
    zip2    v6.2d, v26.2d, v28.2d
    stp     q3, q4, [sp, #80]
    stp     q5, q6, [sp, #112]

    // Step 0: PRF(pk_seed, prf_adrs, sk_seed) -> v0..v2
    dup     v0.2d, x12
    dup     v1.2d, x13
    dup     v2.2d, x14

    ld1     {v25.2d, v26.2d}, [x2]
    ld1     {v27.2d, v28.2d}, [x3]
    zip1    v3.2d, v25.2d, v27.2d
    zip2    v4.2d, v25.2d, v27.2d
    zip1    v5.2d, v26.2d, v28.2d
    zip2    v6.2d, v26.2d, v28.2d

    ld1r    {v7.2d}, [x8], #8
    ld1r    {v8.2d}, [x8], #8
    ld1r    {v9.2d}, [x8]

    mov     x10, #0x1F
    dup     v10.2d, x10
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movz    x10, #0x8000, lsl #48
    dup     v16.2d, x10
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x2_core

    // Steps s = 0..14: F(pk_seed, hash_adrs(hash=s), cur) -> v0..v2
    mov     x11, #0
    .p2align 4
L_wots_step:
    mov     v7.16b, v0.16b
    mov     v8.16b, v1.16b
    mov     v9.16b, v2.16b

    dup     v0.2d, x12
    dup     v1.2d, x13
    dup     v2.2d, x14
    ldp     q3, q4, [sp, #80]
    ldp     q5, q6, [sp, #112]

    lsl     x10, x11, #56
    dup     v29.2d, x10
    orr     v6.16b, v6.16b, v29.16b

    mov     x10, #0x1F
    dup     v10.2d, x10
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movz    x10, #0x8000, lsl #48
    dup     v16.2d, x10
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x2_core

    add     x11, x11, #1
    cmp     x11, #15
    b.ne    L_wots_step

    uzp1    v25.2d, v0.2d, v1.2d
    uzp2    v26.2d, v0.2d, v1.2d
    str     q25, [x6]
    str     d2,  [x6, #16]
    str     q26, [x7]
    ext     v27.16b, v2.16b, v2.16b, #8
    str     d27, [x7, #16]

    SCRUB_CALLER_VREGS
    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #176
    ret

// -----------------------------------------------------------------------------
// void fsus_slh_wots_steps_x2_arm64(
//     const uint8_t pk_seed[24], const uint8_t hash_adrs0[32], const uint8_t hash_adrs1[32],
//     uint8_t val0[24], uint8_t val1[24], uint32_t start0, uint32_t start1, uint32_t steps)
//   Runs `steps` consecutive WOTS+ F steps for 2 chains completely in registers!
//   Requires hash_adrs0/1 hash field (bytes 28..31) == 0 on entry.
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_slh_wots_steps_x2_pub_arm64)
SYM(fsus_slh_wots_steps_x2_pub_arm64):
    cbz     w7, L_wsteps_ret
    mov     w11, #0
    b       L_wsteps_common

    .p2align 4
    .globl SYM(fsus_slh_wots_steps_x2_arm64)
SYM(fsus_slh_wots_steps_x2_arm64):
    cbz     w7, L_wsteps_ret
    mov     w11, #1

L_wsteps_common:
    stp     x29, x30, [sp, #-176]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    // Hoist pk_seed (x12..x14) and pre-zip hash_adrs0/1 onto L1 stack [sp, #80..143]
    ldp     x12, x13, [x0]
    ldr     x14,      [x0, #16]
    ld1     {v25.2d, v26.2d}, [x1]
    ld1     {v27.2d, v28.2d}, [x2]
    zip1    v3.2d, v25.2d, v27.2d
    zip2    v4.2d, v25.2d, v27.2d
    zip1    v5.2d, v26.2d, v28.2d
    zip2    v6.2d, v26.2d, v28.2d
    stp     q3, q4, [sp, #80]
    stp     q5, q6, [sp, #112]

    ldp     d25, d26, [x3]
    ldr     d27,      [x3, #16]
    ldp     d28, d29, [x4]
    ldr     d30,      [x4, #16]
    zip1    v0.2d, v25.2d, v28.2d
    zip1    v1.2d, v26.2d, v29.2d
    zip1    v2.2d, v27.2d, v30.2d

    .p2align 4
L_wsteps_loop:
    mov     v7.16b, v0.16b
    mov     v8.16b, v1.16b
    mov     v9.16b, v2.16b

    dup     v0.2d, x12
    dup     v1.2d, x13
    dup     v2.2d, x14
    ldp     q3, q4, [sp, #80]
    ldp     q5, q6, [sp, #112]

    lsl     x9,  x5, #56
    lsl     x10, x6, #56
    fmov    d29, x9
    ins     v29.d[1], x10
    orr     v6.16b, v6.16b, v29.16b

    mov     x10, #0x1F
    dup     v10.2d, x10
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movz    x10, #0x8000, lsl #48
    dup     v16.2d, x10
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x2_core

    add     w5, w5, #1
    add     w6, w6, #1
    subs    w7, w7, #1
    b.ne    L_wsteps_loop

    uzp1    v25.2d, v0.2d, v1.2d
    uzp2    v26.2d, v0.2d, v1.2d
    str     q25, [x3]
    str     d2,  [x3, #16]
    str     q26, [x4]
    ext     v27.16b, v2.16b, v2.16b, #8
    str     d27, [x4, #16]

    cbz     w11, L_wsteps_no_scrub
    SCRUB_CALLER_VREGS
L_wsteps_no_scrub:
    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #176
L_wsteps_ret:
    ret

// -----------------------------------------------------------------------------
// void fsus_shake128_x2_nblocks_arm64(
//     const uint8_t rho[32], uint16_t ij0, uint16_t ij1,
//     uint8_t* out0, uint8_t* out1, uint64_t state_out[50], uint32_t nblocks)
//   Register-resident 2-way SHAKE128(rho || lo(ij) || hi(ij)) squeezing nblocks*168 bytes
//   (used by ML-KEM-768 nblocks=3 and ML-DSA-65 nblocks=5 matrix A expansion!).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_shake128_x2_nblocks_arm64)
SYM(fsus_shake128_x2_nblocks_arm64):
    cbz     w6, L_shk128x2_ret

    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    mov     x8, x0
    ld1r    {v0.2d}, [x8], #8
    ld1r    {v1.2d}, [x8], #8
    ld1r    {v2.2d}, [x8], #8
    ld1r    {v3.2d}, [x8]

    and     x9,  x1, #0xFFFF
    and     x10, x2, #0xFFFF
    movz    w11, #0x001F, lsl #16
    orr     x9,  x9,  x11
    orr     x10, x10, x11
    fmov    d4,  x9
    ins     v4.d[1], x10

    movi    v5.16b,  #0
    movi    v6.16b,  #0
    movi    v7.16b,  #0
    movi    v8.16b,  #0
    movi    v9.16b,  #0
    movi    v10.16b, #0
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movi    v16.16b, #0
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movz    x9, #0x8000, lsl #48
    dup     v20.2d, x9
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    .p2align 4
L_shk128x2_blk:
    bl      L_keccak_f1600_x2_core
    STORE_X2_PAIR v0,  v1,  x3, x4
    STORE_X2_PAIR v2,  v3,  x3, x4
    STORE_X2_PAIR v4,  v5,  x3, x4
    STORE_X2_PAIR v6,  v7,  x3, x4
    STORE_X2_PAIR v8,  v9,  x3, x4
    STORE_X2_PAIR v10, v11, x3, x4
    STORE_X2_PAIR v12, v13, x3, x4
    STORE_X2_PAIR v14, v15, x3, x4
    STORE_X2_PAIR v16, v17, x3, x4
    STORE_X2_PAIR v18, v19, x3, x4
    str     d20, [x3], #8
    ext     v25.16b, v20.16b, v20.16b, #8
    str     d25, [x4], #8
    subs    w6, w6, #1
    b.ne    L_shk128x2_blk

    cbz     x5, L_shk128x2_done
    mov     x8, x5
    st1     {v0.2d,  v1.2d,  v2.2d,  v3.2d},  [x8], #64
    st1     {v4.2d,  v5.2d,  v6.2d,  v7.2d},  [x8], #64
    st1     {v8.2d,  v9.2d,  v10.2d, v11.2d}, [x8], #64
    st1     {v12.2d, v13.2d, v14.2d, v15.2d}, [x8], #64
    st1     {v16.2d, v17.2d, v18.2d, v19.2d}, [x8], #64
    st1     {v20.2d, v21.2d, v22.2d, v23.2d}, [x8], #64
    st1     {v24.2d}, [x8]

L_shk128x2_done:
    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
L_shk128x2_ret:
    ret

// -----------------------------------------------------------------------------
// void fsus_shake128_x1_nblocks_arm64(
//     const uint8_t rho[32], uint16_t ij, uint8_t* out, uint64_t state_out[25], uint32_t nblocks)
//   Register-resident 1-way SHAKE128(rho || lo(ij) || hi(ij)) squeezing nblocks*168 bytes.
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_shake128_x1_nblocks_arm64)
SYM(fsus_shake128_x1_nblocks_arm64):
    cbz     w4, L_shk128x1_ret

    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    ldp     d0, d1, [x0, #0]
    ldp     d2, d3, [x0, #16]
    and     x9, x1, #0xFFFF
    movz    w10, #0x001F, lsl #16
    orr     x9, x9, x10
    fmov    d4, x9

    movi    v5.16b,  #0
    movi    v6.16b,  #0
    movi    v7.16b,  #0
    movi    v8.16b,  #0
    movi    v9.16b,  #0
    movi    v10.16b, #0
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movi    v16.16b, #0
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movz    x9, #0x8000, lsl #48
    fmov    d20, x9
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    .p2align 4
L_shk128x1_blk:
    bl      L_keccak_f1600_x1_core
    stp     d0,  d1,  [x2, #0]
    stp     d2,  d3,  [x2, #16]
    stp     d4,  d5,  [x2, #32]
    stp     d6,  d7,  [x2, #48]
    stp     d8,  d9,  [x2, #64]
    stp     d10, d11, [x2, #80]
    stp     d12, d13, [x2, #96]
    stp     d14, d15, [x2, #112]
    stp     d16, d17, [x2, #128]
    stp     d18, d19, [x2, #144]
    str     d20,      [x2, #160]
    add     x2, x2, #168
    subs    w4, w4, #1
    b.ne    L_shk128x1_blk

    cbz     x3, L_shk128x1_done
    stp     d0,  d1,  [x3, #0]
    stp     d2,  d3,  [x3, #16]
    stp     d4,  d5,  [x3, #32]
    stp     d6,  d7,  [x3, #48]
    stp     d8,  d9,  [x3, #64]
    stp     d10, d11, [x3, #80]
    stp     d12, d13, [x3, #96]
    stp     d14, d15, [x3, #112]
    stp     d16, d17, [x3, #128]
    stp     d18, d19, [x3, #144]
    stp     d20, d21, [x3, #160]
    stp     d22, d23, [x3, #176]
    str     d24,      [x3, #192]

L_shk128x1_done:
    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
L_shk128x1_ret:
    ret

// -----------------------------------------------------------------------------
// void fsus_slh_fors_leaf_x2_arm64(
//     const uint8_t pk_seed[24], const uint8_t sk_seed[24],
//     const uint8_t prf_adrs0[32], const uint8_t prf_adrs1[32],
//     const uint8_t tree_adrs0[32], const uint8_t tree_adrs1[32],
//     uint8_t out0[24], uint8_t out1[24])
//   Fused FORS PRF -> F completely in NEON registers (zero secret sk stack spill!).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_slh_fors_leaf_x2_arm64)
SYM(fsus_slh_fors_leaf_x2_arm64):
    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    mov     x8, x1                      // sk_seed
    mov     x9, x0
    ld1r    {v0.2d}, [x9], #8
    ld1r    {v1.2d}, [x9], #8
    ld1r    {v2.2d}, [x9]

    ld1     {v25.2d, v26.2d}, [x2]
    ld1     {v27.2d, v28.2d}, [x3]
    zip1    v3.2d, v25.2d, v27.2d
    zip2    v4.2d, v25.2d, v27.2d
    zip1    v5.2d, v26.2d, v28.2d
    zip2    v6.2d, v26.2d, v28.2d

    ld1r    {v7.2d}, [x8], #8
    ld1r    {v8.2d}, [x8], #8
    ld1r    {v9.2d}, [x8]

    mov     x10, #0x1F
    dup     v10.2d, x10
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movz    x10, #0x8000, lsl #48
    dup     v16.2d, x10
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x2_core

    // F(pk_seed, tree_adrs0/1, sk=v0..v2) -> leaf in v0..v2
    mov     v7.16b, v0.16b
    mov     v8.16b, v1.16b
    mov     v9.16b, v2.16b

    mov     x9, x0
    ld1r    {v0.2d}, [x9], #8
    ld1r    {v1.2d}, [x9], #8
    ld1r    {v2.2d}, [x9]

    ld1     {v25.2d, v26.2d}, [x4]
    ld1     {v27.2d, v28.2d}, [x5]
    zip1    v3.2d, v25.2d, v27.2d
    zip2    v4.2d, v25.2d, v27.2d
    zip1    v5.2d, v26.2d, v28.2d
    zip2    v6.2d, v26.2d, v28.2d

    mov     x10, #0x1F
    dup     v10.2d, x10
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movz    x10, #0x8000, lsl #48
    dup     v16.2d, x10
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x2_core

    uzp1    v25.2d, v0.2d, v1.2d
    uzp2    v26.2d, v0.2d, v1.2d
    str     q25, [x6]
    str     d2,  [x6, #16]
    str     q26, [x7]
    ext     v27.16b, v2.16b, v2.16b, #8
    str     d27, [x7, #16]

    SCRUB_CALLER_VREGS
    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
    ret

// -----------------------------------------------------------------------------
// void fsus_slh_merkle_auth_x1_arm64(
//     const uint8_t pk_seed[24], const uint8_t tree_adrs[32],
//     uint8_t cur_inout[24], const uint8_t* auth_path,
//     uint32_t leaf_idx, uint32_t tree_height)
//   Runs all `tree_height` Merkle auth steps in-register (public verify path).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_slh_merkle_auth_x1_arm64)
SYM(fsus_slh_merkle_auth_x1_arm64):
    cbz     w5, L_merkle_x1_ret

    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    mov     x8, x1                      // tree_adrs (preserved across L_keccak_f1600_x1_core)
    ldp     d0, d1, [x2]
    ldr     d2,     [x2, #16]
    mov     w6, #1                      // height = 1..tree_height

    .p2align 4
L_merkle_x1_loop:
    ldp     d25, d26, [x3]
    ldr     d27,      [x3, #16]
    add     x3, x3, #24

    tst     w4, #1
    lsr     w4, w4, #1
    b.ne    L_merkle_x1_right
    mov     v7.8b,  v0.8b
    mov     v8.8b,  v1.8b
    mov     v9.8b,  v2.8b
    mov     v10.8b, v25.8b
    mov     v11.8b, v26.8b
    mov     v12.8b, v27.8b
    b       L_merkle_x1_hash
L_merkle_x1_right:
    mov     v7.8b,  v25.8b
    mov     v8.8b,  v26.8b
    mov     v9.8b,  v27.8b
    mov     v10.8b, v0.8b
    mov     v11.8b, v1.8b
    mov     v12.8b, v2.8b
L_merkle_x1_hash:
    ldp     d0, d1, [x0]
    ldr     d2,     [x0, #16]
    ldp     d3, d4, [x8]
    ldr     d5,     [x8, #16]

    rev     w9,  w6                     // big-endian height
    rev     w10, w4                     // big-endian tree_index
    orr     x9,  x9, x10, lsl #32
    fmov    d6,  x9

    mov     x9, #0x1F
    fmov    d13, x9
    movi    v14.8b, #0
    movi    v15.8b, #0
    movz    x9, #0x8000, lsl #48
    fmov    d16, x9
    movi    v17.8b, #0
    movi    v18.8b, #0
    movi    v19.8b, #0
    movi    v20.8b, #0
    movi    v21.8b, #0
    movi    v22.8b, #0
    movi    v23.8b, #0
    movi    v24.8b, #0

    bl      L_keccak_f1600_x1_core

    add     w6, w6, #1
    subs    w5, w5, #1
    b.ne    L_merkle_x1_loop

    stp     d0, d1, [x2]
    str     d2,     [x2, #16]

    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
L_merkle_x1_ret:
    ret

// -----------------------------------------------------------------------------
// void fsus_slh_fors_auth_x2_arm64(
//     const uint8_t pk_seed[24], const uint8_t tree_adrs_base[32],
//     const uint8_t sig0[24], const uint8_t sig1[24],
//     const uint8_t* auth0, const uint8_t* auth1,
//     uint32_t idx0, uint32_t idx1,
//     uint8_t out0[24], uint8_t out1[24])
//   Fused FORS F + 14 Merkle H steps for 2 trees completely in NEON registers!
//   Args: x0..x7 = args 0..7, [sp+80] = out0, [sp+88] = out1.
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_slh_fors_auth_x2_arm64)
SYM(fsus_slh_fors_auth_x2_arm64):
    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    mov     x8, x1                      // tree_adrs_base (bytes 0..23 shared across both trees!)

    // Step 0: F(pk_seed, adrs(h=0, idx0/idx1), sig0/sig1) -> v0..v2
    mov     x9, x0
    ld1r    {v0.2d}, [x9], #8
    ld1r    {v1.2d}, [x9], #8
    ld1r    {v2.2d}, [x9]

    mov     x9, x8
    ld1r    {v3.2d}, [x9], #8
    ld1r    {v4.2d}, [x9], #8
    ld1r    {v5.2d}, [x9]

    rev     w9,  w6
    rev     w10, w7
    lsl     x9,  x9,  #32
    lsl     x10, x10, #32
    fmov    d6,  x9
    ins     v6.d[1], x10

    ldp     d25, d26, [x2]
    ldr     d27,      [x2, #16]
    ldp     d28, d29, [x3]
    ldr     d30,      [x3, #16]
    zip1    v7.2d, v25.2d, v28.2d
    zip1    v8.2d, v26.2d, v29.2d
    zip1    v9.2d, v27.2d, v30.2d

    mov     x9, #0x1F
    dup     v10.2d, x9
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movz    x9, #0x8000, lsl #48
    dup     v16.2d, x9
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x2_core

    // Steps h = 1..14: branchless bsl left/right swap + 2-way H completely in NEON regs!
    mov     w11, #1
    .p2align 4
L_fors_auth_x2_loop:
    ldp     d25, d26, [x4]
    ldr     d27,      [x4, #16]
    add     x4, x4, #24
    ldp     d28, d29, [x5]
    ldr     d30,      [x5, #16]
    add     x5, x5, #24
    zip1    v25.2d, v25.2d, v28.2d
    zip1    v26.2d, v26.2d, v29.2d
    zip1    v27.2d, v27.2d, v30.2d

    // Lane masks: ~0 if (idx & 1) != 0 (cur is right -> lhs=auth, rhs=cur), else 0
    tst     w6, #1
    csetm   x9, ne
    tst     w7, #1
    csetm   x10, ne
    fmov    d28, x9
    ins     v28.d[1], x10

    mov     v7.16b,  v28.16b
    mov     v8.16b,  v28.16b
    mov     v9.16b,  v28.16b
    bsl     v7.16b,  v25.16b, v0.16b
    bsl     v8.16b,  v26.16b, v1.16b
    bsl     v9.16b,  v27.16b, v2.16b

    mov     v10.16b, v28.16b
    mov     v11.16b, v28.16b
    mov     v12.16b, v28.16b
    bsl     v10.16b, v0.16b,  v25.16b
    bsl     v11.16b, v1.16b,  v26.16b
    bsl     v12.16b, v2.16b,  v27.16b

    lsr     w6, w6, #1
    lsr     w7, w7, #1

    mov     x9, x0
    ld1r    {v0.2d}, [x9], #8
    ld1r    {v1.2d}, [x9], #8
    ld1r    {v2.2d}, [x9]

    mov     x9, x8
    ld1r    {v3.2d}, [x9], #8
    ld1r    {v4.2d}, [x9], #8
    ld1r    {v5.2d}, [x9]

    rev     w12, w11                    // big-endian height
    rev     w9,  w6                     // big-endian idx0
    rev     w10, w7                     // big-endian idx1
    orr     x9,  x12, x9,  lsl #32
    orr     x10, x12, x10, lsl #32
    fmov    d6,  x9
    ins     v6.d[1], x10

    mov     x9, #0x1F
    dup     v13.2d, x9
    movi    v14.16b, #0
    movi    v15.16b, #0
    movz    x9, #0x8000, lsl #48
    dup     v16.2d, x9
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x2_core

    add     w11, w11, #1
    cmp     w11, #15
    b.ne    L_fors_auth_x2_loop

    ldr     x9,  [sp, #80]              // out0
    ldr     x10, [sp, #88]              // out1
    uzp1    v25.2d, v0.2d, v1.2d
    uzp2    v26.2d, v0.2d, v1.2d
    str     q25, [x9]
    str     d2,  [x9, #16]
    str     q26, [x10]
    ext     v27.16b, v2.16b, v2.16b, #8
    str     d27, [x10, #16]

    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
    ret

// =============================================================================
// Phase 50: Register-resident 2-way SLH-DSA T_len for two 1224-byte WOTS+ PKs!
// void fsus_slh_tl_wots_x2_arm64(
//     const uint8_t pk_seed[24], const uint8_t adrs0[32], const uint8_t adrs1[32],
//     const uint8_t ml0[1224], const uint8_t ml1[1224],
//     uint8_t out0[24], uint8_t out1[24])
//   Total input per lane = 24 + 32 + 1224 = 1280 B = 9 * 136 B + 56 B (10 perms).
//   Zero stack copy, zero state reload/spill across all 10 permutations!
// =============================================================================
.macro ABSORB_X2_PAIR va, vb, p0, p1
    ldr     q25, [\p0], #16
    ldr     q26, [\p1], #16
    zip1    v27.2d, v25.2d, v26.2d
    zip2    v28.2d, v25.2d, v26.2d
    eor     \va\().16b, \va\().16b, v27.16b
    eor     \vb\().16b, \vb\().16b, v28.16b
.endm

.macro ABSORB_X2_ONE va, p0, p1
    ldr     d25, [\p0], #8
    ldr     d26, [\p1], #8
    zip1    v27.2d, v25.2d, v26.2d
    eor     \va\().16b, \va\().16b, v27.16b
.endm

    .p2align 4
    .globl SYM(fsus_slh_tl_wots_x2_arm64)
SYM(fsus_slh_tl_wots_x2_arm64):
    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    // Block 0 (17 words = 136 B): pk_seed[0..2] + adrs[3..6] + ml[0..9] (80 B)
    mov     x9, x0
    ld1r    {v0.2d}, [x9], #8
    ld1r    {v1.2d}, [x9], #8
    ld1r    {v2.2d}, [x9]

    ld1     {v25.2d, v26.2d}, [x1]
    ld1     {v27.2d, v28.2d}, [x2]
    zip1    v3.2d, v25.2d, v27.2d
    zip2    v4.2d, v25.2d, v27.2d
    zip1    v5.2d, v26.2d, v28.2d
    zip2    v6.2d, v26.2d, v28.2d

    ldr     q25, [x3], #16
    ldr q26, [x4], #16
    zip1 v7.2d,  v25.2d, v26.2d
    zip2 v8.2d,  v25.2d, v26.2d
    ldr     q25, [x3], #16
    ldr q26, [x4], #16
    zip1 v9.2d,  v25.2d, v26.2d
    zip2 v10.2d, v25.2d, v26.2d
    ldr     q25, [x3], #16
    ldr q26, [x4], #16
    zip1 v11.2d, v25.2d, v26.2d
    zip2 v12.2d, v25.2d, v26.2d
    ldr     q25, [x3], #16
    ldr q26, [x4], #16
    zip1 v13.2d, v25.2d, v26.2d
    zip2 v14.2d, v25.2d, v26.2d
    ldr     q25, [x3], #16
    ldr q26, [x4], #16
    zip1 v15.2d, v25.2d, v26.2d
    zip2 v16.2d, v25.2d, v26.2d

    movi    v17.16b, #0
    movi v18.16b, #0
    movi v19.16b, #0
    movi v20.16b, #0
    movi    v21.16b, #0
    movi v22.16b, #0
    movi v23.16b, #0
    movi v24.16b, #0

    bl      L_keccak_f1600_x2_core

    // Blocks 1..8 (8 full 136-byte blocks = 1088 B)
    mov     x11, #8
    .p2align 4
L_tl_wots_blk_loop:
    ABSORB_X2_PAIR v0,  v1,  x3, x4
    ABSORB_X2_PAIR v2,  v3,  x3, x4
    ABSORB_X2_PAIR v4,  v5,  x3, x4
    ABSORB_X2_PAIR v6,  v7,  x3, x4
    ABSORB_X2_PAIR v8,  v9,  x3, x4
    ABSORB_X2_PAIR v10, v11, x3, x4
    ABSORB_X2_PAIR v12, v13, x3, x4
    ABSORB_X2_PAIR v14, v15, x3, x4
    ABSORB_X2_ONE  v16,      x3, x4
    bl      L_keccak_f1600_x2_core
    subs    x11, x11, #1
    b.ne    L_tl_wots_blk_loop

    // Block 9 (tail: 7 words = 56 B + 0x1F at word 7 + 0x80<<56 at word 16)
    ABSORB_X2_PAIR v0, v1, x3, x4
    ABSORB_X2_PAIR v2, v3, x3, x4
    ABSORB_X2_PAIR v4, v5, x3, x4
    ABSORB_X2_ONE  v6,     x3, x4
    mov     x10, #0x1F
    dup     v25.2d, x10
    eor     v7.16b, v7.16b, v25.16b
    movz    x10, #0x8000, lsl #48
    dup     v26.2d, x10
    eor     v16.16b, v16.16b, v26.16b

    bl      L_keccak_f1600_x2_core

    uzp1    v25.2d, v0.2d, v1.2d
    uzp2    v26.2d, v0.2d, v1.2d
    str     q25, [x5]
    str     d2,  [x5, #16]
    str     q26, [x6]
    ext     v27.16b, v2.16b, v2.16b, #8
    str     d27, [x6, #16]

    SCRUB_CALLER_VREGS
    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
    ret

// =============================================================================
// Phase 50: Hybrid 3-Way ARM64 Keccak-f[1600] Core (2-Way NEON FEAT_SHA3 +
//           1-Way 25-GPR Scalar ALU interleaved round-by-round!).
//   - NEON lanes 0 & 1: v0..v24 (clobbers v25..v31)
//   - Scalar lane 2:    x0..x17, x19..x25 (skips Apple-reserved x18!)
//   - Scratch GPRs:     x26 (t0), x27 (t1), x28 (t2)
//   - Stack scratch:    [sp, #0..32] = C0..C4, [sp, #40] = rc_ptr, [sp, #48] = cnt
//   Zero x18 accesses; 100% constant-time!
// =============================================================================
// Pure scalar Chi row macro (uses x26..x29 scratch; zero x18 accesses).
.macro SCALAR_CHI_ROW a0, a1, a2, a3, a4
    bic     x28, \a2, \a1
    bic     x29, \a3, \a2
    eor     x26, \a0, x28
    eor     x27, \a1, x29
    bic     x28, \a4, \a3
    bic     x29, \a0, \a4
    eor     \a2, \a2, x28
    eor     \a3, \a3, x29
    bic     x28, \a1, \a0
    eor     \a4, \a4, x28
    mov     \a0, x26
    mov     \a1, x27
.endm

.macro KECCAK_ROUND_X3 r00,r01,r02,r03,r04, r10,r11,r12,r13,r14, r20,r21,r22,r23,r24, r30,r31,r32,r33,r34, r40,r41,r42,r43,r44, f0,f1,f2,f3,f4
    // --- Phase 1: Depth-3 parallel scalar Theta + 5-wide NEON Theta (saturates all 6 ALU + 4 NEON pipes!) ---
    eor3    \f0\().16b, \r00\().16b, \r10\().16b, \r20\().16b
    eor     x26, x0,  x5
    eor     x27, x10, x15
    eor     x28, x1,  x6
    eor     x29, x11, x16
    eor3    \f1\().16b, \r01\().16b, \r11\().16b, \r21\().16b
    eor     x26, x26, x27
    eor     x28, x28, x29
    eor     x26, x26, x21           // C0 -> [sp, #0]
    eor     x28, x28, x22           // C1 -> [sp, #8]
    str     x26, [sp, #0]           // 64-bit str matches 64-bit ldr (avoids stp->ldr STLF stall!)
    str     x28, [sp, #8]
    eor3    \f2\().16b, \r02\().16b, \r12\().16b, \r22\().16b
    eor     x26, x2,  x7
    eor     x29, x12, x17
    eor     x27, x3,  x8
    eor     x28, x4,  x9
    eor3    \f3\().16b, \r03\().16b, \r13\().16b, \r23\().16b
    eor     x26, x26, x29
    eor     x29, x13, x19
    eor     x26, x26, x23           // x26 = C2 (in-reg!)
    eor     x27, x27, x29
    eor3    \f4\().16b, \r04\().16b, \r14\().16b, \r24\().16b
    eor     x29, x14, x20
    eor     x27, x27, x24           // x27 = C3 (in-reg!)
    eor     x28, x28, x29
    eor     x28, x28, x25           // x28 = C4 (in-reg!)

    eor3    \f0\().16b, \f0\().16b,  \r30\().16b, \r40\().16b
    eor3    \f1\().16b, \f1\().16b,  \r31\().16b, \r41\().16b
    eor3    \f2\().16b, \f2\().16b,  \r32\().16b, \r42\().16b
    eor3    \f3\().16b, \f3\().16b,  \r33\().16b, \r43\().16b
    eor3    \f4\().16b, \f4\().16b,  \r34\().16b, \r44\().16b

    // D3 = C2 ^ rotl(C4, 1) [0 loads! x26=C2, x28=C4 -> x29=D3]
    rax1    v30.2d,     \f4\().2d,   \f1\().2d
    eor     x29, x26, x28, ror #63
    eor     x3,  x3,  x29
    eor     x8,  x8,  x29
    eor     x13, x13, x29
    eor     x19, x19, x29
    eor     x24, x24, x29

    // D0 = C4 ^ rotl(C1, 1) [1 load C1->x29; overwrites x28 (C4 dead!), keeps C1 in x29!]
    rax1    v31.2d,     \f0\().2d,   \f2\().2d
    ldr     x29, [sp, #8]
    eor     x28, x28, x29, ror #63
    eor     x0,  x0,  x28
    eor     x5,  x5,  x28
    eor     x10, x10, x28
    eor     x15, x15, x28
    eor     x21, x21, x28

    // D2 = C1 ^ rotl(C3, 1) [0 loads! x29=C1, x27=C3 -> overwrites x29 (C1 dead!)]
    rax1    \f1\().2d,  \f1\().2d,   \f3\().2d
    eor     x29, x29, x27, ror #63
    eor     x2,  x2,  x29
    eor     x7,  x7,  x29
    eor     x12, x12, x29
    eor     x17, x17, x29
    eor     x23, x23, x29

    // D4 = C3 ^ rotl(C0, 1) [1 load C0->x28; overwrites x27 (C3 dead!), keeps C0 in x28!]
    rax1    \f2\().2d,  \f2\().2d,   \f4\().2d
    ldr     x28, [sp, #0]
    eor     x27, x27, x28, ror #63
    eor     x4,  x4,  x27
    eor     x9,  x9,  x27
    eor     x14, x14, x27
    eor     x20, x20, x27
    eor     x25, x25, x27

    // D1 = C0 ^ rotl(C2, 1) [0 loads! x28=C0, x26=C2 -> overwrites x26!]
    rax1    \f3\().2d,  \f3\().2d,   \f0\().2d
    eor     x26, x28, x26, ror #63
    eor     x1,  x1,  x26
    eor     x6,  x6,  x26
    eor     x11, x11, x26
    eor     x16, x16, x26
    eor     x22, x22, x26

    // --- Phase 2 & 3: Row-grouped zero-mov NEON (xar + bcax interleaved across all 4 pipes) ---
    // Interleaved with Scalar 24-cycle ror + 5-row SCALAR_CHI on the 6 scalar ALU pipes!
    // NEON Row 0 Rho+Pi + Scalar ror[0..4]
    eor     \r00\().16b, \r00\().16b, v30.16b
    ror     x26, x1,  #63
    xar     \r11\().2d,  \r11\().2d,  v31.2d,    #20
    ror     x1,  x6,  #20
    xar     \r22\().2d,  \r22\().2d,  \f1\().2d, #21
    ror     x6,  x9,  #44
    xar     \r33\().2d,  \r33\().2d,  \f2\().2d, #43
    ror     x9,  x23, #3
    xar     \r44\().2d,  \r44\().2d,  \f3\().2d, #50
    ror     x23, x14, #25

    // NEON Row 0 Chi + Row 1 Rho+Pi + Scalar ror[5..9]
    bcax    \f0\().16b,  \r00\().16b, \r22\().16b, \r11\().16b
    xar     \r03\().2d,  \r03\().2d,  \f2\().2d,   #36
    ror     x14, x21, #46
    bcax    \f4\().16b,  \r11\().16b, \r33\().16b, \r22\().16b
    xar     \r14\().2d,  \r14\().2d,  \f3\().2d,   #44
    ror     x21, x2,  #2
    bcax    \r22\().16b, \r22\().16b, \r44\().16b, \r33\().16b
    xar     \r20\().2d,  \r20\().2d,  v30.2d,      #61
    ror     x2,  x12, #21
    bcax    \r33\().16b, \r33\().16b, \r00\().16b, \r44\().16b
    xar     \r31\().2d,  \r31\().2d,  v31.2d,      #19
    ror     x12, x13, #39
    bcax    \r44\().16b, \r44\().16b, \r11\().16b, \r00\().16b
    xar     \r42\().2d,  \r42\().2d,  \f1\().2d,   #3
    ld1r    {\r00\().2d}, [x30]
    ror     x13, x20, #56
    eor     \f0\().16b,  \f0\().16b,  \r00\().16b

    // NEON Row 1 Chi + Row 2 Rho+Pi + Scalar ror[10..16]
    bcax    \r00\().16b, \r14\().16b, \r31\().16b, \r20\().16b
    xar     \r01\().2d,  \r01\().2d,  v31.2d,      #63
    ror     x20, x24, #8
    ror     x24, x15, #23
    bcax    \r11\().16b, \r20\().16b, \r42\().16b, \r31\().16b
    xar     \r12\().2d,  \r12\().2d,  \f1\().2d,   #58
    ror     x15, x4,  #37
    ror     x4,  x25, #50
    bcax    \r31\().16b, \r31\().16b, \r03\().16b, \r42\().16b
    xar     \r23\().2d,  \r23\().2d,  \f2\().2d,   #39
    ror     x25, x22, #62
    bcax    \r42\().16b, \r42\().16b, \r14\().16b, \r03\().16b
    xar     \r34\().2d,  \r34\().2d,  \f3\().2d,   #56
    ror     x22, x8,  #9
    bcax    \r03\().16b, \r03\().16b, \r20\().16b, \r14\().16b
    xar     \r40\().2d,  \r40\().2d,  v30.2d,      #46
    ror     x8,  x16, #19

    // NEON Row 2 Chi + Row 4 Rho+Pi + Scalar ror[17..23] + mov x10, x26
    bcax    \r14\().16b, \r40\().16b, \r12\().16b, \r01\().16b
    xar     \r02\().2d,  \r02\().2d,  \f1\().2d,   #2
    ror     x16, x5,  #28
    ror     x5,  x3,  #36
    bcax    \r20\().16b, \r01\().16b, \r23\().16b, \r12\().16b
    xar     \r13\().2d,  \r13\().2d,  \f2\().2d,   #9
    ror     x3,  x19, #43
    ror     x19, x17, #49
    bcax    \r12\().16b, \r12\().16b, \r34\().16b, \r23\().16b
    xar     \r24\().2d,  \r24\().2d,  \f3\().2d,   #25
    ror     x17, x11, #54
    bcax    \r23\().16b, \r23\().16b, \r40\().16b, \r34\().16b
    xar     \r30\().2d,  \r30\().2d,  v30.2d,      #23
    ror     x11, x7,  #58
    bcax    \r34\().16b, \r34\().16b, \r01\().16b, \r40\().16b
    xar     \r41\().2d,  \r41\().2d,  v31.2d,      #62
    ror     x7,  x10, #61
    mov     x10, x26

    // NEON Row 4 Chi + Row 3 Rho+Pi interleaved with Scalar Chi Rows 2, 3, 4
    bcax    \r40\().16b, \r30\().16b, \r02\().16b, \r41\().16b
    xar     \r04\().2d,  \r04\().2d,  \f3\().2d,   #37
    SCALAR_CHI_ROW x10, x11, x12, x13, x14
    bcax    \r01\().16b, \r41\().16b, \r13\().16b, \r02\().16b
    xar     \r10\().2d,  \r10\().2d,  v30.2d,      #28
    SCALAR_CHI_ROW x15, x16, x17, x19, x20
    bcax    \r02\().16b, \r02\().16b, \r24\().16b, \r13\().16b
    xar     \r21\().2d,  \r21\().2d,  v31.2d,      #54
    bcax    \r13\().16b, \r13\().16b, \r30\().16b, \r24\().16b
    xar     \r32\().2d,  \r32\().2d,  \f1\().2d,   #49
    SCALAR_CHI_ROW x21, x22, x23, x24, x25
    bcax    \r24\().16b, \r24\().16b, \r41\().16b, \r30\().16b
    xar     \r43\().2d,  \r43\().2d,  \f2\().2d,   #8

    // NEON Row 3 Chi interleaved with Scalar Chi Rows 0 & 1 + Scalar Iota (NEON Iota done early!)
    bcax    \r30\().16b, \r21\().16b, \r43\().16b, \r32\().16b
    SCALAR_CHI_ROW x0, x1, x2, x3, x4
    bcax    \r41\().16b, \r32\().16b, \r04\().16b, \r43\().16b
    ldr     x27, [x30], #8
    eor     x0, x0, x27
    bcax    \r43\().16b, \r43\().16b, \r10\().16b, \r04\().16b
    bcax    \r04\().16b, \r04\().16b, \r21\().16b, \r10\().16b
    SCALAR_CHI_ROW x5, x6, x7, x8, x9
    bcax    \r10\().16b, \r10\().16b, \r32\().16b, \r21\().16b
.endm

    .p2align 6
L_keccak_f1600_x3_core:
    stp     x29, x30, [sp, #32]
    load_sym_addr x30, L_keccak_rc
    mov     x27, #4
    str     x27, [sp, #48]
    .p2align 4
L_k3_core_loop:
    KECCAK_ROUND_X3 v0,v1,v2,v3,v4, v5,v6,v7,v8,v9, v10,v11,v12,v13,v14, v15,v16,v17,v18,v19, v20,v21,v22,v23,v24, v25,v26,v27,v28,v29
    KECCAK_ROUND_X3 v25,v29,v12,v18,v24, v3,v0,v6,v16,v22, v10,v7,v13,v19,v9, v4,v5,v15,v21,v23, v2,v8,v14,v20,v1, v26,v11,v27,v28,v17
    KECCAK_ROUND_X3 v26,v17,v13,v21,v1, v18,v25,v0,v5,v14, v10,v6,v19,v23,v22, v24,v3,v4,v8,v20, v12,v16,v9,v2,v29, v11,v7,v27,v28,v15
    KECCAK_ROUND_X3 v11,v15,v19,v8,v29, v21,v26,v25,v3,v9, v10,v0,v23,v20,v14, v1,v18,v24,v16,v2, v13,v5,v22,v12,v17, v7,v6,v27,v28,v4
    KECCAK_ROUND_X3 v7,v4,v23,v16,v17, v8,v11,v26,v18,v22, v10,v25,v20,v2,v9, v29,v21,v1,v5,v12, v19,v3,v14,v13,v15, v6,v0,v27,v28,v24
    KECCAK_ROUND_X3 v6,v24,v20,v5,v15, v16,v7,v11,v21,v14, v10,v26,v2,v12,v22, v17,v8,v29,v3,v13, v23,v18,v9,v19,v4, v0,v25,v27,v28,v1
    ldr     x27, [sp, #48]
    subs    x27, x27, #1
    str     x27, [sp, #48]
    b.ne    L_k3_core_loop
    ldp     x29, x30, [sp, #32]
    ret

.macro SCRUB_X3_GPRS
    mov     x0,  #0
    mov x1,  #0
    mov x2,  #0
    mov x3,  #0
    mov x4,  #0
    mov     x5,  #0
    mov x6,  #0
    mov x7,  #0
    mov x8,  #0
    mov x9,  #0
    mov     x10, #0
    mov x11, #0
    mov x12, #0
    mov x13, #0
    mov x14, #0
    mov     x15, #0
    mov x16, #0
    mov x17, #0
    mov x19, #0
    mov x20, #0
    mov     x21, #0
    mov x22, #0
    mov x23, #0
    mov x24, #0
    mov x25, #0
    mov     x26, #0
    mov x27, #0
    mov x28, #0
.endm

// -----------------------------------------------------------------------------
// void fsus_slh_wots_chain_x3_arm64(const SlhWots3Args* args)
//   3-way fused PRF + 15 WOTS+ chain steps (16 perms x 3 lanes, 0 wasted lanes on kLen=51!).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_slh_wots_chain_x3_arm64)
SYM(fsus_slh_wots_chain_x3_arm64):
    sub     sp, sp, #368
    stp     x19, x20, [sp, #192]
    stp     x21, x22, [sp, #208]
    stp     x23, x24, [sp, #224]
    stp     x25, x26, [sp, #240]
    stp     x27, x28, [sp, #256]
    stp     d8,  d9,  [sp, #272]
    stp     d10, d11, [sp, #288]
    stp     d12, d13, [sp, #304]
    stp     d14, d15, [sp, #320]
    stp     x29, x30, [sp, #336]

    str     x0, [sp, #56]
    mov     x28, x0

    ldr     x26, [x28, #0]
    ldp     x0,  x1,  [x26]
    ldr     x2,       [x26, #16]
    stp     x0,  x1,  [sp, #72]
    str     x2,       [sp, #88]
    dup     v0.2d, x0
    dup     v1.2d, x1
    dup     v2.2d, x2

    ldr     x26, [x28, #40]
    ldr     x27, [x28, #48]
    ld1     {v25.2d, v26.2d}, [x26]
    ld1     {v27.2d, v28.2d}, [x27]
    zip1    v3.2d, v25.2d, v27.2d
    zip2    v4.2d, v25.2d, v27.2d
    zip1    v5.2d, v26.2d, v28.2d
    zip2    v6.2d, v26.2d, v28.2d
    stp     q3, q4, [sp, #96]
    stp     q5, q6, [sp, #128]
    ldr     x26, [x28, #56]
    ldp     x3,  x4,  [x26]
    ldp     x5,  x6,  [x26, #16]
    stp     x3,  x4,  [sp, #160]
    stp     x5,  x6,  [sp, #176]

    ldr     x26, [x28, #16]
    ldr     x27, [x28, #24]
    ld1     {v25.2d, v26.2d}, [x26]
    ld1     {v27.2d, v28.2d}, [x27]
    zip1    v3.2d, v25.2d, v27.2d
    zip2    v4.2d, v25.2d, v27.2d
    zip1    v5.2d, v26.2d, v28.2d
    zip2    v6.2d, v26.2d, v28.2d
    ldr     x26, [x28, #32]
    ldp     x3,  x4,  [x26]
    ldp     x5,  x6,  [x26, #16]

    ldr     x26, [x28, #8]
    ldp     x7,  x8,  [x26]
    ldr     x9,       [x26, #16]
    dup     v7.2d, x7
    dup     v8.2d, x8
    dup     v9.2d, x9

    mov     x10, #0x1F
    dup     v10.2d, x10
    mov     x11, #0
    mov x12, #0
    mov x13, #0
    mov x14, #0
    mov x15, #0
    movz    x16, #0x8000, lsl #48
    dup     v16.2d, x16
    mov     x17, #0
    mov x19, #0
    mov x20, #0
    mov     x21, #0
    mov x22, #0
    mov x23, #0
    mov x24, #0
    mov x25, #0
    movi    v11.16b, #0
    movi v12.16b, #0
    movi v13.16b, #0
    movi v14.16b, #0
    movi v15.16b, #0
    movi    v17.16b, #0
    movi v18.16b, #0
    movi v19.16b, #0
    movi v20.16b, #0
    movi    v21.16b, #0
    movi v22.16b, #0
    movi v23.16b, #0
    movi v24.16b, #0

    bl      L_keccak_f1600_x3_core

    str     xzr, [sp, #64]
    .p2align 4
L_wots_x3_step:
    mov     v7.16b, v0.16b
    mov v8.16b, v1.16b
    mov v9.16b, v2.16b
    mov     x7, x0
    mov x8, x1
    mov x9, x2

    add     x26, sp, #72
    ldp     x0,  x1,  [x26]
    ldr     x2,       [x26, #16]
    ld1r    {v0.2d}, [x26], #8
    ld1r    {v1.2d}, [x26], #8
    ld1r    {v2.2d}, [x26]

    ldp     q3,  q4,  [sp, #96]
    ldp     q5,  q6,  [sp, #128]
    ldp     x3,  x4,  [sp, #160]
    ldp     x5,  x6,  [sp, #176]

    ldr     x26, [sp, #64]
    lsl     x27, x26, #56
    dup     v29.2d, x27
    orr     v6.16b, v6.16b, v29.16b
    orr     x6,  x6,  x27

    mov     x10, #0x1F
    dup     v10.2d, x10
    mov     x11, #0
    mov x12, #0
    mov x13, #0
    mov x14, #0
    mov x15, #0
    movz    x16, #0x8000, lsl #48
    dup     v16.2d, x16
    mov     x17, #0
    mov x19, #0
    mov x20, #0
    mov     x21, #0
    mov x22, #0
    mov x23, #0
    mov x24, #0
    mov x25, #0
    movi    v11.16b, #0
    movi v12.16b, #0
    movi v13.16b, #0
    movi v14.16b, #0
    movi v15.16b, #0
    movi    v17.16b, #0
    movi v18.16b, #0
    movi v19.16b, #0
    movi v20.16b, #0
    movi    v21.16b, #0
    movi v22.16b, #0
    movi v23.16b, #0
    movi v24.16b, #0

    bl      L_keccak_f1600_x3_core

    ldr     x26, [sp, #64]
    add     x26, x26, #1
    str     x26, [sp, #64]
    cmp     x26, #15
    b.ne    L_wots_x3_step

    ldr     x28, [sp, #56]
    ldr     x26, [x28, #64]
    ldr     x27, [x28, #72]
    uzp1    v25.2d, v0.2d, v1.2d
    uzp2    v26.2d, v0.2d, v1.2d
    str     q25, [x26]
    str     d2,  [x26, #16]
    str     q26, [x27]
    ext     v27.16b, v2.16b, v2.16b, #8
    str     d27, [x27, #16]

    ldr     x26, [x28, #80]
    stp     x0,  x1,  [x26]
    str     x2,       [x26, #16]

    stp     xzr, xzr, [sp, #0]
    stp     xzr, xzr, [sp, #16]
    stp     xzr, xzr, [sp, #32]
    SCRUB_CALLER_VREGS
    SCRUB_X3_GPRS
    ldp     x29, x30, [sp, #336]
    ldp     d14, d15, [sp, #320]
    ldp     d12, d13, [sp, #304]
    ldp     d10, d11, [sp, #288]
    ldp     d8,  d9,  [sp, #272]
    ldp     x27, x28, [sp, #256]
    ldp     x25, x26, [sp, #240]
    ldp     x23, x24, [sp, #224]
    ldp     x21, x22, [sp, #208]
    ldp     x19, x20, [sp, #192]
    add     sp, sp, #368
    ret

// -----------------------------------------------------------------------------
// void fsus_slh_fors_leaf_x3_arm64(const SlhWots3Args* args)
//   3-way fused FORS PRF -> F completely in registers (zero secret sk stack spill!).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_slh_fors_leaf_x3_arm64)
SYM(fsus_slh_fors_leaf_x3_arm64):
    sub     sp, sp, #368
    stp     x19, x20, [sp, #192]
    stp     x21, x22, [sp, #208]
    stp     x23, x24, [sp, #224]
    stp     x25, x26, [sp, #240]
    stp     x27, x28, [sp, #256]
    stp     d8,  d9,  [sp, #272]
    stp     d10, d11, [sp, #288]
    stp     d12, d13, [sp, #304]
    stp     d14, d15, [sp, #320]
    stp     x29, x30, [sp, #336]

    str     x0, [sp, #56]
    mov     x28, x0

    ldr     x26, [x28, #0]
    ldp     x0,  x1,  [x26]
    ldr     x2,       [x26, #16]
    stp     x0,  x1,  [sp, #72]
    str     x2,       [sp, #88]
    dup     v0.2d, x0
    dup     v1.2d, x1
    dup     v2.2d, x2

    ldr     x26, [x28, #16]
    ldr     x27, [x28, #24]
    ld1     {v25.2d, v26.2d}, [x26]
    ld1     {v27.2d, v28.2d}, [x27]
    zip1    v3.2d, v25.2d, v27.2d
    zip2    v4.2d, v25.2d, v27.2d
    zip1    v5.2d, v26.2d, v28.2d
    zip2    v6.2d, v26.2d, v28.2d
    ldr     x26, [x28, #32]
    ldp     x3,  x4,  [x26]
    ldp     x5,  x6,  [x26, #16]

    ldr     x26, [x28, #8]
    ldp     x7,  x8,  [x26]
    ldr     x9,       [x26, #16]
    dup     v7.2d, x7
    dup     v8.2d, x8
    dup     v9.2d, x9

    mov     x10, #0x1F
    dup     v10.2d, x10
    mov     x11, #0
    mov x12, #0
    mov x13, #0
    mov x14, #0
    mov x15, #0
    movz    x16, #0x8000, lsl #48
    dup     v16.2d, x16
    mov     x17, #0
    mov x19, #0
    mov x20, #0
    mov     x21, #0
    mov x22, #0
    mov x23, #0
    mov x24, #0
    mov x25, #0
    movi    v11.16b, #0
    movi v12.16b, #0
    movi v13.16b, #0
    movi v14.16b, #0
    movi v15.16b, #0
    movi    v17.16b, #0
    movi v18.16b, #0
    movi v19.16b, #0
    movi v20.16b, #0
    movi    v21.16b, #0
    movi v22.16b, #0
    movi v23.16b, #0
    movi v24.16b, #0

    bl      L_keccak_f1600_x3_core

    mov     v7.16b, v0.16b
    mov v8.16b, v1.16b
    mov v9.16b, v2.16b
    mov     x7, x0
    mov x8, x1
    mov x9, x2

    ldp     x0,  x1,  [sp, #72]
    ldr     x2,       [sp, #88]
    dup     v0.2d, x0
    dup     v1.2d, x1
    dup     v2.2d, x2

    ldr     x28, [sp, #56]
    ldr     x26, [x28, #40]
    ldr     x27, [x28, #48]
    ld1     {v25.2d, v26.2d}, [x26]
    ld1     {v27.2d, v28.2d}, [x27]
    zip1    v3.2d, v25.2d, v27.2d
    zip2    v4.2d, v25.2d, v27.2d
    zip1    v5.2d, v26.2d, v28.2d
    zip2    v6.2d, v26.2d, v28.2d
    ldr     x26, [x28, #56]
    ldp     x3,  x4,  [x26]
    ldp     x5,  x6,  [x26, #16]

    mov     x10, #0x1F
    dup     v10.2d, x10
    mov     x11, #0
    mov x12, #0
    mov x13, #0
    mov x14, #0
    mov x15, #0
    movz    x16, #0x8000, lsl #48
    dup     v16.2d, x16
    mov     x17, #0
    mov x19, #0
    mov x20, #0
    mov     x21, #0
    mov x22, #0
    mov x23, #0
    mov x24, #0
    mov x25, #0
    movi    v11.16b, #0
    movi v12.16b, #0
    movi v13.16b, #0
    movi v14.16b, #0
    movi v15.16b, #0
    movi    v17.16b, #0
    movi v18.16b, #0
    movi v19.16b, #0
    movi v20.16b, #0
    movi    v21.16b, #0
    movi v22.16b, #0
    movi v23.16b, #0
    movi v24.16b, #0

    bl      L_keccak_f1600_x3_core

    ldr     x28, [sp, #56]
    ldr     x26, [x28, #64]
    ldr     x27, [x28, #72]
    uzp1    v25.2d, v0.2d, v1.2d
    uzp2    v26.2d, v0.2d, v1.2d
    str     q25, [x26]
    str     d2,  [x26, #16]
    str     q26, [x27]
    ext     v27.16b, v2.16b, v2.16b, #8
    str     d27, [x27, #16]

    ldr     x26, [x28, #80]
    stp     x0,  x1,  [x26]
    str     x2,       [x26, #16]

    stp     xzr, xzr, [sp, #0]
    stp     xzr, xzr, [sp, #16]
    stp     xzr, xzr, [sp, #32]
    SCRUB_CALLER_VREGS
    SCRUB_X3_GPRS
    ldp     x29, x30, [sp, #336]
    ldp     d14, d15, [sp, #320]
    ldp     d12, d13, [sp, #304]
    ldp     d10, d11, [sp, #288]
    ldp     d8,  d9,  [sp, #272]
    ldp     x27, x28, [sp, #256]
    ldp     x25, x26, [sp, #240]
    ldp     x23, x24, [sp, #224]
    ldp     x21, x22, [sp, #208]
    ldp     x19, x20, [sp, #192]
    add     sp, sp, #368
    ret

// -----------------------------------------------------------------------------
// void fsus_slh_wots_leaf_x3_arm64(
//     const uint8_t pk_seed[24], const uint8_t sk_seed[24],
//     const uint8_t prf_adrs_base[32], const uint8_t hash_adrs_base[32],
//     uint8_t out_1224[1224])
//   Computes ALL 51 WOTS+ chains (17 x hybrid 3-way) in ONE stack frame!
//   Zero per-triple prologue/epilogue/scrub/adrs-copy overhead!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_slh_wots_leaf_x3_arm64)
SYM(fsus_slh_wots_leaf_x3_arm64):
    sub     sp, sp, #336
    stp     x19, x20, [sp, #176]
    stp     x21, x22, [sp, #192]
    stp     x23, x24, [sp, #208]
    stp     x25, x26, [sp, #224]
    stp     x27, x28, [sp, #240]
    stp     d8,  d9,  [sp, #256]
    stp     d10, d11, [sp, #272]
    stp     d12, d13, [sp, #288]
    stp     d14, d15, [sp, #304]
    stp     x29, x30, [sp, #320]

    str     x4,  [sp, #56]          // out_ptr (advances +72 per triple)
    str     xzr, [sp, #64]          // chain = 0, 3, ..., 48

    // Copy pk_seed[0..23], sk_seed[0..23], prf_adrs[0..23], hash_adrs[0..23] to L1 stack
    ldp     x9,  x10, [x0]
    ldr     x11,      [x0, #16]
    stp     x9,  x10, [sp, #80]
    str     x11,      [sp, #96]

    ldp     x9,  x10, [x1]
    ldr     x11,      [x1, #16]
    stp     x9,  x10, [sp, #104]
    str     x11,      [sp, #120]

    ldp     x9,  x10, [x2]
    ldr     x11,      [x2, #16]
    stp     x9,  x10, [sp, #128]
    str     x11,      [sp, #144]

    ldp     x9,  x10, [x3]
    ldr     x11,      [x3, #16]
    stp     x9,  x10, [sp, #152]
    str     x11,      [sp, #168]

    .p2align 4
L_wleaf_chain_loop:
    // Step 0: PRF(pk_seed, prf_adrs(chain=c,c+1,c+2, hash=0), sk_seed)
    ldp     x0,  x1,  [sp, #80]
    ldr     x2,       [sp, #96]
    dup     v0.2d, x0
    dup     v1.2d, x1
    dup     v2.2d, x2

    ldp     x3,  x4,  [sp, #128]
    ldr     x5,       [sp, #144]
    dup     v3.2d, x3
    dup     v4.2d, x4
    dup     v5.2d, x5

    ldr     x26, [sp, #64]          // c
    add     x27, x26, #1            // c + 1
    add     x28, x26, #2            // c + 2
    lsl     x26, x26, #24
    lsl     x27, x27, #24
    lsl     x6,  x28, #24
    fmov    d6,  x26
    ins     v6.d[1], x27

    ldp     x7,  x8,  [sp, #104]
    ldr     x9,       [sp, #120]
    dup     v7.2d, x7
    dup     v8.2d, x8
    dup     v9.2d, x9

    mov     x10, #0x1F
    dup     v10.2d, x10
    mov     x11, #0
    mov     x12, #0
    mov     x13, #0
    mov     x14, #0
    mov     x15, #0
    movz    x16, #0x8000, lsl #48
    dup     v16.2d, x16
    mov     x17, #0
    mov     x19, #0
    mov     x20, #0
    mov     x21, #0
    mov     x22, #0
    mov     x23, #0
    mov     x24, #0
    mov     x25, #0
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x3_core

    // Steps s = 0..14
    str     xzr, [sp, #72]
    .p2align 4
L_wleaf_step_loop:
    mov     v7.16b, v0.16b
    mov     v8.16b, v1.16b
    mov     v9.16b, v2.16b
    mov     x7, x0
    mov     x8, x1
    mov     x9, x2

    add     x26, sp, #80
    ldp     x0,  x1,  [x26]
    ldr     x2,       [x26, #16]
    ld1r    {v0.2d}, [x26], #8
    ld1r    {v1.2d}, [x26], #8
    ld1r    {v2.2d}, [x26]

    add     x26, sp, #152
    ldp     x3,  x4,  [x26]
    ldr     x5,       [x26, #16]
    ld1r    {v3.2d}, [x26], #8
    ld1r    {v4.2d}, [x26], #8
    ld1r    {v5.2d}, [x26]

    ldr     x26, [sp, #64]          // c
    ldr     x28, [sp, #72]          // s
    lsl     x28, x28, #56           // s << 56
    add     x27, x26, #1
    add     x6,  x26, #2
    orr     x26, x28, x26, lsl #24
    orr     x27, x28, x27, lsl #24
    orr     x6,  x28, x6,  lsl #24
    fmov    d6,  x26
    ins     v6.d[1], x27

    load_sym_addr x26, L_keccak_pad_consts
    ld1r    {v10.2d}, [x26], #8
    ld1r    {v16.2d}, [x26]
    mov     x10, #0x1F
    mov     x11, #0
    mov     x12, #0
    mov     x13, #0
    mov     x14, #0
    mov     x15, #0
    movz    x16, #0x8000, lsl #48
    mov     x17, #0
    mov     x19, #0
    mov     x20, #0
    mov     x21, #0
    mov     x22, #0
    mov     x23, #0
    mov     x24, #0
    mov     x25, #0
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x3_core

    ldr     x26, [sp, #72]
    add     x26, x26, #1
    str     x26, [sp, #72]
    cmp     x26, #15
    b.ne    L_wleaf_step_loop

    // Store 3 consecutive 24-byte chain ends to [out_ptr + 0, +24, +48]
    ldr     x26, [sp, #56]
    uzp1    v25.2d, v0.2d, v1.2d
    uzp2    v26.2d, v0.2d, v1.2d
    str     q25, [x26, #0]
    str     d2,  [x26, #16]
    str     q26, [x26, #24]
    ext     v27.16b, v2.16b, v2.16b, #8
    str     d27, [x26, #40]
    stp     x0,  x1,  [x26, #48]
    str     x2,       [x26, #64]
    add     x26, x26, #72
    str     x26, [sp, #56]

    ldr     x26, [sp, #64]
    add     x26, x26, #3
    str     x26, [sp, #64]
    cmp     x26, #51
    b.ne    L_wleaf_chain_loop

    // Scrub secret scratch + sk_seed copy + all registers ONCE!
    stp     xzr, xzr, [sp, #0]
    str     xzr,      [sp, #16]
    stp     xzr, xzr, [sp, #104]
    str     xzr,      [sp, #120]
    SCRUB_CALLER_VREGS
    SCRUB_X3_GPRS
    ldp     x29, x30, [sp, #320]
    ldp     d14, d15, [sp, #304]
    ldp     d12, d13, [sp, #288]
    ldp     d10, d11, [sp, #272]
    ldp     d8,  d9,  [sp, #256]
    ldp     x27, x28, [sp, #240]
    ldp     x25, x26, [sp, #224]
    ldp     x23, x24, [sp, #208]
    ldp     x21, x22, [sp, #192]
    ldp     x19, x20, [sp, #176]
    add     sp, sp, #336
    ret

// -----------------------------------------------------------------------------
// void fsus_slh_fors_leaves30_x3_arm64(
//     const uint8_t pk_seed[24], const uint8_t sk_seed[24],
//     const uint8_t prf_adrs_base[32], const uint8_t tree_adrs_base[32],
//     uint32_t base_tree_idx, uint8_t out_720[720])
//   Computes 30 consecutive FORS leaves (10 x hybrid 3-way PRF->F) in ONE call!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_slh_fors_leaves30_x3_arm64)
SYM(fsus_slh_fors_leaves30_x3_arm64):
    mov     w6, #10
    .globl SYM(fsus_slh_fors_leaves_x3_arm64)
SYM(fsus_slh_fors_leaves_x3_arm64):
    cbz     w6, L_fleaf_ret
    sub     sp, sp, #336
    stp     x19, x20, [sp, #176]
    stp     x21, x22, [sp, #192]
    stp     x23, x24, [sp, #208]
    stp     x25, x26, [sp, #224]
    stp     x27, x28, [sp, #240]
    stp     d8,  d9,  [sp, #256]
    stp     d10, d11, [sp, #272]
    stp     d12, d13, [sp, #288]
    stp     d14, d15, [sp, #304]
    stp     x29, x30, [sp, #320]

    str     x5, [sp, #56]           // out_ptr
    mov     w4, w4                  // zero-extend base_tree_idx
    str     x4, [sp, #64]           // cur_idx
    mov     w6, w6                  // zero-extend triples
    str     x6, [sp, #72]           // triples_left

    ldp     x9,  x10, [x0]
    ldr     x11,      [x0, #16]
    stp     x9,  x10, [sp, #80]
    str     x11,      [sp, #96]

    ldp     x9,  x10, [x1]
    ldr     x11,      [x1, #16]
    stp     x9,  x10, [sp, #104]
    str     x11,      [sp, #120]

    ldp     x9,  x10, [x2]
    ldr     x11,      [x2, #16]
    stp     x9,  x10, [sp, #128]
    str     x11,      [sp, #144]

    ldp     x9,  x10, [x3]
    ldr     x11,      [x3, #16]
    stp     x9,  x10, [sp, #152]
    str     x11,      [sp, #168]

    .p2align 4
L_fleaf30_loop:
    // Step 0: PRF(pk_seed, prf_adrs(h=0, idx+0/1/2), sk_seed)
    add     x26, sp, #80
    ldp     x0,  x1,  [x26]
    ldr     x2,       [x26, #16]
    ld1r    {v0.2d}, [x26], #8
    ld1r    {v1.2d}, [x26], #8
    ld1r    {v2.2d}, [x26]

    add     x26, sp, #128
    ldp     x3,  x4,  [x26]
    ldr     x5,       [x26, #16]
    ld1r    {v3.2d}, [x26], #8
    ld1r    {v4.2d}, [x26], #8
    ld1r    {v5.2d}, [x26]

    add     x26, sp, #104
    ldp     x7,  x8,  [x26]
    ldr     x9,       [x26, #16]
    ld1r    {v7.2d}, [x26], #8
    ld1r    {v8.2d}, [x26], #8
    ld1r    {v9.2d}, [x26]

    ldr     x26, [sp, #64]
    add     w27, w26, #1
    add     w28, w26, #2
    rev     w26, w26
    rev     w27, w27
    rev     w28, w28
    lsl     x26, x26, #32
    lsl     x27, x27, #32
    lsl     x6,  x28, #32
    fmov    d6,  x26
    ins     v6.d[1], x27

    load_sym_addr x26, L_keccak_pad_consts
    ld1r    {v10.2d}, [x26], #8
    ld1r    {v16.2d}, [x26]
    mov     x10, #0x1F
    mov     x11, #0
    mov     x12, #0
    mov     x13, #0
    mov     x14, #0
    mov     x15, #0
    movz    x16, #0x8000, lsl #48
    mov     x17, #0
    mov     x19, #0
    mov     x20, #0
    mov     x21, #0
    mov     x22, #0
    mov     x23, #0
    mov     x24, #0
    mov     x25, #0
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x3_core

    // Step 1: F(pk_seed, tree_adrs(h=0, idx+0/1/2), sk)
    mov     v7.16b, v0.16b
    mov     v8.16b, v1.16b
    mov     v9.16b, v2.16b
    mov     x7, x0
    mov     x8, x1
    mov     x9, x2

    add     x26, sp, #80
    ldp     x0,  x1,  [x26]
    ldr     x2,       [x26, #16]
    ld1r    {v0.2d}, [x26], #8
    ld1r    {v1.2d}, [x26], #8
    ld1r    {v2.2d}, [x26]

    add     x26, sp, #152
    ldp     x3,  x4,  [x26]
    ldr     x5,       [x26, #16]
    ld1r    {v3.2d}, [x26], #8
    ld1r    {v4.2d}, [x26], #8
    ld1r    {v5.2d}, [x26]

    ldr     x26, [sp, #64]
    add     w27, w26, #1
    add     w28, w26, #2
    rev     w26, w26
    rev     w27, w27
    rev     w28, w28
    lsl     x26, x26, #32
    lsl     x27, x27, #32
    lsl     x6,  x28, #32
    fmov    d6,  x26
    ins     v6.d[1], x27

    load_sym_addr x26, L_keccak_pad_consts
    ld1r    {v10.2d}, [x26], #8
    ld1r    {v16.2d}, [x26]
    mov     x10, #0x1F
    mov     x11, #0
    mov     x12, #0
    mov     x13, #0
    mov     x14, #0
    mov     x15, #0
    movz    x16, #0x8000, lsl #48
    mov     x17, #0
    mov     x19, #0
    mov     x20, #0
    mov     x21, #0
    mov     x22, #0
    mov     x23, #0
    mov     x24, #0
    mov     x25, #0
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x3_core

    ldr     x26, [sp, #56]
    uzp1    v25.2d, v0.2d, v1.2d
    uzp2    v26.2d, v0.2d, v1.2d
    str     q25, [x26, #0]
    str     d2,  [x26, #16]
    str     q26, [x26, #24]
    ext     v27.16b, v2.16b, v2.16b, #8
    str     d27, [x26, #40]
    stp     x0,  x1,  [x26, #48]
    str     x2,       [x26, #64]
    add     x26, x26, #72
    str     x26, [sp, #56]

    ldr     x26, [sp, #64]
    add     x26, x26, #3
    str     x26, [sp, #64]
    ldr     x27, [sp, #72]
    subs    x27, x27, #1
    str     x27, [sp, #72]
    b.ne    L_fleaf30_loop

    stp     xzr, xzr, [sp, #0]
    str     xzr,      [sp, #16]
    stp     xzr, xzr, [sp, #104]
    str     xzr,      [sp, #120]
    SCRUB_CALLER_VREGS
    SCRUB_X3_GPRS
    ldp     x29, x30, [sp, #320]
    ldp     d14, d15, [sp, #304]
    ldp     d12, d13, [sp, #288]
    ldp     d10, d11, [sp, #272]
    ldp     d8,  d9,  [sp, #256]
    ldp     x27, x28, [sp, #240]
    ldp     x25, x26, [sp, #224]
    ldp     x23, x24, [sp, #208]
    ldp     x21, x22, [sp, #192]
    ldp     x19, x20, [sp, #176]
    add     sp, sp, #336
L_fleaf_ret:
    ret

// -----------------------------------------------------------------------------
// void fsus_slh_h_batch_x3_arm64(
//     const uint8_t pk_seed[24], const uint8_t tree_adrs_base[32],
//     uint32_t height, uint32_t base_tree_idx,
//     const uint8_t* pairs_in, uint8_t* out, uint32_t triples)
//   Computes `triples * 3` consecutive Merkle H nodes (public nodes) via hybrid 3-way Keccak!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_slh_h_batch_x3_arm64)
SYM(fsus_slh_h_batch_x3_arm64):
    cbz     w6, L_hbatch3_ret
    sub     sp, sp, #320
    stp     x19, x20, [sp, #160]
    stp     x21, x22, [sp, #176]
    stp     x23, x24, [sp, #192]
    stp     x25, x26, [sp, #208]
    stp     x27, x28, [sp, #224]
    stp     d8,  d9,  [sp, #240]
    stp     d10, d11, [sp, #256]
    stp     d12, d13, [sp, #272]
    stp     d14, d15, [sp, #288]
    stp     x29, x30, [sp, #304]

    str     x4, [sp, #56]           // pairs_in
    str     x5, [sp, #64]           // out
    mov     w3, w3
    str     x3, [sp, #72]           // cur_idx
    rev     w2, w2                  // big-endian height (low 32 bits of word 6)
    str     x2, [sp, #80]           // height_be
    mov     w6, w6
    str     x6, [sp, #88]           // triples_left

    ldp     x9,  x10, [x0]
    ldr     x11,      [x0, #16]
    stp     x9,  x10, [sp, #96]
    str     x11,      [sp, #112]

    ldp     x9,  x10, [x1]
    ldr     x11,      [x1, #16]
    stp     x9,  x10, [sp, #120]
    str     x11,      [sp, #136]

    .p2align 4
L_hbatch3_loop:
    add     x26, sp, #96
    ldp     x0,  x1,  [x26]
    ldr     x2,       [x26, #16]
    ld1r    {v0.2d}, [x26], #8
    ld1r    {v1.2d}, [x26], #8
    ld1r    {v2.2d}, [x26]

    add     x26, sp, #120
    ldp     x3,  x4,  [x26]
    ldr     x5,       [x26, #16]
    ld1r    {v3.2d}, [x26], #8
    ld1r    {v4.2d}, [x26], #8
    ld1r    {v5.2d}, [x26]

    ldr     x26, [sp, #72]          // cur_idx
    ldr     x14, [sp, #80]          // height_be
    add     w27, w26, #1
    add     w28, w26, #2
    rev     w26, w26
    rev     w27, w27
    rev     w28, w28
    orr     x26, x14, x26, lsl #32
    orr     x27, x14, x27, lsl #32
    orr     x6,  x14, x28, lsl #32
    fmov    d6,  x26
    ins     v6.d[1], x27

    // Load 3 pairs (L0, R0, L1, R1, L2, R2) = 144 bytes from [pairs_in]
    ldr     x26, [sp, #56]
    // L0=[0..23], L1=[48..71] -> v7..v9
    ldp     d25, d26, [x26, #0]
    ldr     d27,      [x26, #16]
    ldp     d28, d29, [x26, #48]
    ldr     d30,      [x26, #64]
    zip1    v7.2d,  v25.2d, v28.2d
    zip1    v8.2d,  v26.2d, v29.2d
    zip1    v9.2d,  v27.2d, v30.2d
    // R0=[24..47], R1=[72..95] -> v10..v12
    ldp     d25, d26, [x26, #24]
    ldr     d27,      [x26, #40]
    ldp     d28, d29, [x26, #72]
    ldr     d30,      [x26, #88]
    zip1    v10.2d, v25.2d, v28.2d
    zip1    v11.2d, v26.2d, v29.2d
    zip1    v12.2d, v27.2d, v30.2d
    // L2=[96..119] -> x7..x9, R2=[120..143] -> x10..x12
    ldp     x7,  x8,  [x26, #96]
    ldp     x9,  x10, [x26, #112]
    ldp     x11, x12, [x26, #128]
    add     x26, x26, #144
    str     x26, [sp, #56]

    load_sym_addr x26, L_keccak_pad_consts
    ld1r    {v13.2d}, [x26], #8
    ld1r    {v16.2d}, [x26]
    mov     x13, #0x1F
    mov     x14, #0
    mov     x15, #0
    movz    x16, #0x8000, lsl #48
    mov     x17, #0
    mov     x19, #0
    mov     x20, #0
    mov     x21, #0
    mov     x22, #0
    mov     x23, #0
    mov     x24, #0
    mov     x25, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x3_core

    ldr     x26, [sp, #64]
    uzp1    v25.2d, v0.2d, v1.2d
    uzp2    v26.2d, v0.2d, v1.2d
    str     q25, [x26, #0]
    str     d2,  [x26, #16]
    str     q26, [x26, #24]
    ext     v27.16b, v2.16b, v2.16b, #8
    str     d27, [x26, #40]
    stp     x0,  x1,  [x26, #48]
    str     x2,       [x26, #64]
    add     x26, x26, #72
    str     x26, [sp, #64]

    ldr     x26, [sp, #72]
    add     x26, x26, #3
    str     x26, [sp, #72]
    ldr     x27, [sp, #88]
    subs    x27, x27, #1
    str     x27, [sp, #88]
    b.ne    L_hbatch3_loop

    ldp     x29, x30, [sp, #304]
    ldp     d14, d15, [sp, #288]
    ldp     d12, d13, [sp, #272]
    ldp     d10, d11, [sp, #256]
    ldp     d8,  d9,  [sp, #240]
    ldp     x27, x28, [sp, #224]
    ldp     x25, x26, [sp, #208]
    ldp     x23, x24, [sp, #192]
    ldp     x21, x22, [sp, #176]
    ldp     x19, x20, [sp, #160]
    add     sp, sp, #320
L_hbatch3_ret:
    ret

// -----------------------------------------------------------------------------
// void fsus_shake128_x3_nblocks_arm64(const Shake128X3Args* args)
//   Hybrid 3-way register-resident SHAKE128(rho || lo(ij) || hi(ij)) squeezing
//   nblocks*168 bytes per lane (2 NEON FEAT_SHA3 + 1 Scalar GPR concurrent).
//   Exact multiple for ML-KEM-768 (3x3 = 9 = 3x3) and ML-DSA-65 (6x5 = 30 = 10x3).
//   Shake128X3Args layout:
//     +0: rho, +8: out0, +16: out1, +24: out2, +32: st2_out, +40: st1_out,
//     +48: ij0(u32), +52: ij1(u32), +56: ij2(u32), +60: nblocks(u32)
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_shake128_x3_nblocks_arm64)
SYM(fsus_shake128_x3_nblocks_arm64):
    ldr     w9, [x0, #60]
    cbz     w9, L_shk128x3_ret

    sub     sp, sp, #272
    stp     x19, x20, [sp, #96]
    stp     x21, x22, [sp, #112]
    stp     x23, x24, [sp, #128]
    stp     x25, x26, [sp, #144]
    stp     x27, x28, [sp, #160]
    stp     d8,  d9,  [sp, #176]
    stp     d10, d11, [sp, #192]
    stp     d12, d13, [sp, #208]
    stp     d14, d15, [sp, #224]
    stp     x29, x30, [sp, #240]

    str     x0, [sp, #56]
    mov     x28, x0
    str     x9, [sp, #88]

    ldr     x26, [x28, #8]
    ldr     x27, [x28, #16]
    str     x26, [sp, #64]
    str     x27, [sp, #72]
    ldr     x26, [x28, #24]
    str     x26, [sp, #80]

    ldr     x26, [x28, #0]
    ldp     x0,  x1,  [x26]
    ldp     x2,  x3,  [x26, #16]
    dup     v0.2d, x0
    dup     v1.2d, x1
    dup     v2.2d, x2
    dup     v3.2d, x3

    ldr     w26, [x28, #48]
    ldr     w27, [x28, #52]
    ldr     w4,  [x28, #56]
    and     x26, x26, #0xFFFF
    and     x27, x27, #0xFFFF
    and     x4,  x4,  #0xFFFF
    movz    w11, #0x001F, lsl #16
    orr     x26, x26, x11
    orr     x27, x27, x11
    orr     x4,  x4,  x11
    fmov    d4,  x26
    ins     v4.d[1], x27

    mov     x5,  #0
    mov     x6,  #0
    mov     x7,  #0
    mov     x8,  #0
    mov     x9,  #0
    mov     x10, #0
    mov     x11, #0
    mov     x12, #0
    mov     x13, #0
    mov     x14, #0
    mov     x15, #0
    mov     x16, #0
    mov     x17, #0
    mov     x19, #0
    mov     x20, #0
    movz    x21, #0x8000, lsl #48
    mov     x22, #0
    mov     x23, #0
    mov     x24, #0
    mov     x25, #0

    movi    v5.16b,  #0
    movi    v6.16b,  #0
    movi    v7.16b,  #0
    movi    v8.16b,  #0
    movi    v9.16b,  #0
    movi    v10.16b, #0
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movi    v16.16b, #0
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    dup     v20.2d,  x21
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    .p2align 4
L_shk128x3_blk:
    bl      L_keccak_f1600_x3_core
    ldr     x26, [sp, #64]
    ldr     x27, [sp, #72]
    ldr     x28, [sp, #80]
    STORE_X2_PAIR v0,  v1,  x26, x27
    STORE_X2_PAIR v2,  v3,  x26, x27
    STORE_X2_PAIR v4,  v5,  x26, x27
    STORE_X2_PAIR v6,  v7,  x26, x27
    STORE_X2_PAIR v8,  v9,  x26, x27
    STORE_X2_PAIR v10, v11, x26, x27
    STORE_X2_PAIR v12, v13, x26, x27
    STORE_X2_PAIR v14, v15, x26, x27
    STORE_X2_PAIR v16, v17, x26, x27
    STORE_X2_PAIR v18, v19, x26, x27
    str     d20, [x26], #8
    ext     v25.16b, v20.16b, v20.16b, #8
    str     d25, [x27], #8
    stp     x0,  x1,  [x28, #0]
    stp     x2,  x3,  [x28, #16]
    stp     x4,  x5,  [x28, #32]
    stp     x6,  x7,  [x28, #48]
    stp     x8,  x9,  [x28, #64]
    stp     x10, x11, [x28, #80]
    stp     x12, x13, [x28, #96]
    stp     x14, x15, [x28, #112]
    stp     x16, x17, [x28, #128]
    stp     x19, x20, [x28, #144]
    str     x21,      [x28, #160]
    add     x28, x28, #168
    str     x26, [sp, #64]
    str     x27, [sp, #72]
    str     x28, [sp, #80]
    ldr     x26, [sp, #88]
    subs    x26, x26, #1
    str     x26, [sp, #88]
    b.ne    L_shk128x3_blk

    ldr     x28, [sp, #56]
    ldr     x26, [x28, #32]
    cbz     x26, L_shk128x3_st1
    st1     {v0.2d,  v1.2d,  v2.2d,  v3.2d},  [x26], #64
    st1     {v4.2d,  v5.2d,  v6.2d,  v7.2d},  [x26], #64
    st1     {v8.2d,  v9.2d,  v10.2d, v11.2d}, [x26], #64
    st1     {v12.2d, v13.2d, v14.2d, v15.2d}, [x26], #64
    st1     {v16.2d, v17.2d, v18.2d, v19.2d}, [x26], #64
    st1     {v20.2d, v21.2d, v22.2d, v23.2d}, [x26], #64
    st1     {v24.2d}, [x26]

L_shk128x3_st1:
    ldr     x26, [x28, #40]
    cbz     x26, L_shk128x3_done
    stp     x0,  x1,  [x26, #0]
    stp     x2,  x3,  [x26, #16]
    stp     x4,  x5,  [x26, #32]
    stp     x6,  x7,  [x26, #48]
    stp     x8,  x9,  [x26, #64]
    stp     x10, x11, [x26, #80]
    stp     x12, x13, [x26, #96]
    stp     x14, x15, [x26, #112]
    stp     x16, x17, [x26, #128]
    stp     x19, x20, [x26, #144]
    stp     x21, x22, [x26, #160]
    stp     x23, x24, [x26, #176]
    str     x25,      [x26, #192]

L_shk128x3_done:
    ldp     x29, x30, [sp, #240]
    ldp     d14, d15, [sp, #224]
    ldp     d12, d13, [sp, #208]
    ldp     d10, d11, [sp, #192]
    ldp     d8,  d9,  [sp, #176]
    ldp     x27, x28, [sp, #160]
    ldp     x25, x26, [sp, #144]
    ldp     x23, x24, [sp, #128]
    ldp     x21, x22, [sp, #112]
    ldp     x19, x20, [sp, #96]
    add     sp, sp, #272
L_shk128x3_ret:
    ret

// -----------------------------------------------------------------------------
// void fsus_slh_wots_steps_x3_pub_arm64(const SlhWotsSteps3Args* args)
//   Hybrid 3-way public WOTS+ chain advancer (SLH-DSA-SHAKE-192s Verify).
//   SlhWotsSteps3Args layout:
//     +0: pk_seed, +8: adrs0, +16: adrs1, +24: adrs2,
//     +32: val0, +40: val1, +48: val2,
//     +56: start0(u32), +60: start1(u32), +64: start2(u32), +68: steps(u32)
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_slh_wots_steps_x3_pub_arm64)
SYM(fsus_slh_wots_steps_x3_pub_arm64):
    ldr     w9, [x0, #68]
    cbz     w9, L_wsteps3_ret

    sub     sp, sp, #384
    stp     x19, x20, [sp, #224]
    stp     x21, x22, [sp, #240]
    stp     x23, x24, [sp, #256]
    stp     x25, x26, [sp, #272]
    stp     x27, x28, [sp, #288]
    stp     d8,  d9,  [sp, #304]
    stp     d10, d11, [sp, #320]
    stp     d12, d13, [sp, #336]
    stp     d14, d15, [sp, #352]
    stp     x29, x30, [sp, #368]

    str     x0, [sp, #56]
    mov     x28, x0
    str     x9, [sp, #64]

    // Cache pk_seed (24B) onto [sp, #72..95]
    ldr     x26, [x28, #0]
    ldp     x0,  x1,  [x26]
    ldr     x2,       [x26, #16]
    stp     x0,  x1,  [sp, #72]
    str     x2,       [sp, #88]

    // Pre-zip adrs0/adrs1 onto [sp, #96..159] and cache adrs2 onto [sp, #160..191]
    ldr     x26, [x28, #8]
    ldr     x27, [x28, #16]
    ld1     {v25.2d, v26.2d}, [x26]
    ld1     {v27.2d, v28.2d}, [x27]
    zip1    v3.2d, v25.2d, v27.2d
    zip2    v4.2d, v25.2d, v27.2d
    zip1    v5.2d, v26.2d, v28.2d
    zip2    v6.2d, v26.2d, v28.2d
    stp     q3, q4, [sp, #96]
    stp     q5, q6, [sp, #128]
    ldr     x26, [x28, #24]
    ldp     x3,  x4,  [x26]
    ldp     x5,  x6,  [x26, #16]
    stp     x3,  x4,  [sp, #160]
    stp     x5,  x6,  [sp, #176]

    // Cache start0, start1, start2 onto [sp, #192..208]
    ldr     w26, [x28, #56]
    ldr     w27, [x28, #60]
    ldr     w9,  [x28, #64]
    str     x26, [sp, #192]
    str     x27, [sp, #200]
    str     x9,  [sp, #208]

    // Load initial val0, val1 -> v0..v2 and val2 -> x0..x2
    ldr     x26, [x28, #32]
    ldr     x27, [x28, #40]
    ldp     d25, d26, [x26]
    ldr     d27,      [x26, #16]
    ldp     d28, d29, [x27]
    ldr     d30,      [x27, #16]
    zip1    v0.2d, v25.2d, v28.2d
    zip1    v1.2d, v26.2d, v29.2d
    zip1    v2.2d, v27.2d, v30.2d
    ldr     x26, [x28, #48]
    ldp     x0,  x1,  [x26]
    ldr     x2,       [x26, #16]

    .p2align 4
L_wsteps3_loop:
    mov     v7.16b, v0.16b
    mov     v8.16b, v1.16b
    mov     v9.16b, v2.16b
    mov     x7,  x0
    mov     x8,  x1
    mov     x9,  x2

    ldp     x0,  x1,  [sp, #72]
    ldr     x2,       [sp, #88]
    dup     v0.2d, x0
    dup     v1.2d, x1
    dup     v2.2d, x2

    ldp     q3, q4, [sp, #96]
    ldp     q5, q6, [sp, #128]
    ldp     x3, x4, [sp, #160]
    ldp     x5, x6, [sp, #176]

    ldr     x26, [sp, #192]
    ldr     x27, [sp, #200]
    ldr     x28, [sp, #208]
    lsl     x10, x26, #56
    lsl     x11, x27, #56
    fmov    d29, x10
    ins     v29.d[1], x11
    orr     v6.16b, v6.16b, v29.16b
    orr     x6, x6, x28, lsl #56
    add     x26, x26, #1
    add     x27, x27, #1
    add     x28, x28, #1
    str     x26, [sp, #192]
    str     x27, [sp, #200]
    str     x28, [sp, #208]

    mov     x10, #0x1F
    dup     v10.2d, x10
    mov     x11, #0
    mov     x12, #0
    mov     x13, #0
    mov     x14, #0
    mov     x15, #0
    movz    x16, #0x8000, lsl #48
    dup     v16.2d, x16
    mov     x17, #0
    mov     x19, #0
    mov     x20, #0
    mov     x21, #0
    mov     x22, #0
    mov     x23, #0
    mov     x24, #0
    mov     x25, #0
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x3_core

    ldr     x26, [sp, #64]
    subs    x26, x26, #1
    str     x26, [sp, #64]
    b.ne    L_wsteps3_loop

    ldr     x28, [sp, #56]
    ldr     x26, [x28, #32]
    ldr     x27, [x28, #40]
    uzp1    v25.2d, v0.2d, v1.2d
    uzp2    v26.2d, v0.2d, v1.2d
    str     q25, [x26]
    str     d2,  [x26, #16]
    str     q26, [x27]
    ext     v27.16b, v2.16b, v2.16b, #8
    str     d27, [x27, #16]
    ldr     x26, [x28, #48]
    stp     x0,  x1,  [x26]
    str     x2,       [x26, #16]

    ldp     x29, x30, [sp, #368]
    ldp     d14, d15, [sp, #352]
    ldp     d12, d13, [sp, #336]
    ldp     d10, d11, [sp, #320]
    ldp     d8,  d9,  [sp, #304]
    ldp     x27, x28, [sp, #288]
    ldp     x25, x26, [sp, #272]
    ldp     x23, x24, [sp, #256]
    ldp     x21, x22, [sp, #240]
    ldp     x19, x20, [sp, #224]
    add     sp, sp, #384
L_wsteps3_ret:
    ret


// =============================================================================
// Phase 12: New 3-Way Hybrid & Single-Frame Register-Resident Keccak Kernels
//   1. fsus_shake256_x3_mask640_arm64  (ML-DSA-65 3-way CT ExpandMask, full scrub)
//   2. fsus_slh_fors_auth_x3_arm64     (SLH-DSA-192s 3-way FORS Verify: F + 14*H)
//   3. fsus_slh_tl_wots_x1_arm64       (SLH-DSA-192s 1-way WOTS+ T_len, 10 perms)
//   4. fsus_shake256_832_to_48_arm64   (ML-DSA-65 c_tilde = SHAKE256(832 B, 48 B))
//   5. fsus_shake256_48_to_136_arm64   (ML-DSA-65 SampleInBall first 136 B block)
// =============================================================================

// -----------------------------------------------------------------------------
// void fsus_shake256_x3_mask640_arm64(const DsaMask640X3Args* args)
//   DsaMask640X3Args: +0:rho_pp, +8:out0, +16:out1, +24:out2, +32:k0(u32), +36:k1(u32), +40:k2(u32)
//   Strictly constant-time; scrubs all registers & secret stack slots on exit!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_shake256_x3_mask640_arm64)
SYM(fsus_shake256_x3_mask640_arm64):
    sub     sp, sp, #256
    stp     x19, x20, [sp, #96]
    stp     x21, x22, [sp, #112]
    stp     x23, x24, [sp, #128]
    stp     x25, x26, [sp, #144]
    stp     x27, x28, [sp, #160]
    stp     d8,  d9,  [sp, #176]
    stp     d10, d11, [sp, #192]
    stp     d12, d13, [sp, #208]
    stp     d14, d15, [sp, #224]
    stp     x29, x30, [sp, #240]

    mov     x28, x0
    ldr     x26, [x28, #8]
    ldr     x27, [x28, #16]
    stp     x26, x27, [sp, #56]         // #56=out0, #64=out1
    ldr     x26, [x28, #24]
    mov     x27, #4
    stp     x26, x27, [sp, #72]         // #72=out2, #80=blk_cnt (4 full 136B blocks)

    // Load rho_pp[0..63] into x0..x7 AND v0..v7 (via ld1r, zero GPR->SIMD stall!)
    ldr     x26, [x28, #0]
    ldp     x0,  x1,  [x26, #0]
    ldp     x2,  x3,  [x26, #16]
    ldp     x4,  x5,  [x26, #32]
    ldp     x6,  x7,  [x26, #48]
    ld1r    {v0.2d}, [x26], #8
    ld1r    {v1.2d}, [x26], #8
    ld1r    {v2.2d}, [x26], #8
    ld1r    {v3.2d}, [x26], #8
    ld1r    {v4.2d}, [x26], #8
    ld1r    {v5.2d}, [x26], #8
    ld1r    {v6.2d}, [x26], #8
    ld1r    {v7.2d}, [x26]

    // Word 8: (kappa & 0xFFFF) | (0x1F << 16)
    ldr     w26, [x28, #32]
    ldr     w27, [x28, #36]
    ldr     w8,  [x28, #40]
    and     x26, x26, #0xFFFF
    and     x27, x27, #0xFFFF
    and     x8,  x8,  #0xFFFF
    movz    w11, #0x001F, lsl #16
    orr     x26, x26, x11
    orr     x27, x27, x11
    orr     x8,  x8,  x11
    fmov    d8,  x26
    ins     v8.d[1], x27

    load_sym_addr x26, L_keccak_pad_consts
    ldr     x16, [x26, #8]
    add     x26, x26, #8
    ld1r    {v16.2d}, [x26]
    mov     x9,  #0
    mov     x10, #0
    mov     x11, #0
    mov     x12, #0
    mov     x13, #0
    mov     x14, #0
    mov     x15, #0
    mov     x17, #0
    mov     x19, #0
    mov     x20, #0
    mov     x21, #0
    mov     x22, #0
    mov     x23, #0
    mov     x24, #0
    mov     x25, #0
    movi    v9.16b,  #0
    movi    v10.16b, #0
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    .p2align 4
L_m640x3_blk:
    bl      L_keccak_f1600_x3_core
    ldp     x26, x27, [sp, #56]
    ldr     x28, [sp, #72]
    STORE_X2_PAIR v0,  v1,  x26, x27
    STORE_X2_PAIR v2,  v3,  x26, x27
    STORE_X2_PAIR v4,  v5,  x26, x27
    STORE_X2_PAIR v6,  v7,  x26, x27
    STORE_X2_PAIR v8,  v9,  x26, x27
    STORE_X2_PAIR v10, v11, x26, x27
    STORE_X2_PAIR v12, v13, x26, x27
    STORE_X2_PAIR v14, v15, x26, x27
    str     d16, [x26], #8
    ext     v25.16b, v16.16b, v16.16b, #8
    str     d25, [x27], #8
    stp     x0,  x1,  [x28, #0]
    stp     x2,  x3,  [x28, #16]
    stp     x4,  x5,  [x28, #32]
    stp     x6,  x7,  [x28, #48]
    stp     x8,  x9,  [x28, #64]
    stp     x10, x11, [x28, #80]
    stp     x12, x13, [x28, #96]
    stp     x14, x15, [x28, #112]
    str     x16,      [x28, #128]
    add     x28, x28, #136
    stp     x26, x27, [sp, #56]
    str     x28, [sp, #72]
    ldr     x26, [sp, #80]
    subs    x26, x26, #1
    str     x26, [sp, #80]
    b.ne    L_m640x3_blk

    // Final 5th perm: store 96 bytes (12 words) per lane -> 4*136 + 96 = 640 B!
    bl      L_keccak_f1600_x3_core
    ldp     x26, x27, [sp, #56]
    ldr     x28, [sp, #72]
    STORE_X2_PAIR v0,  v1,  x26, x27
    STORE_X2_PAIR v2,  v3,  x26, x27
    STORE_X2_PAIR v4,  v5,  x26, x27
    STORE_X2_PAIR v6,  v7,  x26, x27
    STORE_X2_PAIR v8,  v9,  x26, x27
    STORE_X2_PAIR v10, v11, x26, x27
    stp     x0,  x1,  [x28, #0]
    stp     x2,  x3,  [x28, #16]
    stp     x4,  x5,  [x28, #32]
    stp     x6,  x7,  [x28, #48]
    stp     x8,  x9,  [x28, #64]
    stp     x10, x11, [x28, #80]

    // Strictly scrub all secret register & stack state!
    stp     xzr, xzr, [sp, #0]
    SCRUB_CALLER_VREGS
    SCRUB_X3_GPRS
    ldp     x29, x30, [sp, #240]
    ldp     d14, d15, [sp, #224]
    ldp     d12, d13, [sp, #208]
    ldp     d10, d11, [sp, #192]
    ldp     d8,  d9,  [sp, #176]
    ldp     x27, x28, [sp, #160]
    ldp     x25, x26, [sp, #144]
    ldp     x23, x24, [sp, #128]
    ldp     x21, x22, [sp, #112]
    ldp     x19, x20, [sp, #96]
    add     sp, sp, #256
    ret

// -----------------------------------------------------------------------------
// void fsus_slh_fors_auth_x3_arm64(const SlhForsAuth3Args* args)
//   Public-verify 3-way hybrid FORS authentication (F + 14*H for 3 trees in ONE frame!).
//   SlhForsAuth3Args:
//     +0:pk_seed, +8:tree_adrs, +16:sig0, +24:sig1, +32:sig2,
//     +40:out0, +48:out1, +56:out2, +64:idx0(u32), +68:idx1(u32), +72:idx2(u32)
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_slh_fors_auth_x3_arm64)
SYM(fsus_slh_fors_auth_x3_arm64):
    sub     sp, sp, #336
    stp     x19, x20, [sp, #176]
    stp     x21, x22, [sp, #192]
    stp     x23, x24, [sp, #208]
    stp     x25, x26, [sp, #224]
    stp     x27, x28, [sp, #240]
    stp     d8,  d9,  [sp, #256]
    stp     d10, d11, [sp, #272]
    stp     d12, d13, [sp, #288]
    stp     d14, d15, [sp, #304]
    stp     x29, x30, [sp, #320]

    str     x0, [sp, #56]               // args
    mov     x28, x0

    // Cache pk_seed (#64..#87) & tree_adrs[0..23] (#88..#111)
    ldr     x26, [x28, #0]
    ldp     x0,  x1,  [x26]
    ldr     x2,       [x26, #16]
    stp     x0,  x1,  [sp, #64]
    str     x2,       [sp, #80]

    ldr     x26, [x28, #8]
    ldp     x3,  x4,  [x26]
    ldr     x5,       [x26, #16]
    stp     x3,  x4,  [sp, #88]
    str     x5,       [sp, #104]

    // Save auth0/1/2 = sig0/1/2 + 24 (#112, #120, #128) & idx0/1/2 (#136, #144, #152)
    ldr     x10, [x28, #16]             // sig0
    ldr     x11, [x28, #24]             // sig1
    ldr     x12, [x28, #32]             // sig2
    add     x13, x10, #24
    add     x14, x11, #24
    add     x15, x12, #24
    stp     x13, x14, [sp, #112]
    str     x15,      [sp, #128]

    ldr     w26, [x28, #64]             // idx0
    ldr     w27, [x28, #68]             // idx1
    ldr     w13, [x28, #72]             // idx2
    stp     x26, x27, [sp, #136]
    str     x13,      [sp, #152]

    // Step 0: F(pk_seed, adrs(h=0, idx0/1/2), sig0/1/2[0..23])
    add     x14, sp, #64
    ld1r    {v0.2d}, [x14], #8
    ld1r    {v1.2d}, [x14], #8
    ld1r    {v2.2d}, [x14]
    add     x14, sp, #88
    ld1r    {v3.2d}, [x14], #8
    ld1r    {v4.2d}, [x14], #8
    ld1r    {v5.2d}, [x14]

    rev     w26, w26
    rev     w27, w27
    rev     w13, w13
    lsl     x26, x26, #32
    lsl     x27, x27, #32
    lsl     x6,  x13, #32
    fmov    d6,  x26
    ins     v6.d[1], x27

    // Load sig0, sig1 -> v7..v9; sig2 -> x7..x9
    ldp     d25, d26, [x10]
    ldr     d27,      [x10, #16]
    ldp     d28, d29, [x11]
    ldr     d30,      [x11, #16]
    zip1    v7.2d,  v25.2d, v28.2d
    zip1    v8.2d,  v26.2d, v29.2d
    zip1    v9.2d,  v27.2d, v30.2d
    ldp     x7,  x8,  [x12]
    ldr     x9,       [x12, #16]

    load_sym_addr x26, L_keccak_pad_consts
    ld1r    {v10.2d}, [x26], #8
    ld1r    {v16.2d}, [x26]
    mov     x10, #0x1F
    mov     x11, #0
    mov     x12, #0
    mov     x13, #0
    mov     x14, #0
    mov     x15, #0
    movz    x16, #0x8000, lsl #48
    mov     x17, #0
    mov     x19, #0
    mov     x20, #0
    mov     x21, #0
    mov     x22, #0
    mov     x23, #0
    mov     x24, #0
    mov     x25, #0
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x3_core

    // Steps h = 1..14
    mov     x26, #1
    str     x26, [sp, #160]             // height = 1
    .p2align 4
L_fors_auth3_loop:
    // Load auth0, auth1, auth2 and advance pointers by +24
    ldp     x10, x11, [sp, #112]
    ldr     x12,      [sp, #128]
    ldp     d25, d26, [x10]
    ldr     d27,      [x10, #16]
    add     x10, x10, #24
    ldp     d28, d29, [x11]
    ldr     d30,      [x11, #16]
    add     x11, x11, #24
    zip1    v25.2d, v25.2d, v28.2d
    zip1    v26.2d, v26.2d, v29.2d
    zip1    v27.2d, v27.2d, v30.2d
    ldp     x13, x14, [x12]
    ldr     x15,      [x12, #16]
    add     x12, x12, #24
    stp     x10, x11, [sp, #112]
    str     x12,      [sp, #128]

    // Branchless left/right select for NEON lanes 0,1 (bsl) and Scalar lane 2 (csel)
    ldp     x26, x27, [sp, #136]        // idx0, idx1
    ldr     x28,      [sp, #152]        // idx2
    tst     w26, #1
    csetm   x10, ne
    tst     w27, #1
    csetm   x11, ne
    fmov    d28, x10
    ins     v28.d[1], x11

    mov     v7.16b,  v28.16b
    mov     v8.16b,  v28.16b
    mov     v9.16b,  v28.16b
    bsl     v7.16b,  v25.16b, v0.16b
    bsl     v8.16b,  v26.16b, v1.16b
    bsl     v9.16b,  v27.16b, v2.16b
    mov     v10.16b, v28.16b
    mov     v11.16b, v28.16b
    mov     v12.16b, v28.16b
    bsl     v10.16b, v0.16b,  v25.16b
    bsl     v11.16b, v1.16b,  v26.16b
    bsl     v12.16b, v2.16b,  v27.16b

    tst     w28, #1
    csel    x7,  x13, x0,  ne
    csel    x8,  x14, x1,  ne
    csel    x9,  x15, x2,  ne
    csel    x10, x0,  x13, ne
    csel    x11, x1,  x14, ne
    csel    x12, x2,  x15, ne

    lsr     w26, w26, #1
    lsr     w27, w27, #1
    lsr     w28, w28, #1
    stp     x26, x27, [sp, #136]
    str     x28,      [sp, #152]

    // Reload pk_seed & tree_adrs[0..23] via ld1r
    add     x14, sp, #64
    ldp     x0,  x1,  [x14]
    ldr     x2,       [x14, #16]
    ld1r    {v0.2d}, [x14], #8
    ld1r    {v1.2d}, [x14], #8
    ld1r    {v2.2d}, [x14]
    add     x14, sp, #88
    ldp     x3,  x4,  [x14]
    ldr     x5,       [x14, #16]
    ld1r    {v3.2d}, [x14], #8
    ld1r    {v4.2d}, [x14], #8
    ld1r    {v5.2d}, [x14]

    ldr     x14, [sp, #160]             // height
    rev     w14, w14
    rev     w26, w26
    rev     w27, w27
    rev     w28, w28
    orr     x26, x14, x26, lsl #32
    orr     x27, x14, x27, lsl #32
    orr     x6,  x14, x28, lsl #32
    fmov    d6,  x26
    ins     v6.d[1], x27

    load_sym_addr x26, L_keccak_pad_consts
    ld1r    {v13.2d}, [x26], #8
    ld1r    {v16.2d}, [x26]
    mov     x13, #0x1F
    mov     x14, #0
    mov     x15, #0
    movz    x16, #0x8000, lsl #48
    mov     x17, #0
    mov     x19, #0
    mov     x20, #0
    mov     x21, #0
    mov     x22, #0
    mov     x23, #0
    mov     x24, #0
    mov     x25, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x3_core

    ldr     x26, [sp, #160]
    add     x26, x26, #1
    str     x26, [sp, #160]
    cmp     x26, #15
    b.ne    L_fors_auth3_loop

    ldr     x28, [sp, #56]
    ldr     x26, [x28, #40]             // out0
    ldr     x27, [x28, #48]             // out1
    uzp1    v25.2d, v0.2d, v1.2d
    uzp2    v26.2d, v0.2d, v1.2d
    str     q25, [x26]
    str     d2,  [x26, #16]
    str     q26, [x27]
    ext     v27.16b, v2.16b, v2.16b, #8
    str     d27, [x27, #16]
    ldr     x26, [x28, #56]             // out2
    stp     x0,  x1,  [x26]
    str     x2,       [x26, #16]

    ldp     x29, x30, [sp, #320]
    ldp     d14, d15, [sp, #304]
    ldp     d12, d13, [sp, #288]
    ldp     d10, d11, [sp, #272]
    ldp     d8,  d9,  [sp, #256]
    ldp     x27, x28, [sp, #240]
    ldp     x25, x26, [sp, #224]
    ldp     x23, x24, [sp, #208]
    ldp     x21, x22, [sp, #192]
    ldp     x19, x20, [sp, #176]
    add     sp, sp, #336
    ret

// -----------------------------------------------------------------------------
// void fsus_slh_tl_wots_x1_arm64(
//     const uint8_t pk_seed[24], const uint8_t adrs[32],
//     const uint8_t ml[1224], uint8_t out[24])
//   Single-frame register-resident 1-way WOTS+ T_len (1280 B = 9*136 + 56, 10 perms).
// -----------------------------------------------------------------------------
.macro ABSORB_X1_PAIR va, vb, ptr
    ldp     d25, d26, [\ptr], #16
    eor     \va\().8b, \va\().8b, v25.8b
    eor     \vb\().8b, \vb\().8b, v26.8b
.endm

    .p2align 4
    .globl SYM(fsus_slh_tl_wots_x1_arm64)
SYM(fsus_slh_tl_wots_x1_arm64):
    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    mov     x8, x1                      // adrs (L_keccak_f1600_x1_core clobbers x1, w15)
    // Block 0: pk_seed[0..2] + adrs[3..6] + ml[0..9] (80 B)
    ldp     d0,  d1,  [x0, #0]
    ldr     d2,       [x0, #16]
    ldp     d3,  d4,  [x8, #0]
    ldp     d5,  d6,  [x8, #16]
    ldp     d7,  d8,  [x2], #16
    ldp     d9,  d10, [x2], #16
    ldp     d11, d12, [x2], #16
    ldp     d13, d14, [x2], #16
    ldp     d15, d16, [x2], #16
    movi    v17.8b, #0
    movi    v18.8b, #0
    movi    v19.8b, #0
    movi    v20.8b, #0
    movi    v21.8b, #0
    movi    v22.8b, #0
    movi    v23.8b, #0
    movi    v24.8b, #0
    bl      L_keccak_f1600_x1_core

    // Blocks 1..8 (8 x 136 B = 1088 B)
    mov     w9, #8
    .p2align 4
L_tl_wots1_loop:
    ABSORB_X1_PAIR v0,  v1,  x2
    ABSORB_X1_PAIR v2,  v3,  x2
    ABSORB_X1_PAIR v4,  v5,  x2
    ABSORB_X1_PAIR v6,  v7,  x2
    ABSORB_X1_PAIR v8,  v9,  x2
    ABSORB_X1_PAIR v10, v11, x2
    ABSORB_X1_PAIR v12, v13, x2
    ABSORB_X1_PAIR v14, v15, x2
    ldr     d25, [x2], #8
    eor     v16.8b, v16.8b, v25.8b
    bl      L_keccak_f1600_x1_core
    subs    w9, w9, #1
    b.ne    L_tl_wots1_loop

    // Block 9 (tail 56 B = 7 words + 0x1F at word 7 + 0x80<<56 at word 16)
    ABSORB_X1_PAIR v0, v1, x2
    ABSORB_X1_PAIR v2, v3, x2
    ABSORB_X1_PAIR v4, v5, x2
    ldr     d25, [x2], #8
    eor     v6.8b, v6.8b, v25.8b
    load_sym_addr x9, L_keccak_pad_consts
    ldp     d25, d26, [x9]
    eor     v7.8b,  v7.8b,  v25.8b
    eor     v16.8b, v16.8b, v26.8b
    bl      L_keccak_f1600_x1_core

    stp     d0, d1, [x3, #0]
    str     d2,     [x3, #16]

    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
    ret

// -----------------------------------------------------------------------------
// void fsus_shake256_832_to_48_arm64(const uint8_t in832[832], uint8_t out48[48])
//   Single-frame register-resident SHAKE256(832 B) -> 48 B (ML-DSA-65 c_tilde).
//   832 = 6 * 136 + 16 (7 permutations completely in NEON registers!).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_shake256_832_to_48_arm64)
SYM(fsus_shake256_832_to_48_arm64):
    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    mov     x8, x1                      // out48 (preserved across L_keccak_f1600_x1_core)
    ldp     d0,  d1,  [x0], #16
    ldp     d2,  d3,  [x0], #16
    ldp     d4,  d5,  [x0], #16
    ldp     d6,  d7,  [x0], #16
    ldp     d8,  d9,  [x0], #16
    ldp     d10, d11, [x0], #16
    ldp     d12, d13, [x0], #16
    ldp     d14, d15, [x0], #16
    ldr     d16,      [x0], #8
    movi    v17.8b, #0
    movi    v18.8b, #0
    movi    v19.8b, #0
    movi    v20.8b, #0
    movi    v21.8b, #0
    movi    v22.8b, #0
    movi    v23.8b, #0
    movi    v24.8b, #0
    bl      L_keccak_f1600_x1_core

    mov     w9, #5
    .p2align 4
L_shk832_loop:
    ABSORB_X1_PAIR v0,  v1,  x0
    ABSORB_X1_PAIR v2,  v3,  x0
    ABSORB_X1_PAIR v4,  v5,  x0
    ABSORB_X1_PAIR v6,  v7,  x0
    ABSORB_X1_PAIR v8,  v9,  x0
    ABSORB_X1_PAIR v10, v11, x0
    ABSORB_X1_PAIR v12, v13, x0
    ABSORB_X1_PAIR v14, v15, x0
    ldr     d25, [x0], #8
    eor     v16.8b, v16.8b, v25.8b
    bl      L_keccak_f1600_x1_core
    subs    w9, w9, #1
    b.ne    L_shk832_loop

    // Tail 16 B + 0x1F at word 2 + 0x80<<56 at word 16
    ABSORB_X1_PAIR v0, v1, x0
    load_sym_addr x9, L_keccak_pad_consts
    ldp     d25, d26, [x9]
    eor     v2.8b,  v2.8b,  v25.8b
    eor     v16.8b, v16.8b, v26.8b
    bl      L_keccak_f1600_x1_core

    stp     d0, d1, [x8, #0]
    stp     d2, d3, [x8, #16]
    stp     d4, d5, [x8, #32]

    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
    ret

// -----------------------------------------------------------------------------
// void fsus_shake256_48_to_136_arm64(const uint8_t in48[48], uint8_t out136[136])
//   Single-frame register-resident SHAKE256(48 B) -> 136 B (ML-DSA-65 SampleInBall).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_shake256_48_to_136_arm64)
SYM(fsus_shake256_48_to_136_arm64):
    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    mov     x8, x1                      // out136
    ldp     d0, d1, [x0, #0]
    ldp     d2, d3, [x0, #16]
    ldp     d4, d5, [x0, #32]
    load_sym_addr x9, L_keccak_pad_consts
    ldp     d6, d16, [x9]               // d6 = 0x1F, d16 = 0x80<<56
    movi    v7.8b,  #0
    movi    v8.8b,  #0
    movi    v9.8b,  #0
    movi    v10.8b, #0
    movi    v11.8b, #0
    movi    v12.8b, #0
    movi    v13.8b, #0
    movi    v14.8b, #0
    movi    v15.8b, #0
    movi    v17.8b, #0
    movi    v18.8b, #0
    movi    v19.8b, #0
    movi    v20.8b, #0
    movi    v21.8b, #0
    movi    v22.8b, #0
    movi    v23.8b, #0
    movi    v24.8b, #0
    bl      L_keccak_f1600_x1_core

    stp     d0,  d1,  [x8, #0]
    stp     d2,  d3,  [x8, #16]
    stp     d4,  d5,  [x8, #32]
    stp     d6,  d7,  [x8, #48]
    stp     d8,  d9,  [x8, #64]
    stp     d10, d11, [x8, #80]
    stp     d12, d13, [x8, #96]
    stp     d14, d15, [x8, #112]
    str     d16,      [x8, #128]

    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
    ret

// -----------------------------------------------------------------------------
// void fsus_slh_wots_verify_x3_arm64(
//     const uint8_t pk_seed[24], const uint8_t hash_adrs_base[32],
//     uint8_t tmp_1224[1224], const uint32_t* packed_chains, uint32_t count)
//   Single-frame dynamic-refill LPT 3-way WOTS+ public verifier (all active chains in ONE call!).
//   packed_chains[i] = (chain_idx << 8) | start_pos, sorted by start_pos ascending (longest remaining first).
//   Whenever any lane hits step 15, stores its 24 B chain end & pulls next unfinished chain!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_slh_wots_verify_x3_arm64)
SYM(fsus_slh_wots_verify_x3_arm64):
    cbz     w4, L_wv3_empty
    sub     sp, sp, #352
    stp     x19, x20, [sp, #192]
    stp     x21, x22, [sp, #208]
    stp     x23, x24, [sp, #224]
    stp     x25, x26, [sp, #240]
    stp     x27, x28, [sp, #256]
    stp     d8,  d9,  [sp, #272]
    stp     d10, d11, [sp, #288]
    stp     d12, d13, [sp, #304]
    stp     d14, d15, [sp, #320]
    stp     x29, x30, [sp, #336]

    stp     x2,  x3,  [sp, #56]         // #56 = tmp_1224, #64 = packed_chains
    mov     w4,  w4                     // zero-extend count
    str     x4,       [sp, #176]        // #176 = count
    ldp     x9,  x10, [x0]
    ldr     x11,      [x0, #16]
    stp     x9,  x10, [sp, #72]         // #72..#95 = pk_seed
    str     x11,      [sp, #88]
    ldp     x9,  x10, [x1]
    ldr     x11,      [x1, #16]
    stp     x9,  x10, [sp, #96]         // #96..#119 = hash_adrs_base[0..23]
    str     x11,      [sp, #112]
    str     xzr,      [sp, #168]        // next_idx = 0

    // Seed lanes 0, 1, 2 with the first 3 unfinished chains (start_pos[c] < 15)
    bl      L_wv3_fetch_next
    str     x10, [sp, #120]             // c0
    str     x11, [sp, #144]             // s0
    tbnz    x10, #63, 1f
    ldr     x14, [sp, #56]
    add     x13, x10, x10, lsl #1
    add     x14, x14, x13, lsl #3
    ld1     {v0.d}[0], [x14], #8
    ld1     {v1.d}[0], [x14], #8
    ld1     {v2.d}[0], [x14]
1:
    bl      L_wv3_fetch_next
    str     x10, [sp, #128]             // c1
    str     x11, [sp, #152]             // s1
    tbnz    x10, #63, 2f
    ldr     x14, [sp, #56]
    add     x13, x10, x10, lsl #1
    add     x14, x14, x13, lsl #3
    ld1     {v0.d}[1], [x14], #8
    ld1     {v1.d}[1], [x14], #8
    ld1     {v2.d}[1], [x14]
2:
    bl      L_wv3_fetch_next
    str     x10, [sp, #136]             // c2
    str     x11, [sp, #160]             // s2
    tbnz    x10, #63, 3f
    ldr     x14, [sp, #56]
    add     x13, x10, x10, lsl #1
    add     x14, x14, x13, lsl #3
    ldp     x0,  x1,  [x14]
    ldr     x2,       [x14, #16]
3:
    // If all 3 lanes are -1 (no work), exit immediately
    ldp     x26, x27, [sp, #120]
    ldr     x28,      [sp, #136]
    and     x26, x26, x27
    and     x26, x26, x28
    tbnz    x26, #63, L_wv3_done

    .p2align 4
L_wv3_loop:
    mov     v7.16b, v0.16b
    mov     v8.16b, v1.16b
    mov     v9.16b, v2.16b
    mov     x7,  x0
    mov     x8,  x1
    mov     x9,  x2

    add     x26, sp, #72
    ldp     x0,  x1,  [x26]
    ldr     x2,       [x26, #16]
    ld1r    {v0.2d}, [x26], #8
    ld1r    {v1.2d}, [x26], #8
    ld1r    {v2.2d}, [x26]

    add     x26, sp, #96
    ldp     x3,  x4,  [x26]
    ldr     x5,       [x26, #16]
    ld1r    {v3.2d}, [x26], #8
    ld1r    {v4.2d}, [x26], #8
    ld1r    {v5.2d}, [x26]

    // Word 6 = (s << 56) | ((c & 0x3F) << 24)
    ldp     x26, x27, [sp, #120]        // c0, c1
    ldr     x6,       [sp, #136]        // c2
    ldp     x10, x11, [sp, #144]        // s0, s1
    ldr     x12,      [sp, #160]        // s2
    and     x26, x26, #0x3F
    and     x27, x27, #0x3F
    and     x6,  x6,  #0x3F
    lsl     x26, x26, #24
    lsl     x27, x27, #24
    lsl     x6,  x6,  #24
    orr     x26, x26, x10, lsl #56
    orr     x27, x27, x11, lsl #56
    orr     x6,  x6,  x12, lsl #56
    fmov    d6,  x26
    ins     v6.d[1], x27

    load_sym_addr x26, L_keccak_pad_consts
    ld1r    {v10.2d}, [x26], #8
    ld1r    {v16.2d}, [x26]
    mov     x10, #0x1F
    mov     x11, #0
    mov     x12, #0
    mov     x13, #0
    mov     x14, #0
    mov     x15, #0
    movz    x16, #0x8000, lsl #48
    mov     x17, #0
    mov     x19, #0
    mov     x20, #0
    mov     x21, #0
    mov     x22, #0
    mov     x23, #0
    mov     x24, #0
    mov     x25, #0
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x3_core

    // Advance & retire/refill Lane 0
    ldr     x26, [sp, #120]             // c0
    tbnz    x26, #63, L_wv3_chk1
    ldr     x27, [sp, #144]             // s0
    add     x27, x27, #1
    str     x27, [sp, #144]
    cmp     x27, #15
    b.lt    L_wv3_chk1
    ldr     x14, [sp, #56]
    add     x13, x26, x26, lsl #1
    add     x14, x14, x13, lsl #3
    st1     {v0.d}[0], [x14], #8
    st1     {v1.d}[0], [x14], #8
    st1     {v2.d}[0], [x14]
    bl      L_wv3_fetch_next
    str     x10, [sp, #120]
    str     x11, [sp, #144]
    tbnz    x10, #63, L_wv3_chk1
    ldr     x14, [sp, #56]
    add     x13, x10, x10, lsl #1
    add     x14, x14, x13, lsl #3
    ld1     {v0.d}[0], [x14], #8
    ld1     {v1.d}[0], [x14], #8
    ld1     {v2.d}[0], [x14]

L_wv3_chk1:
    // Advance & retire/refill Lane 1
    ldr     x26, [sp, #128]             // c1
    tbnz    x26, #63, L_wv3_chk2
    ldr     x27, [sp, #152]             // s1
    add     x27, x27, #1
    str     x27, [sp, #152]
    cmp     x27, #15
    b.lt    L_wv3_chk2
    ldr     x14, [sp, #56]
    add     x13, x26, x26, lsl #1
    add     x14, x14, x13, lsl #3
    st1     {v0.d}[1], [x14], #8
    st1     {v1.d}[1], [x14], #8
    st1     {v2.d}[1], [x14]
    bl      L_wv3_fetch_next
    str     x10, [sp, #128]
    str     x11, [sp, #152]
    tbnz    x10, #63, L_wv3_chk2
    ldr     x14, [sp, #56]
    add     x13, x10, x10, lsl #1
    add     x14, x14, x13, lsl #3
    ld1     {v0.d}[1], [x14], #8
    ld1     {v1.d}[1], [x14], #8
    ld1     {v2.d}[1], [x14]

L_wv3_chk2:
    // Advance & retire/refill Lane 2
    ldr     x26, [sp, #136]             // c2
    tbnz    x26, #63, L_wv3_chk_done
    ldr     x27, [sp, #160]             // s2
    add     x27, x27, #1
    str     x27, [sp, #160]
    cmp     x27, #15
    b.lt    L_wv3_chk_done
    ldr     x14, [sp, #56]
    add     x13, x26, x26, lsl #1
    add     x14, x14, x13, lsl #3
    stp     x0,  x1,  [x14]
    str     x2,       [x14, #16]
    bl      L_wv3_fetch_next
    str     x10, [sp, #136]
    str     x11, [sp, #160]
    tbnz    x10, #63, L_wv3_chk_done
    ldr     x14, [sp, #56]
    add     x13, x10, x10, lsl #1
    add     x14, x14, x13, lsl #3
    ldp     x0,  x1,  [x14]
    ldr     x2,       [x14, #16]

L_wv3_chk_done:
    ldp     x26, x27, [sp, #120]
    ldr     x28,      [sp, #136]
    and     x26, x26, x27
    and     x26, x26, x28
    tbz     x26, #63, L_wv3_loop

L_wv3_done:
    ldp     x29, x30, [sp, #336]
    ldp     d14, d15, [sp, #320]
    ldp     d12, d13, [sp, #304]
    ldp     d10, d11, [sp, #288]
    ldp     d8,  d9,  [sp, #272]
    ldp     x27, x28, [sp, #256]
    ldp     x25, x26, [sp, #240]
    ldp     x23, x24, [sp, #224]
    ldp     x21, x22, [sp, #208]
    ldp     x19, x20, [sp, #192]
    add     sp, sp, #352
L_wv3_empty:
    ret

    .p2align 4
L_wv3_fetch_next:
    ldp     x10, x13, [sp, #168]        // x10 = next_idx, x13 = count
    cmp     x10, x13
    b.ge    2f
    ldr     x12, [sp, #64]              // packed_chains
    ldr     w11, [x12, x10, lsl #2]     // (c << 8) | start_pos
    add     x10, x10, #1
    str     x10, [sp, #168]
    lsr     x10, x11, #8                // c
    and     x11, x11, #0xFF             // start_pos
    ret
2:
    mov     x10, #-1
    mov     x11, #15
    ret

// -----------------------------------------------------------------------------
// void fsus_shake256_x3_128_arm64(const uint8_t seed32[32], uint32_t n012_packed,
//                                 uint8_t out0[128], uint8_t out1[128], uint8_t out2[128])
//   Register-resident 3-way hybrid SHAKE256(seed32 || n_k, 128) for ML-KEM-768 CBD_2.
//   n012_packed = n0 | (n1 << 8) | (n2 << 16). Strictly CT with full register scrub.
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_shake256_x3_128_arm64)
SYM(fsus_shake256_x3_128_arm64):
    sub     sp, sp, #256
    stp     x19, x20, [sp, #96]
    stp     x21, x22, [sp, #112]
    stp     x23, x24, [sp, #128]
    stp     x25, x26, [sp, #144]
    stp     x27, x28, [sp, #160]
    stp     d8,  d9,  [sp, #176]
    stp     d10, d11, [sp, #192]
    stp     d12, d13, [sp, #208]
    stp     d14, d15, [sp, #224]
    stp     x29, x30, [sp, #240]

    stp     x2,  x3,  [sp, #56]         // #56=out0, #64=out1
    str     x4,       [sp, #72]         // #72=out2
    mov     w28, w1                     // preserve n012_packed before overwriting x1

    // Words 0..3: seed32 broadcast to all 3 lanes
    mov     x26, x0
    ldp     x0,  x1,  [x26, #0]
    ldp     x2,  x3,  [x26, #16]
    ld1r    {v0.2d}, [x26], #8
    ld1r    {v1.2d}, [x26], #8
    ld1r    {v2.2d}, [x26], #8
    ld1r    {v3.2d}, [x26]

    // Word 4: nonce_k | (0x1F << 8)
    and     x26, x28, #0xFF
    ubfx    x27, x28, #8, #8
    ubfx    x4,  x28, #16, #8
    orr     x26, x26, #0x1F00
    orr     x27, x27, #0x1F00
    orr     x4,  x4,  #0x1F00
    fmov    d4,  x26
    ins     v4.d[1], x27

    load_sym_addr x26, L_keccak_pad_consts
    ldr     x16, [x26, #8]
    add     x26, x26, #8
    ld1r    {v16.2d}, [x26]

    mov     x5,  #0
    mov     x6,  #0
    mov     x7,  #0
    mov     x8,  #0
    mov     x9,  #0
    mov     x10, #0
    mov     x11, #0
    mov     x12, #0
    mov     x13, #0
    mov     x14, #0
    mov     x15, #0
    mov     x17, #0
    mov     x19, #0
    mov     x20, #0
    mov     x21, #0
    mov     x22, #0
    mov     x23, #0
    mov     x24, #0
    mov     x25, #0
    movi    v5.16b,  #0
    movi    v6.16b,  #0
    movi    v7.16b,  #0
    movi    v8.16b,  #0
    movi    v9.16b,  #0
    movi    v10.16b, #0
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0

    bl      L_keccak_f1600_x3_core

    ldp     x26, x27, [sp, #56]
    ldr     x28, [sp, #72]
    STORE_X2_PAIR v0,  v1,  x26, x27
    STORE_X2_PAIR v2,  v3,  x26, x27
    STORE_X2_PAIR v4,  v5,  x26, x27
    STORE_X2_PAIR v6,  v7,  x26, x27
    STORE_X2_PAIR v8,  v9,  x26, x27
    STORE_X2_PAIR v10, v11, x26, x27
    STORE_X2_PAIR v12, v13, x26, x27
    STORE_X2_PAIR v14, v15, x26, x27
    stp     x0,  x1,  [x28, #0]
    stp     x2,  x3,  [x28, #16]
    stp     x4,  x5,  [x28, #32]
    stp     x6,  x7,  [x28, #48]
    stp     x8,  x9,  [x28, #64]
    stp     x10, x11, [x28, #80]
    stp     x12, x13, [x28, #96]
    stp     x14, x15, [x28, #112]

    stp     xzr, xzr, [sp, #0]
    SCRUB_CALLER_VREGS
    SCRUB_X3_GPRS
    ldp     x29, x30, [sp, #240]
    ldp     d14, d15, [sp, #224]
    ldp     d12, d13, [sp, #208]
    ldp     d10, d11, [sp, #192]
    ldp     d8,  d9,  [sp, #176]
    ldp     x27, x28, [sp, #160]
    ldp     x25, x26, [sp, #144]
    ldp     x23, x24, [sp, #128]
    ldp     x21, x22, [sp, #112]
    ldp     x19, x20, [sp, #96]
    add     sp, sp, #256
    ret

// -----------------------------------------------------------------------------
// void fsus_kem_decaps_hash_pair_arm64(
//     const uint8_t ek[1184], const uint8_t z[32], const uint8_t ct[1088],
//     uint8_t out_h_ek[32], uint8_t out_k_bar[32])
//   Register-resident 9-perm 2-way SHA3-256(ek) || SHAKE256(z||ct).
//   Eliminates 1,120 B zct stack copy + secure_zero and 7.2 KiB state spill/reload!
// -----------------------------------------------------------------------------
.macro LOAD_X2_SET_PAIR va, vb, p0, p1, off0, off1
    ldr     q25, [\p0, #\off0]
    ldr     q26, [\p1, #\off1]
    trn1    \va\().2d, v25.2d, v26.2d
    trn2    \vb\().2d, v25.2d, v26.2d
.endm

.macro LOAD_X2_XOR_PAIR va, vb, p0, p1, off0, off1
    ldr     q25, [\p0, #\off0]
    ldr     q26, [\p1, #\off1]
    trn1    v27.2d, v25.2d, v26.2d
    trn2    v28.2d, v25.2d, v26.2d
    eor     \va\().16b, \va\().16b, v27.16b
    eor     \vb\().16b, \vb\().16b, v28.16b
.endm

    .p2align 4
    .globl SYM(fsus_kem_decaps_hash_pair_arm64)
SYM(fsus_kem_decaps_hash_pair_arm64):
    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    // L_keccak_f1600_x2_core only clobbers x1, w15, v25..v31; keep all ptrs in x5..x10!
    mov     x6, x0                      // ek
    mov     x5, x1                      // z
    mov     x7, x2                      // ct
    mov     x8, x3                      // out_h_ek
    mov     x9, x4                      // out_k_bar

    // Block 0 (136 B): lane0 = ek[0..135], lane1 = z[0..31] || ct[0..103]
    LOAD_X2_SET_PAIR v0,  v1,  x6, x5,   0,  0
    LOAD_X2_SET_PAIR v2,  v3,  x6, x5,  16, 16
    LOAD_X2_SET_PAIR v4,  v5,  x6, x7,  32,  0
    LOAD_X2_SET_PAIR v6,  v7,  x6, x7,  48, 16
    LOAD_X2_SET_PAIR v8,  v9,  x6, x7,  64, 32
    LOAD_X2_SET_PAIR v10, v11, x6, x7,  80, 48
    LOAD_X2_SET_PAIR v12, v13, x6, x7,  96, 64
    LOAD_X2_SET_PAIR v14, v15, x6, x7, 112, 80
    ldr     d25, [x6, #128]
    ldr     d26, [x7, #96]
    trn1    v16.2d, v25.2d, v26.2d
    movi    v17.16b, #0
    movi    v18.16b, #0
    movi    v19.16b, #0
    movi    v20.16b, #0
    movi    v21.16b, #0
    movi    v22.16b, #0
    movi    v23.16b, #0
    movi    v24.16b, #0
    add     x6, x6, #136
    add     x7, x7, #104
    bl      L_keccak_f1600_x2_core

    // Blocks 1..7 (7 full 136 B blocks)
    mov     w10, #7
    .p2align 4
L_kem_dhp_loop:
    LOAD_X2_XOR_PAIR v0,  v1,  x6, x7,   0,   0
    LOAD_X2_XOR_PAIR v2,  v3,  x6, x7,  16,  16
    LOAD_X2_XOR_PAIR v4,  v5,  x6, x7,  32,  32
    LOAD_X2_XOR_PAIR v6,  v7,  x6, x7,  48,  48
    LOAD_X2_XOR_PAIR v8,  v9,  x6, x7,  64,  64
    LOAD_X2_XOR_PAIR v10, v11, x6, x7,  80,  80
    LOAD_X2_XOR_PAIR v12, v13, x6, x7,  96,  96
    LOAD_X2_XOR_PAIR v14, v15, x6, x7, 112, 112
    ldr     d25, [x6, #128]
    ldr     d26, [x7, #128]
    trn1    v27.2d, v25.2d, v26.2d
    eor     v16.16b, v16.16b, v27.16b
    add     x6, x6, #136
    add     x7, x7, #136
    bl      L_keccak_f1600_x2_core
    subs    w10, w10, #1
    b.ne    L_kem_dhp_loop

    // Block 8 (final): lane0 = ek[1088..1183] (12 words) + 0x06@w12 + 0x80@b135
    //                  lane1 = ct[1056..1087] (4 words) + 0x1F@w4  + 0x80@b135
    LOAD_X2_XOR_PAIR v0,  v1,  x6, x7,   0,   0
    LOAD_X2_XOR_PAIR v2,  v3,  x6, x7,  16,  16
    movi    v29.16b, #0
    ldr     q25, [x6, #32]
    mov     x11, #0x1F
    fmov    d26, x11                    // {0x1F, 0}
    trn1    v27.2d, v25.2d, v26.2d      // {ek_w4, 0x1F}
    trn2    v28.2d, v25.2d, v26.2d      // {ek_w5, 0}
    eor     v4.16b, v4.16b, v27.16b
    eor     v5.16b, v5.16b, v28.16b
    ldr     q25, [x6, #48]
    trn1    v27.2d, v25.2d, v29.2d
    trn2    v28.2d, v25.2d, v29.2d
    eor     v6.16b, v6.16b, v27.16b
    eor     v7.16b, v7.16b, v28.16b
    ldr     q25, [x6, #64]
    trn1    v27.2d, v25.2d, v29.2d
    trn2    v28.2d, v25.2d, v29.2d
    eor     v8.16b, v8.16b, v27.16b
    eor     v9.16b, v9.16b, v28.16b
    ldr     q25, [x6, #80]
    trn1    v27.2d, v25.2d, v29.2d
    trn2    v28.2d, v25.2d, v29.2d
    eor     v10.16b, v10.16b, v27.16b
    eor     v11.16b, v11.16b, v28.16b
    mov     x11, #0x06
    fmov    d25, x11                    // {0x06, 0}
    eor     v12.16b, v12.16b, v25.16b
    load_sym_addr x11, L_keccak_pad_consts
    add     x11, x11, #8
    ld1r    {v25.2d}, [x11]             // {0x80<<56, 0x80<<56}
    eor     v16.16b, v16.16b, v25.16b
    bl      L_keccak_f1600_x2_core

    STORE_X2_PAIR v0, v1, x8, x9
    STORE_X2_PAIR v2, v3, x8, x9

    SCRUB_CALLER_VREGS
    ldp     d14, d15, [sp, #64]
    ldp     d12, d13, [sp, #48]
    ldp     d10, d11, [sp, #32]
    ldp     d8,  d9,  [sp, #16]
    ldp     x29, x30, [sp], #80
    ret

#if defined(__APPLE__)
    .section __TEXT,__const
#else
    .section .rodata
#endif
    .p2align 4
L_keccak_pad_consts:
    .quad 0x000000000000001F
    .quad 0x8000000000000000
    .p2align 4
L_keccak_rc:
    .quad 0x0000000000000001
    .quad 0x0000000000008082
    .quad 0x800000000000808a
    .quad 0x8000000080008000
    .quad 0x000000000000808b
    .quad 0x0000000080000001
    .quad 0x8000000080008081
    .quad 0x8000000000008009
    .quad 0x000000000000008a
    .quad 0x0000000000000088
    .quad 0x0000000080008009
    .quad 0x000000008000000a
    .quad 0x000000008000808b
    .quad 0x800000000000008b
    .quad 0x8000000000008089
    .quad 0x8000000000008003
    .quad 0x8000000000008002
    .quad 0x8000000000000080
    .quad 0x000000000000800a
    .quad 0x800000008000000a
    .quad 0x8000000080008081
    .quad 0x8000000000008080
    .quad 0x0000000080000001
    .quad 0x8000000080008008

#endif // __aarch64__

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
