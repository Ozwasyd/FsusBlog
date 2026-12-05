// Hand-written x86_64 AVX2 (4-way) and AVX-512 (8-way, register-resident) Keccak-f[1600] kernels.
// System V AMD64 ABI; strictly constant-time (zero secret-dependent branches or memory accesses).

#if defined(__x86_64__) && defined(__AVX2__)

#if defined(__APPLE__)
#define SYM(name) _##name
#else
#define SYM(name) name
#endif

    .text
    .p2align 4

// -----------------------------------------------------------------------------
// void fsus_keccak_f1600_x4_avx2(uint64_t state_x4[100])
//   rdi = state_x4[100] (25 * 4 uint64_t interleaved: lane i at rdi + 32*i)
// -----------------------------------------------------------------------------
    .globl SYM(fsus_keccak_f1600_x4_avx2)
SYM(fsus_keccak_f1600_x4_avx2):
    pushq   %rbp
    movq    %rsp, %rbp
    andq    $-32, %rsp
    subq    $1024, %rsp             // 800 B B[25] + 160 B C[5] + 64 B pad (32-byte aligned)

    leaq    L_x86_keccak_rc(%rip), %rsi
    movl    $24, %ecx

    .p2align 4
L_avx2_k4_round:
    // 1. Theta: C[x] -> rsp + 800 + 32*x, then D[x] -> ymm10..ymm14
    .macro THETA_COL col, dst_ymm
        vmovdqu ((\col +  0)*32)(%rdi), \dst_ymm
        vpxor   ((\col +  5)*32)(%rdi), \dst_ymm, \dst_ymm
        vpxor   ((\col + 10)*32)(%rdi), \dst_ymm, \dst_ymm
        vpxor   ((\col + 15)*32)(%rdi), \dst_ymm, \dst_ymm
        vpxor   ((\col + 20)*32)(%rdi), \dst_ymm, \dst_ymm
    .endm

    THETA_COL 0, %ymm0
    THETA_COL 1, %ymm1
    THETA_COL 2, %ymm2
    THETA_COL 3, %ymm3
    THETA_COL 4, %ymm4

    // D[x] = C[(x+4)%5] ^ ROTL64(C[(x+1)%5], 1) -> ymm10..ymm14
    .macro COMPUTE_D c_prev, c_next, dst_ymm
        vpsllq  $1, \c_next, %ymm5
        vpsrlq  $63, \c_next, %ymm6
        vpor    %ymm6, %ymm5, %ymm5
        vpxor   \c_prev, %ymm5, \dst_ymm
    .endm

    COMPUTE_D %ymm4, %ymm1, %ymm10  // D0
    COMPUTE_D %ymm0, %ymm2, %ymm11  // D1
    COMPUTE_D %ymm1, %ymm3, %ymm12  // D2
    COMPUTE_D %ymm2, %ymm4, %ymm13  // D3
    COMPUTE_D %ymm3, %ymm0, %ymm14  // D4

    // 2. Rho + Pi into B[0..24] at 0(%rsp)..768(%rsp)
    .macro RHO_PI src_lane, d_ymm, rot, dst_lane
        vmovdqu (\src_lane * 32)(%rdi), %ymm0
        vpxor   \d_ymm, %ymm0, %ymm0
        .if \rot != 0
        vpsllq  $\rot, %ymm0, %ymm1
        vpsrlq  $(64 - \rot), %ymm0, %ymm2
        vpor    %ymm2, %ymm1, %ymm0
        .endif
        vmovdqa %ymm0, (\dst_lane * 32)(%rsp)
    .endm

    RHO_PI  0, %ymm10,  0,  0
    RHO_PI  1, %ymm11,  1, 10
    RHO_PI  2, %ymm12, 62, 20
    RHO_PI  3, %ymm13, 28,  5
    RHO_PI  4, %ymm14, 27, 15

    RHO_PI  5, %ymm10, 36, 16
    RHO_PI  6, %ymm11, 44,  1
    RHO_PI  7, %ymm12,  6, 11
    RHO_PI  8, %ymm13, 55, 21
    RHO_PI  9, %ymm14, 20,  6

    RHO_PI 10, %ymm10,  3,  7
    RHO_PI 11, %ymm11, 10, 17
    RHO_PI 12, %ymm12, 43,  2
    RHO_PI 13, %ymm13, 25, 12
    RHO_PI 14, %ymm14, 39, 22

    RHO_PI 15, %ymm10, 41, 23
    RHO_PI 16, %ymm11, 45,  8
    RHO_PI 17, %ymm12, 15, 18
    RHO_PI 18, %ymm13, 21,  3
    RHO_PI 19, %ymm14,  8, 13

    RHO_PI 20, %ymm10, 18, 14
    RHO_PI 21, %ymm11,  2, 24
    RHO_PI 22, %ymm12, 61,  9
    RHO_PI 23, %ymm13, 56, 19
    RHO_PI 24, %ymm14, 14,  4

    // 3. Chi row by row + Iota on row 0
    .macro CHI_ROW base, is_row0
        vmovdqa ((\base + 0)*32)(%rsp), %ymm0
        vmovdqa ((\base + 1)*32)(%rsp), %ymm1
        vmovdqa ((\base + 2)*32)(%rsp), %ymm2
        vmovdqa ((\base + 3)*32)(%rsp), %ymm3
        vmovdqa ((\base + 4)*32)(%rsp), %ymm4

        vpandn  %ymm2, %ymm1, %ymm5
        vpxor   %ymm0, %ymm5, %ymm5
        .if \is_row0 == 1
        vpbroadcastq (%rsi), %ymm6
        vpxor   %ymm6, %ymm5, %ymm5
        .endif
        vmovdqu %ymm5, ((\base + 0)*32)(%rdi)

        vpandn  %ymm3, %ymm2, %ymm5
        vpxor   %ymm1, %ymm5, %ymm5
        vmovdqu %ymm5, ((\base + 1)*32)(%rdi)

        vpandn  %ymm4, %ymm3, %ymm5
        vpxor   %ymm2, %ymm5, %ymm5
        vmovdqu %ymm5, ((\base + 2)*32)(%rdi)

        vpandn  %ymm0, %ymm4, %ymm5
        vpxor   %ymm3, %ymm5, %ymm5
        vmovdqu %ymm5, ((\base + 3)*32)(%rdi)

        vpandn  %ymm1, %ymm0, %ymm5
        vpxor   %ymm4, %ymm5, %ymm5
        vmovdqu %ymm5, ((\base + 4)*32)(%rdi)
    .endm

    CHI_ROW  0, 1
    CHI_ROW  5, 0
    CHI_ROW 10, 0
    CHI_ROW 15, 0
    CHI_ROW 20, 0

    addq    $8, %rsi
    decl    %ecx
    jnz     L_avx2_k4_round

    vzeroupper
    movq    %rbp, %rsp
    popq    %rbp
    ret

#if defined(__AVX512F__)
// -----------------------------------------------------------------------------
// void fsus_keccak_f1600_x8_avx512(uint64_t state_x8[200])
//   ALL 25 8-way 512-bit lanes pinned in zmm0..zmm24 — ZERO stack spills across 24 rounds!
//   Uses single-instruction vpternlogq ($0x96 = 3-way XOR, $0xD2 = a ^ (~b & c)) + vprolq!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_keccak_f1600_x8_avx512)
SYM(fsus_keccak_f1600_x8_avx512):
    vmovdqu64  (0*64)(%rdi), %zmm0
    vmovdqu64  (1*64)(%rdi), %zmm1
    vmovdqu64  (2*64)(%rdi), %zmm2
    vmovdqu64  (3*64)(%rdi), %zmm3
    vmovdqu64  (4*64)(%rdi), %zmm4
    vmovdqu64  (5*64)(%rdi), %zmm5
    vmovdqu64  (6*64)(%rdi), %zmm6
    vmovdqu64  (7*64)(%rdi), %zmm7
    vmovdqu64  (8*64)(%rdi), %zmm8
    vmovdqu64  (9*64)(%rdi), %zmm9
    vmovdqu64 (10*64)(%rdi), %zmm10
    vmovdqu64 (11*64)(%rdi), %zmm11
    vmovdqu64 (12*64)(%rdi), %zmm12
    vmovdqu64 (13*64)(%rdi), %zmm13
    vmovdqu64 (14*64)(%rdi), %zmm14
    vmovdqu64 (15*64)(%rdi), %zmm15
    vmovdqu64 (16*64)(%rdi), %zmm16
    vmovdqu64 (17*64)(%rdi), %zmm17
    vmovdqu64 (18*64)(%rdi), %zmm18
    vmovdqu64 (19*64)(%rdi), %zmm19
    vmovdqu64 (20*64)(%rdi), %zmm20
    vmovdqu64 (21*64)(%rdi), %zmm21
    vmovdqu64 (22*64)(%rdi), %zmm22
    vmovdqu64 (23*64)(%rdi), %zmm23
    vmovdqu64 (24*64)(%rdi), %zmm24

    leaq    L_x86_keccak_rc(%rip), %rsi
    movl    $24, %ecx

    .p2align 4
L_avx512_k8_round:
    // Theta C[0..4] -> zmm25..zmm29 via 3-input vpternlogq $0x96
    vmovdqa64 %zmm0, %zmm25
    vpternlogq $0x96, %zmm5,  %zmm10, %zmm25
    vpternlogq $0x96, %zmm15, %zmm20, %zmm25

    vmovdqa64 %zmm1, %zmm26
    vpternlogq $0x96, %zmm6,  %zmm11, %zmm26
    vpternlogq $0x96, %zmm16, %zmm21, %zmm26

    vmovdqa64 %zmm2, %zmm27
    vpternlogq $0x96, %zmm7,  %zmm12, %zmm27
    vpternlogq $0x96, %zmm17, %zmm22, %zmm27

    vmovdqa64 %zmm3, %zmm28
    vpternlogq $0x96, %zmm8,  %zmm13, %zmm28
    vpternlogq $0x96, %zmm18, %zmm23, %zmm28

    vmovdqa64 %zmm4, %zmm29
    vpternlogq $0x96, %zmm9,  %zmm14, %zmm29
    vpternlogq $0x96, %zmm19, %zmm24, %zmm29

    // Apply Theta D[0..4] directly to columns 0..4 using zmm30 (zero stack spills!)
    vprolq  $1, %zmm26, %zmm30 ; vpxorq %zmm29, %zmm30, %zmm30
    vpxorq  %zmm30, %zmm0,  %zmm0  ; vpxorq %zmm30, %zmm5,  %zmm5
    vpxorq  %zmm30, %zmm10, %zmm10 ; vpxorq %zmm30, %zmm15, %zmm15
    vpxorq  %zmm30, %zmm20, %zmm20

    vprolq  $1, %zmm27, %zmm30 ; vpxorq %zmm25, %zmm30, %zmm30
    vpxorq  %zmm30, %zmm1,  %zmm1  ; vpxorq %zmm30, %zmm6,  %zmm6
    vpxorq  %zmm30, %zmm11, %zmm11 ; vpxorq %zmm30, %zmm16, %zmm16
    vpxorq  %zmm30, %zmm21, %zmm21

    vprolq  $1, %zmm28, %zmm30 ; vpxorq %zmm26, %zmm30, %zmm30
    vpxorq  %zmm30, %zmm2,  %zmm2  ; vpxorq %zmm30, %zmm7,  %zmm7
    vpxorq  %zmm30, %zmm12, %zmm12 ; vpxorq %zmm30, %zmm17, %zmm17
    vpxorq  %zmm30, %zmm22, %zmm22

    vprolq  $1, %zmm29, %zmm30 ; vpxorq %zmm27, %zmm30, %zmm30
    vpxorq  %zmm30, %zmm3,  %zmm3  ; vpxorq %zmm30, %zmm8,  %zmm8
    vpxorq  %zmm30, %zmm13, %zmm13 ; vpxorq %zmm30, %zmm18, %zmm18
    vpxorq  %zmm30, %zmm23, %zmm23

    vprolq  $1, %zmm25, %zmm30 ; vpxorq %zmm28, %zmm30, %zmm30
    vpxorq  %zmm30, %zmm4,  %zmm4  ; vpxorq %zmm30, %zmm9,  %zmm9
    vpxorq  %zmm30, %zmm14, %zmm14 ; vpxorq %zmm30, %zmm19, %zmm19
    vpxorq  %zmm30, %zmm24, %zmm24

    // Rho + Pi along the single 24-cycle (zmm29 saves new zmm10)
    vprolq  $1,  %zmm1,  %zmm29
    vprolq  $44, %zmm6,  %zmm1
    vprolq  $20, %zmm9,  %zmm6
    vprolq  $61, %zmm22, %zmm9
    vprolq  $39, %zmm14, %zmm22
    vprolq  $18, %zmm20, %zmm14
    vprolq  $62, %zmm2,  %zmm20
    vprolq  $43, %zmm12, %zmm2
    vprolq  $25, %zmm13, %zmm12
    vprolq  $8,  %zmm19, %zmm13
    vprolq  $56, %zmm23, %zmm19
    vprolq  $41, %zmm15, %zmm23
    vprolq  $27, %zmm4,  %zmm15
    vprolq  $14, %zmm24, %zmm4
    vprolq  $2,  %zmm21, %zmm24
    vprolq  $55, %zmm8,  %zmm21
    vprolq  $45, %zmm16, %zmm8
    vprolq  $36, %zmm5,  %zmm16
    vprolq  $28, %zmm3,  %zmm5
    vprolq  $21, %zmm18, %zmm3
    vprolq  $15, %zmm17, %zmm18
    vprolq  $10, %zmm11, %zmm17
    vprolq  $6,  %zmm7,  %zmm11
    vprolq  $3,  %zmm10, %zmm7
    vmovdqa64 %zmm29, %zmm10

    // Chi using single-instruction vpternlogq $0xD2:
    //   vpternlogq $0xD2, src2(C), src1(B), dst(A) -> A ^ (~B & C)
    //   Verify truth table: A=4, B=2, C=1 -> (~B & C) true when B=0,C=1 (bits 1, 5):
    //   A ^ (~B & C): 000->0, 001->1, 010->0, 011->0, 100->1, 101->0, 110->1, 111->1 -> 0b11010010 = 0xD2!
    .macro AVX512_CHI r0, r1, r2, r3, r4
        vmovdqa64 \r0, %zmm25 ; vpternlogq $0xD2, \r2, \r1, %zmm25
        vmovdqa64 \r1, %zmm26 ; vpternlogq $0xD2, \r3, \r2, %zmm26
        vmovdqa64 \r2, %zmm27 ; vpternlogq $0xD2, \r4, \r3, %zmm27
        vmovdqa64 \r3, %zmm28 ; vpternlogq $0xD2, \r0, \r4, %zmm28
        vpternlogq $0xD2, \r1, \r0, \r4
        vmovdqa64 %zmm25, \r0
        vmovdqa64 %zmm26, \r1
        vmovdqa64 %zmm27, \r2
        vmovdqa64 %zmm28, \r3
    .endm

    AVX512_CHI %zmm0,  %zmm1,  %zmm2,  %zmm3,  %zmm4
    AVX512_CHI %zmm5,  %zmm6,  %zmm7,  %zmm8,  %zmm9
    AVX512_CHI %zmm10, %zmm11, %zmm12, %zmm13, %zmm14
    AVX512_CHI %zmm15, %zmm16, %zmm17, %zmm18, %zmm19
    AVX512_CHI %zmm20, %zmm21, %zmm22, %zmm23, %zmm24

    // Iota
    vpxorq  (%rsi){1to8}, %zmm0, %zmm0
    addq    $8, %rsi
    decl    %ecx
    jnz     L_avx512_k8_round

    vmovdqu64 %zmm0,   (0*64)(%rdi)
    vmovdqu64 %zmm1,   (1*64)(%rdi)
    vmovdqu64 %zmm2,   (2*64)(%rdi)
    vmovdqu64 %zmm3,   (3*64)(%rdi)
    vmovdqu64 %zmm4,   (4*64)(%rdi)
    vmovdqu64 %zmm5,   (5*64)(%rdi)
    vmovdqu64 %zmm6,   (6*64)(%rdi)
    vmovdqu64 %zmm7,   (7*64)(%rdi)
    vmovdqu64 %zmm8,   (8*64)(%rdi)
    vmovdqu64 %zmm9,   (9*64)(%rdi)
    vmovdqu64 %zmm10, (10*64)(%rdi)
    vmovdqu64 %zmm11, (11*64)(%rdi)
    vmovdqu64 %zmm12, (12*64)(%rdi)
    vmovdqu64 %zmm13, (13*64)(%rdi)
    vmovdqu64 %zmm14, (14*64)(%rdi)
    vmovdqu64 %zmm15, (15*64)(%rdi)
    vmovdqu64 %zmm16, (16*64)(%rdi)
    vmovdqu64 %zmm17, (17*64)(%rdi)
    vmovdqu64 %zmm18, (18*64)(%rdi)
    vmovdqu64 %zmm19, (19*64)(%rdi)
    vmovdqu64 %zmm20, (20*64)(%rdi)
    vmovdqu64 %zmm21, (21*64)(%rdi)
    vmovdqu64 %zmm22, (22*64)(%rdi)
    vmovdqu64 %zmm23, (23*64)(%rdi)
    vmovdqu64 %zmm24, (24*64)(%rdi)
    vzeroupper
    ret
#endif // __AVX512F__

    .section .rodata
    .p2align 4
L_x86_keccak_rc:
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

#endif // __x86_64__ && __AVX2__

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
