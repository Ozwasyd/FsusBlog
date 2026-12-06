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
// Zero-mov Keccak-f[1600] single-round macro with cyclic row rotation.
// Inputs:  5 rows (r00..r44) + 5 free scratch regs (f0..f4); v30, v31 always free.
// Outputs: new Row0 = r40..r44, new Row1 = r00..r04, new Row2 = f0..f4,
//          new Row3 = r20..r24, new Row4 = r30..r34, new Free = r10..r14.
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

    // D[0..4] -> v30, v31, f1, f2, f3 (f0, f4 freed after D4)
    rax1    v30.2d,     \f4\().2d,   \f1\().2d
    rax1    v31.2d,     \f0\().2d,   \f2\().2d
    rax1    \f1\().2d,  \f1\().2d,   \f3\().2d
    rax1    \f2\().2d,  \f2\().2d,   \f4\().2d
    rax1    \f3\().2d,  \f3\().2d,   \f0\().2d

    // Fused Theta-XOR + Rho + Pi along the single 24-cycle (new lane 10 kept directly in f4!)
    eor     \r00\().16b, \r00\().16b, v30.16b
    xar     \f4\().2d,   \r01\().2d,  v31.2d,    #63
    xar     \r01\().2d,  \r11\().2d,  v31.2d,    #20
    xar     \r11\().2d,  \r14\().2d,  \f3\().2d, #44
    xar     \r14\().2d,  \r42\().2d,  \f1\().2d, #3
    xar     \r42\().2d,  \r24\().2d,  \f3\().2d, #25
    xar     \r24\().2d,  \r40\().2d,  v30.2d,    #46
    xar     \r40\().2d,  \r02\().2d,  \f1\().2d, #2
    xar     \r02\().2d,  \r22\().2d,  \f1\().2d, #21
    xar     \r22\().2d,  \r23\().2d,  \f2\().2d, #39
    xar     \r23\().2d,  \r34\().2d,  \f3\().2d, #56
    xar     \r34\().2d,  \r43\().2d,  \f2\().2d, #8
    xar     \r43\().2d,  \r30\().2d,  v30.2d,    #23
    xar     \r30\().2d,  \r04\().2d,  \f3\().2d, #37
    xar     \r04\().2d,  \r44\().2d,  \f3\().2d, #50
    xar     \r44\().2d,  \r41\().2d,  v31.2d,    #62
    xar     \r41\().2d,  \r13\().2d,  \f2\().2d, #9
    xar     \r13\().2d,  \r31\().2d,  v31.2d,    #19
    xar     \r31\().2d,  \r10\().2d,  v30.2d,    #28
    xar     \r10\().2d,  \r03\().2d,  \f2\().2d, #36
    xar     \r03\().2d,  \r33\().2d,  \f2\().2d, #43
    xar     \r33\().2d,  \r32\().2d,  \f1\().2d, #49
    xar     \r32\().2d,  \r21\().2d,  v31.2d,    #54
    xar     \r21\().2d,  \r12\().2d,  \f1\().2d, #58
    xar     \r12\().2d,  \r20\().2d,  v30.2d,    #61

    // Zero-mov Chi: write each row directly into the vacated registers of the prior row!
    bcax    \f0\().16b,  \f4\().16b,  \r22\().16b, \r21\().16b
    bcax    \f1\().16b,  \r21\().16b, \r23\().16b, \r22\().16b
    bcax    \f2\().16b,  \r22\().16b, \r24\().16b, \r23\().16b
    bcax    \f3\().16b,  \r23\().16b, \f4\().16b,  \r24\().16b
    bcax    \f4\().16b,  \r24\().16b, \r21\().16b, \f4\().16b

    bcax    \r20\().16b, \r30\().16b, \r32\().16b, \r31\().16b
    bcax    \r21\().16b, \r31\().16b, \r33\().16b, \r32\().16b
    bcax    \r22\().16b, \r32\().16b, \r34\().16b, \r33\().16b
    bcax    \r23\().16b, \r33\().16b, \r30\().16b, \r34\().16b
    bcax    \r24\().16b, \r34\().16b, \r31\().16b, \r30\().16b

    bcax    \r30\().16b, \r40\().16b, \r42\().16b, \r41\().16b
    bcax    \r31\().16b, \r41\().16b, \r43\().16b, \r42\().16b
    bcax    \r32\().16b, \r42\().16b, \r44\().16b, \r43\().16b
    bcax    \r33\().16b, \r43\().16b, \r40\().16b, \r44\().16b
    bcax    \r34\().16b, \r44\().16b, \r41\().16b, \r40\().16b

    .if \is_x2 == 1
    ld1r    {v31.2d}, [x1], #8
    .else
    ldr     d31, [x1], #8
    .endif
    bcax    \r40\().16b, \r00\().16b, \r02\().16b, \r01\().16b
    bcax    \r41\().16b, \r01\().16b, \r03\().16b, \r02\().16b
    bcax    \r42\().16b, \r02\().16b, \r04\().16b, \r03\().16b
    bcax    \r43\().16b, \r03\().16b, \r00\().16b, \r04\().16b
    bcax    \r44\().16b, \r04\().16b, \r01\().16b, \r00\().16b
    .if \is_x2 == 1
    eor     \r40\().16b, \r40\().16b, v31.16b
    .else
    eor     \r40\().8b,  \r40\().8b,  v31.8b
    .endif

    bcax    \r00\().16b, \r10\().16b, \r12\().16b, \r11\().16b
    bcax    \r01\().16b, \r11\().16b, \r13\().16b, \r12\().16b
    bcax    \r02\().16b, \r12\().16b, \r14\().16b, \r13\().16b
    bcax    \r03\().16b, \r13\().16b, \r10\().16b, \r14\().16b
    bcax    \r04\().16b, \r14\().16b, \r11\().16b, \r10\().16b
.endm

.macro KECCAK_6ROUNDS is_x2
    KECCAK_ROUND v0,v1,v2,v3,v4, v5,v6,v7,v8,v9, v10,v11,v12,v13,v14, v15,v16,v17,v18,v19, v20,v21,v22,v23,v24, v25,v26,v27,v28,v29, \is_x2
    KECCAK_ROUND v20,v21,v22,v23,v24, v0,v1,v2,v3,v4, v25,v26,v27,v28,v29, v10,v11,v12,v13,v14, v15,v16,v17,v18,v19, v5,v6,v7,v8,v9, \is_x2
    KECCAK_ROUND v15,v16,v17,v18,v19, v20,v21,v22,v23,v24, v5,v6,v7,v8,v9, v25,v26,v27,v28,v29, v10,v11,v12,v13,v14, v0,v1,v2,v3,v4, \is_x2
    KECCAK_ROUND v10,v11,v12,v13,v14, v15,v16,v17,v18,v19, v0,v1,v2,v3,v4, v5,v6,v7,v8,v9, v25,v26,v27,v28,v29, v20,v21,v22,v23,v24, \is_x2
    KECCAK_ROUND v25,v26,v27,v28,v29, v10,v11,v12,v13,v14, v20,v21,v22,v23,v24, v0,v1,v2,v3,v4, v5,v6,v7,v8,v9, v15,v16,v17,v18,v19, \is_x2
    KECCAK_ROUND v5,v6,v7,v8,v9, v25,v26,v27,v28,v29, v15,v16,v17,v18,v19, v20,v21,v22,v23,v24, v0,v1,v2,v3,v4, v10,v11,v12,v13,v14, \is_x2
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
    mov     x5, x3

    .macro XOR_PAIR va, vb
        ldp     d25, d26, [x4], #16
        eor     \va\().8b, \va\().8b, v25.8b
        eor     \vb\().8b, \vb\().8b, v26.8b
    .endm

    .p2align 4
L_kabs_blk:
    XOR_PAIR v0,  v1
    XOR_PAIR v2,  v3
    XOR_PAIR v4,  v5
    XOR_PAIR v6,  v7
    cmp     x5, #9
    b.eq    L_kabs_r9
    XOR_PAIR v8,  v9
    XOR_PAIR v10, v11
    cmp     x5, #13
    b.eq    L_kabs_r13
    XOR_PAIR v12, v13
    XOR_PAIR v14, v15
    cmp     x5, #17
    b.eq    L_kabs_r17
    XOR_PAIR v16, v17
    XOR_PAIR v18, v19
    ldr     d25, [x4], #8
    eor     v20.8b, v20.8b, v25.8b
    b       L_kabs_perm
L_kabs_r9:
    ldr     d25, [x4], #8
    eor     v8.8b, v8.8b, v25.8b
    b       L_kabs_perm
L_kabs_r13:
    ldr     d25, [x4], #8
    eor     v12.8b, v12.8b, v25.8b
    b       L_kabs_perm
L_kabs_r17:
    ldr     d25, [x4], #8
    eor     v16.8b, v16.8b, v25.8b
L_kabs_perm:
    bl      L_keccak_f1600_x1_core
    subs    x2, x2, #1
    b.ne    L_kabs_blk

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
    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    mov     x8, x1                      // sk_seed

    // Step 0: PRF(pk_seed, prf_adrs, sk_seed) -> v0..v2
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

    // Steps s = 0..14: F(pk_seed, hash_adrs(hash=s), cur) -> v0..v2
    mov     x11, #0
    .p2align 4
L_wots_step:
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
    ldp     x29, x30, [sp], #80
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
    stp     x29, x30, [sp, #-80]!
    stp     d8,  d9,  [sp, #16]
    stp     d10, d11, [sp, #32]
    stp     d12, d13, [sp, #48]
    stp     d14, d15, [sp, #64]

    mov     x8, x1                      // hash_adrs0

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

    mov     x9, x0
    ld1r    {v0.2d}, [x9], #8
    ld1r    {v1.2d}, [x9], #8
    ld1r    {v2.2d}, [x9]

    ld1     {v25.2d, v26.2d}, [x8]
    ld1     {v27.2d, v28.2d}, [x2]
    zip1    v3.2d, v25.2d, v27.2d
    zip2    v4.2d, v25.2d, v27.2d
    zip1    v5.2d, v26.2d, v28.2d
    zip2    v6.2d, v26.2d, v28.2d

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
    ldp     x29, x30, [sp], #80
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

#if defined(__APPLE__)
    .section __TEXT,__const
#else
    .section .rodata
#endif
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
