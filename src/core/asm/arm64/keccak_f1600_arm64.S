// Hand-written ARM64 (Apple Silicon / ARMv8.2-A FEAT_SHA3) Keccak-f[1600] 1-way, 2-way, and
// multi-block register-resident absorb kernels.
// Uses a 6-round cyclic row-rotation schedule (4 x 6 = 24 rounds) with ZERO mov instructions
// across the entire permutation and ZERO stack spills.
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
    .p2align 4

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
    // Row 2 (f4, r21..r24) -> f0..f4 (frees r20..r24)
    bcax    \f0\().16b,  \f4\().16b,  \r22\().16b, \r21\().16b
    bcax    \f1\().16b,  \r21\().16b, \r23\().16b, \r22\().16b
    bcax    \f2\().16b,  \r22\().16b, \r24\().16b, \r23\().16b
    bcax    \f3\().16b,  \r23\().16b, \f4\().16b,  \r24\().16b
    bcax    \f4\().16b,  \r24\().16b, \r21\().16b, \f4\().16b

    // Row 3 (r30..r34) -> r20..r24 (frees r30..r34)
    bcax    \r20\().16b, \r30\().16b, \r32\().16b, \r31\().16b
    bcax    \r21\().16b, \r31\().16b, \r33\().16b, \r32\().16b
    bcax    \r22\().16b, \r32\().16b, \r34\().16b, \r33\().16b
    bcax    \r23\().16b, \r33\().16b, \r30\().16b, \r34\().16b
    bcax    \r24\().16b, \r34\().16b, \r31\().16b, \r30\().16b

    // Row 4 (r40..r44) -> r30..r34 (frees r40..r44)
    bcax    \r30\().16b, \r40\().16b, \r42\().16b, \r41\().16b
    bcax    \r31\().16b, \r41\().16b, \r43\().16b, \r42\().16b
    bcax    \r32\().16b, \r42\().16b, \r44\().16b, \r43\().16b
    bcax    \r33\().16b, \r43\().16b, \r40\().16b, \r44\().16b
    bcax    \r34\().16b, \r44\().16b, \r41\().16b, \r40\().16b

    // Row 0 (r00..r04) -> r40..r44 (frees r00..r04) + Iota on r40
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

    // Row 1 (r10..r14) -> r00..r04 (frees r10..r14)
    bcax    \r00\().16b, \r10\().16b, \r12\().16b, \r11\().16b
    bcax    \r01\().16b, \r11\().16b, \r13\().16b, \r12\().16b
    bcax    \r02\().16b, \r12\().16b, \r14\().16b, \r13\().16b
    bcax    \r03\().16b, \r13\().16b, \r10\().16b, \r14\().16b
    bcax    \r04\().16b, \r14\().16b, \r11\().16b, \r10\().16b
.endm

// 6-round unrolled body (returns exact state back to v0..v24 after 6 rounds!)
.macro KECCAK_6ROUNDS is_x2
    // R0: G0, G1, G2, G3, G4, F=G5
    KECCAK_ROUND v0,v1,v2,v3,v4, v5,v6,v7,v8,v9, v10,v11,v12,v13,v14, v15,v16,v17,v18,v19, v20,v21,v22,v23,v24, v25,v26,v27,v28,v29, \is_x2
    // R1: G4, G0, G5, G2, G3, F=G1
    KECCAK_ROUND v20,v21,v22,v23,v24, v0,v1,v2,v3,v4, v25,v26,v27,v28,v29, v10,v11,v12,v13,v14, v15,v16,v17,v18,v19, v5,v6,v7,v8,v9, \is_x2
    // R2: G3, G4, G1, G5, G2, F=G0
    KECCAK_ROUND v15,v16,v17,v18,v19, v20,v21,v22,v23,v24, v5,v6,v7,v8,v9, v25,v26,v27,v28,v29, v10,v11,v12,v13,v14, v0,v1,v2,v3,v4, \is_x2
    // R3: G2, G3, G0, G1, G5, F=G4
    KECCAK_ROUND v10,v11,v12,v13,v14, v15,v16,v17,v18,v19, v0,v1,v2,v3,v4, v5,v6,v7,v8,v9, v25,v26,v27,v28,v29, v20,v21,v22,v23,v24, \is_x2
    // R4: G5, G2, G4, G0, G1, F=G3
    KECCAK_ROUND v25,v26,v27,v28,v29, v10,v11,v12,v13,v14, v20,v21,v22,v23,v24, v0,v1,v2,v3,v4, v5,v6,v7,v8,v9, v15,v16,v17,v18,v19, \is_x2
    // R5: G1, G5, G3, G4, G0, F=G2
    KECCAK_ROUND v5,v6,v7,v8,v9, v25,v26,v27,v28,v29, v15,v16,v17,v18,v19, v20,v21,v22,v23,v24, v0,v1,v2,v3,v4, v10,v11,v12,v13,v14, \is_x2
.endm

// -----------------------------------------------------------------------------
// void fsus_keccak_f1600_x2_arm64(uint64_t state_x2[50])
//   state_x2[2*i + 0] = lane i of state 0
//   state_x2[2*i + 1] = lane i of state 1
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_keccak_f1600_x2_arm64)
SYM(fsus_keccak_f1600_x2_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    mov     x2, x0
    ld1     {v0.2d,  v1.2d,  v2.2d,  v3.2d},  [x2], #64
    ld1     {v4.2d,  v5.2d,  v6.2d,  v7.2d},  [x2], #64
    ld1     {v8.2d,  v9.2d,  v10.2d, v11.2d}, [x2], #64
    ld1     {v12.2d, v13.2d, v14.2d, v15.2d}, [x2], #64
    ld1     {v16.2d, v17.2d, v18.2d, v19.2d}, [x2], #64
    ld1     {v20.2d, v21.2d, v22.2d, v23.2d}, [x2], #64
    ld1     {v24.2d}, [x2]

    load_sym_addr x1, L_keccak_rc
    mov     w3, #4

    .p2align 4
L_k2_round6:
    KECCAK_6ROUNDS 1
    subs    w3, w3, #1
    b.ne    L_k2_round6

    mov     x2, x0
    st1     {v0.2d,  v1.2d,  v2.2d,  v3.2d},  [x2], #64
    st1     {v4.2d,  v5.2d,  v6.2d,  v7.2d},  [x2], #64
    st1     {v8.2d,  v9.2d,  v10.2d, v11.2d}, [x2], #64
    st1     {v12.2d, v13.2d, v14.2d, v15.2d}, [x2], #64
    st1     {v16.2d, v17.2d, v18.2d, v19.2d}, [x2], #64
    st1     {v20.2d, v21.2d, v22.2d, v23.2d}, [x2], #64
    st1     {v24.2d}, [x2]

    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
    ret

// -----------------------------------------------------------------------------
// void fsus_keccak_f1600_arm64(uint64_t state[25])
//   Single-state Keccak-f[1600] using ARMv8.2-A FEAT_SHA3 (lane 0 of v0..v24).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_keccak_f1600_arm64)
SYM(fsus_keccak_f1600_arm64):
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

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

    load_sym_addr x1, L_keccak_rc
    mov     w3, #4

    .p2align 4
L_k1_round6:
    KECCAK_6ROUNDS 0
    subs    w3, w3, #1
    b.ne    L_k1_round6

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

    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
    ret

// -----------------------------------------------------------------------------
// void fsus_keccak_absorb_blocks_arm64(
//     uint64_t state[25], const uint8_t* data, size_t nblocks, size_t rate_words)
//   x0 = state[25], x1 = data, x2 = nblocks, x3 = rate_words (9, 13, 17, or 21)
//   Keeps all 25 lanes pinned in v0..v24 across ALL blocks (zero per-block memory traffic!).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_keccak_absorb_blocks_arm64)
SYM(fsus_keccak_absorb_blocks_arm64):
    cbz     x2, L_kabs_ret

    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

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

    // Keep data ptr in x4, rate_words in x5, RC table base in x6; x1 is used by KECCAK_6ROUNDS!
    mov     x4, x1
    mov     x5, x3
    load_sym_addr x6, L_keccak_rc

    .macro XOR_PAIR va, vb
        ldp     d25, d26, [x4], #16
        eor     \va\().8b, \va\().8b, v25.8b
        eor     \vb\().8b, \vb\().8b, v26.8b
    .endm

    .p2align 4
L_kabs_blk:
    // Fast unrolled XOR for FIPS 202 rates: 9 (SHA3-512), 13 (SHA3-384), 17 (SHAKE256/SHA3-256), 21 (SHAKE128)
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

    // rate_words == 21 (SHAKE128, 168 B)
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
    mov     x1, x6
    mov     w3, #4
    .p2align 4
L_kabs_r6:
    KECCAK_6ROUNDS 0
    subs    w3, w3, #1
    b.ne    L_kabs_r6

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

    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
L_kabs_ret:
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
