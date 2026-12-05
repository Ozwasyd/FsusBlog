// Hand-written ARM64 (Apple Silicon / ARMv8.2-A FEAT_SHA3) Keccak-f[1600] 1-way & 2-way kernels.
// 25 lanes pinned in v0..v24 with zero stack spills across all 24 rounds.
// Strictly constant-time (zero secret-dependent branches or memory accesses).

#if defined(__aarch64__) && defined(__ARM_FEATURE_SHA3)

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
// void fsus_keccak_f1600_x2_arm64(uint64_t state_x2[50])
//   state_x2[2*i + 0] = lane i of state 0
//   state_x2[2*i + 1] = lane i of state 1
// -----------------------------------------------------------------------------
    .globl SYM(fsus_keccak_f1600_x2_arm64)
SYM(fsus_keccak_f1600_x2_arm64):
    // Save AAPCS64 callee-saved d8..d15 (64 bytes, 16-byte aligned)
    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    // Load all 25 dual-lane vectors into v0..v24
    mov     x2, x0
    ld1     {v0.2d,  v1.2d,  v2.2d,  v3.2d},  [x2], #64
    ld1     {v4.2d,  v5.2d,  v6.2d,  v7.2d},  [x2], #64
    ld1     {v8.2d,  v9.2d,  v10.2d, v11.2d}, [x2], #64
    ld1     {v12.2d, v13.2d, v14.2d, v15.2d}, [x2], #64
    ld1     {v16.2d, v17.2d, v18.2d, v19.2d}, [x2], #64
    ld1     {v20.2d, v21.2d, v22.2d, v23.2d}, [x2], #64
    ld1     {v24.2d}, [x2]

    load_sym_addr x1, L_keccak_rc
    mov     w3, #24

    .p2align 4
L_k2_round:
    // Theta: column parities C[0..4] -> v25..v29
    eor3    v25.16b, v0.16b,  v5.16b,  v10.16b
    eor3    v26.16b, v1.16b,  v6.16b,  v11.16b
    eor3    v27.16b, v2.16b,  v7.16b,  v12.16b
    eor3    v28.16b, v3.16b,  v8.16b,  v13.16b
    eor3    v29.16b, v4.16b,  v9.16b,  v14.16b

    eor3    v25.16b, v25.16b, v15.16b, v20.16b
    eor3    v26.16b, v26.16b, v16.16b, v21.16b
    eor3    v27.16b, v27.16b, v17.16b, v22.16b
    eor3    v28.16b, v28.16b, v18.16b, v23.16b
    eor3    v29.16b, v29.16b, v19.16b, v24.16b

    // D[x] = C[(x+4)%5] ^ ROTL64(C[(x+1)%5], 1)
    // Mapping: D0=v30, D1=v31, D2=v26, D3=v27, D4=v28 (v25, v29 freed after D4)
    rax1    v30.2d, v29.2d, v26.2d      // D0 = C4 ^ rol1(C1)
    rax1    v31.2d, v25.2d, v27.2d      // D1 = C0 ^ rol1(C2)
    rax1    v26.2d, v26.2d, v28.2d      // D2 = C1 ^ rol1(C3)
    rax1    v27.2d, v27.2d, v29.2d      // D3 = C2 ^ rol1(C4)
    rax1    v28.2d, v28.2d, v25.2d      // D4 = C3 ^ rol1(C0)

    // Fused Theta-XOR + Rho + Pi along the single 24-cycle
    eor     v0.16b,  v0.16b,  v30.16b   // (0,0) rotl 0
    xar     v29.2d,  v1.2d,   v31.2d, #63  // saved -> v10 (rotl 1)
    xar     v1.2d,   v6.2d,   v31.2d, #20  // rotl 44
    xar     v6.2d,   v9.2d,   v28.2d, #44  // rotl 20
    xar     v9.2d,   v22.2d,  v26.2d, #3   // rotl 61
    xar     v22.2d,  v14.2d,  v28.2d, #25  // rotl 39
    xar     v14.2d,  v20.2d,  v30.2d, #46  // rotl 18
    xar     v20.2d,  v2.2d,   v26.2d, #2   // rotl 62
    xar     v2.2d,   v12.2d,  v26.2d, #21  // rotl 43
    xar     v12.2d,  v13.2d,  v27.2d, #39  // rotl 25
    xar     v13.2d,  v19.2d,  v28.2d, #56  // rotl 8
    xar     v19.2d,  v23.2d,  v27.2d, #8   // rotl 56
    xar     v23.2d,  v15.2d,  v30.2d, #23  // rotl 41
    xar     v15.2d,  v4.2d,   v28.2d, #37  // rotl 27
    xar     v4.2d,   v24.2d,  v28.2d, #50  // rotl 14
    xar     v24.2d,  v21.2d,  v31.2d, #62  // rotl 2
    xar     v21.2d,  v8.2d,   v27.2d, #9   // rotl 55
    xar     v8.2d,   v16.2d,  v31.2d, #19  // rotl 45
    xar     v16.2d,  v5.2d,   v30.2d, #28  // rotl 36
    xar     v5.2d,   v3.2d,   v27.2d, #36  // rotl 28
    xar     v3.2d,   v18.2d,  v27.2d, #43  // rotl 21
    xar     v18.2d,  v17.2d,  v26.2d, #49  // rotl 15
    xar     v17.2d,  v11.2d,  v31.2d, #54  // rotl 10
    xar     v11.2d,  v7.2d,   v26.2d, #58  // rotl 6
    xar     v7.2d,   v10.2d,  v30.2d, #61  // rotl 3
    mov     v10.16b, v29.16b

    // Chi (row by row using 1-instruction BCAX)
    // Row 0: v0..v4
    bcax    v25.16b, v0.16b,  v2.16b,  v1.16b
    bcax    v26.16b, v1.16b,  v3.16b,  v2.16b
    bcax    v27.16b, v2.16b,  v4.16b,  v3.16b
    bcax    v28.16b, v3.16b,  v0.16b,  v4.16b
    bcax    v4.16b,  v4.16b,  v1.16b,  v0.16b
    mov     v0.16b,  v25.16b
    mov     v1.16b,  v26.16b
    mov     v2.16b,  v27.16b
    mov     v3.16b,  v28.16b

    // Row 1: v5..v9
    bcax    v25.16b, v5.16b,  v7.16b,  v6.16b
    bcax    v26.16b, v6.16b,  v8.16b,  v7.16b
    bcax    v27.16b, v7.16b,  v9.16b,  v8.16b
    bcax    v28.16b, v8.16b,  v5.16b,  v9.16b
    bcax    v9.16b,  v9.16b,  v6.16b,  v5.16b
    mov     v5.16b,  v25.16b
    mov     v6.16b,  v26.16b
    mov     v7.16b,  v27.16b
    mov     v8.16b,  v28.16b

    // Row 2: v10..v14
    bcax    v25.16b, v10.16b, v12.16b, v11.16b
    bcax    v26.16b, v11.16b, v13.16b, v12.16b
    bcax    v27.16b, v12.16b, v14.16b, v13.16b
    bcax    v28.16b, v13.16b, v10.16b, v14.16b
    bcax    v14.16b, v14.16b, v11.16b, v10.16b
    mov     v10.16b, v25.16b
    mov     v11.16b, v26.16b
    mov     v12.16b, v27.16b
    mov     v13.16b, v28.16b

    // Row 3: v15..v19
    bcax    v25.16b, v15.16b, v17.16b, v16.16b
    bcax    v26.16b, v16.16b, v18.16b, v17.16b
    bcax    v27.16b, v17.16b, v19.16b, v18.16b
    bcax    v28.16b, v18.16b, v15.16b, v19.16b
    bcax    v19.16b, v19.16b, v16.16b, v15.16b
    mov     v15.16b, v25.16b
    mov     v16.16b, v26.16b
    mov     v17.16b, v27.16b
    mov     v18.16b, v28.16b

    // Row 4: v20..v24
    bcax    v25.16b, v20.16b, v22.16b, v21.16b
    bcax    v26.16b, v21.16b, v23.16b, v22.16b
    bcax    v27.16b, v22.16b, v24.16b, v23.16b
    bcax    v28.16b, v23.16b, v20.16b, v24.16b
    bcax    v24.16b, v24.16b, v21.16b, v20.16b
    mov     v20.16b, v25.16b
    mov     v21.16b, v26.16b
    mov     v22.16b, v27.16b
    mov     v23.16b, v28.16b

    // Iota: XOR round constant into both lanes of v0
    ld1r    {v31.2d}, [x1], #8
    eor     v0.16b, v0.16b, v31.16b

    subs    w3, w3, #1
    b.ne    L_k2_round

    // Store all 25 dual-lane vectors back to state_x2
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

    ldr     d0,  [x0, #0]
    ldr     d1,  [x0, #8]
    ldr     d2,  [x0, #16]
    ldr     d3,  [x0, #24]
    ldr     d4,  [x0, #32]
    ldr     d5,  [x0, #40]
    ldr     d6,  [x0, #48]
    ldr     d7,  [x0, #56]
    ldr     d8,  [x0, #64]
    ldr     d9,  [x0, #72]
    ldr     d10, [x0, #80]
    ldr     d11, [x0, #88]
    ldr     d12, [x0, #96]
    ldr     d13, [x0, #104]
    ldr     d14, [x0, #112]
    ldr     d15, [x0, #120]
    ldr     d16, [x0, #128]
    ldr     d17, [x0, #136]
    ldr     d18, [x0, #144]
    ldr     d19, [x0, #152]
    ldr     d20, [x0, #160]
    ldr     d21, [x0, #168]
    ldr     d22, [x0, #176]
    ldr     d23, [x0, #184]
    ldr     d24, [x0, #192]

    load_sym_addr x1, L_keccak_rc
    mov     w3, #24

    .p2align 4
L_k1_round:
    eor3    v25.16b, v0.16b,  v5.16b,  v10.16b
    eor3    v26.16b, v1.16b,  v6.16b,  v11.16b
    eor3    v27.16b, v2.16b,  v7.16b,  v12.16b
    eor3    v28.16b, v3.16b,  v8.16b,  v13.16b
    eor3    v29.16b, v4.16b,  v9.16b,  v14.16b

    eor3    v25.16b, v25.16b, v15.16b, v20.16b
    eor3    v26.16b, v26.16b, v16.16b, v21.16b
    eor3    v27.16b, v27.16b, v17.16b, v22.16b
    eor3    v28.16b, v28.16b, v18.16b, v23.16b
    eor3    v29.16b, v29.16b, v19.16b, v24.16b

    rax1    v30.2d, v29.2d, v26.2d
    rax1    v31.2d, v25.2d, v27.2d
    rax1    v26.2d, v26.2d, v28.2d
    rax1    v27.2d, v27.2d, v29.2d
    rax1    v28.2d, v28.2d, v25.2d

    eor     v0.16b,  v0.16b,  v30.16b
    xar     v29.2d,  v1.2d,   v31.2d, #63
    xar     v1.2d,   v6.2d,   v31.2d, #20
    xar     v6.2d,   v9.2d,   v28.2d, #44
    xar     v9.2d,   v22.2d,  v26.2d, #3
    xar     v22.2d,  v14.2d,  v28.2d, #25
    xar     v14.2d,  v20.2d,  v30.2d, #46
    xar     v20.2d,  v2.2d,   v26.2d, #2
    xar     v2.2d,   v12.2d,  v26.2d, #21
    xar     v12.2d,  v13.2d,  v27.2d, #39
    xar     v13.2d,  v19.2d,  v28.2d, #56
    xar     v19.2d,  v23.2d,  v27.2d, #8
    xar     v23.2d,  v15.2d,  v30.2d, #23
    xar     v15.2d,  v4.2d,   v28.2d, #37
    xar     v4.2d,   v24.2d,  v28.2d, #50
    xar     v24.2d,  v21.2d,  v31.2d, #62
    xar     v21.2d,  v8.2d,   v27.2d, #9
    xar     v8.2d,   v16.2d,  v31.2d, #19
    xar     v16.2d,  v5.2d,   v30.2d, #28
    xar     v5.2d,   v3.2d,   v27.2d, #36
    xar     v3.2d,   v18.2d,  v27.2d, #43
    xar     v18.2d,  v17.2d,  v26.2d, #49
    xar     v17.2d,  v11.2d,  v31.2d, #54
    xar     v11.2d,  v7.2d,   v26.2d, #58
    xar     v7.2d,   v10.2d,  v30.2d, #61
    mov     v10.16b, v29.16b

    bcax    v25.16b, v0.16b,  v2.16b,  v1.16b
    bcax    v26.16b, v1.16b,  v3.16b,  v2.16b
    bcax    v27.16b, v2.16b,  v4.16b,  v3.16b
    bcax    v28.16b, v3.16b,  v0.16b,  v4.16b
    bcax    v4.16b,  v4.16b,  v1.16b,  v0.16b
    mov     v0.16b,  v25.16b
    mov     v1.16b,  v26.16b
    mov     v2.16b,  v27.16b
    mov     v3.16b,  v28.16b

    bcax    v25.16b, v5.16b,  v7.16b,  v6.16b
    bcax    v26.16b, v6.16b,  v8.16b,  v7.16b
    bcax    v27.16b, v7.16b,  v9.16b,  v8.16b
    bcax    v28.16b, v8.16b,  v5.16b,  v9.16b
    bcax    v9.16b,  v9.16b,  v6.16b,  v5.16b
    mov     v5.16b,  v25.16b
    mov     v6.16b,  v26.16b
    mov     v7.16b,  v27.16b
    mov     v8.16b,  v28.16b

    bcax    v25.16b, v10.16b, v12.16b, v11.16b
    bcax    v26.16b, v11.16b, v13.16b, v12.16b
    bcax    v27.16b, v12.16b, v14.16b, v13.16b
    bcax    v28.16b, v13.16b, v10.16b, v14.16b
    bcax    v14.16b, v14.16b, v11.16b, v10.16b
    mov     v10.16b, v25.16b
    mov     v11.16b, v26.16b
    mov     v12.16b, v27.16b
    mov     v13.16b, v28.16b

    bcax    v25.16b, v15.16b, v17.16b, v16.16b
    bcax    v26.16b, v16.16b, v18.16b, v17.16b
    bcax    v27.16b, v17.16b, v19.16b, v18.16b
    bcax    v28.16b, v18.16b, v15.16b, v19.16b
    bcax    v19.16b, v19.16b, v16.16b, v15.16b
    mov     v15.16b, v25.16b
    mov     v16.16b, v26.16b
    mov     v17.16b, v27.16b
    mov     v18.16b, v28.16b

    bcax    v25.16b, v20.16b, v22.16b, v21.16b
    bcax    v26.16b, v21.16b, v23.16b, v22.16b
    bcax    v27.16b, v22.16b, v24.16b, v23.16b
    bcax    v28.16b, v23.16b, v20.16b, v24.16b
    bcax    v24.16b, v24.16b, v21.16b, v20.16b
    mov     v20.16b, v25.16b
    mov     v21.16b, v26.16b
    mov     v22.16b, v27.16b
    mov     v23.16b, v28.16b

    ldr     d31, [x1], #8
    eor     v0.8b, v0.8b, v31.8b

    subs    w3, w3, #1
    b.ne    L_k1_round

    str     d0,  [x0, #0]
    str     d1,  [x0, #8]
    str     d2,  [x0, #16]
    str     d3,  [x0, #24]
    str     d4,  [x0, #32]
    str     d5,  [x0, #40]
    str     d6,  [x0, #48]
    str     d7,  [x0, #56]
    str     d8,  [x0, #64]
    str     d9,  [x0, #72]
    str     d10, [x0, #80]
    str     d11, [x0, #88]
    str     d12, [x0, #96]
    str     d13, [x0, #104]
    str     d14, [x0, #112]
    str     d15, [x0, #120]
    str     d16, [x0, #128]
    str     d17, [x0, #136]
    str     d18, [x0, #144]
    str     d19, [x0, #152]
    str     d20, [x0, #160]
    str     d21, [x0, #168]
    str     d22, [x0, #176]
    str     d23, [x0, #184]
    str     d24, [x0, #192]

    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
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

#endif // __aarch64__ && __ARM_FEATURE_SHA3

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
