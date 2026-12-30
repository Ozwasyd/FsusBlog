// Hand-written x86_64 AVX2 ML-DSA-65 (FIPS 204, q=8380417, n=256) PointwiseMulAcc & NTT/InvNTT kernels.
// Uses 8-wide AVX2 32x32->64 signed Montgomery reduction (vpmuldq / vpsubq / vpblendd).
// System V AMD64 ABI; strictly constant-time (zero secret-dependent branches or memory accesses).

#if defined(__x86_64__)

#if defined(__APPLE__)
#define SYM(name) _##name
#else
#define SYM(name) name
#endif

    .text
    .p2align 4

// 8-wide 32-bit signed Montgomery multiply: dst = mont_mul(va, vb)
// q = 8380417 in ymm15, qinv = 58728449 in ymm14; clobbers ymm10..ymm13
.macro AVX2_DSA_MONTMUL dst, va, vb
    // Even lanes (0, 2, 4, 6)
    vpmuldq \vb, \va, %ymm10
    vpmuldq %ymm14, %ymm10, %ymm11
    vpmuldq %ymm15, %ymm11, %ymm11
    vpsubq  %ymm11, %ymm10, %ymm10  // result in bits [63:32] of each 64-bit lane
    vpsrlq  $32, %ymm10, %ymm10     // move even results to lanes 0, 2, 4, 6

    // Odd lanes (1, 3, 5, 7)
    vpsrlq  $32, \va, %ymm12
    vpsrlq  $32, \vb, %ymm13
    vpmuldq %ymm13, %ymm12, %ymm12
    vpmuldq %ymm14, %ymm12, %ymm13
    vpmuldq %ymm15, %ymm13, %ymm13
    vpsubq  %ymm13, %ymm12, %ymm12  // odd results already sit in lanes 1, 3, 5, 7!

    vpblendd $0xAA, %ymm12, %ymm10, \dst
.endm

// -----------------------------------------------------------------------------
// void fsus_mldsa_pointwise_acc_avx2(int32_t r[256], const int32_t a[256], const int32_t b[256], int accumulate)
//   rdi = r, rsi = a, rdx = b, ecx = accumulate
// -----------------------------------------------------------------------------
    .globl SYM(fsus_mldsa_pointwise_acc_avx2)
SYM(fsus_mldsa_pointwise_acc_avx2):
    vpbroadcastd L_dsa_q(%rip), %ymm15
    vpbroadcastd L_dsa_qinv(%rip), %ymm14
    xorl    %eax, %eax

    .p2align 4
L_avx2_dsa_pw:
    vmovdqu (%rsi, %rax), %ymm0
    vmovdqu (%rdx, %rax), %ymm1
    AVX2_DSA_MONTMUL %ymm2, %ymm0, %ymm1

    vmovdqu 32(%rsi, %rax), %ymm3
    vmovdqu 32(%rdx, %rax), %ymm4
    AVX2_DSA_MONTMUL %ymm5, %ymm3, %ymm4

    testl   %ecx, %ecx
    jz      L_avx2_dsa_pw_store
    vpaddd  (%rdi, %rax), %ymm2, %ymm2
    vpaddd  32(%rdi, %rax), %ymm5, %ymm5
L_avx2_dsa_pw_store:
    vmovdqu %ymm2, (%rdi, %rax)
    vmovdqu %ymm5, 32(%rdi, %rax)
    addq    $64, %rax
    cmpq    $1024, %rax
    jne     L_avx2_dsa_pw

    vzeroupper
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_ntt_avx2(int32_t a[256], const int32_t* zetas)
//   rdi = a[256], rsi = zetas[256] (FIPS 204 standard order zetas[1..255])
//   3-pass fused AVX2 NTT: Pass 1 (len=128,64,32), Pass 2 (len=16,8), Pass 3 (len=4,2,1)
//   -> cuts memory traffic from 6 passes to 3 passes (-50%)!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_ntt_avx2)
SYM(fsus_mldsa_ntt_avx2):
    vpbroadcastd L_dsa_q(%rip), %ymm15
    vpbroadcastd L_dsa_qinv(%rip), %ymm14

    .macro AVX2_DSA_CT_BFLY u, v
        AVX2_DSA_MONTMUL %ymm8, \v, %ymm9
        vpsubd  %ymm8, \u, \v
        vpaddd  %ymm8, \u, \u
    .endm

    // Pass 1: Fused layers len = 128, 64, 32 (8 YMM vectors resident across 3 stages, 4 iters!)
    xorq    %rax, %rax
    .p2align 4
L_avx2_dsa_ntt_p1:
    vmovdqu    (%rdi, %rax), %ymm0
    vmovdqu 128(%rdi, %rax), %ymm1
    vmovdqu 256(%rdi, %rax), %ymm2
    vmovdqu 384(%rdi, %rax), %ymm3
    vmovdqu 512(%rdi, %rax), %ymm4
    vmovdqu 640(%rdi, %rax), %ymm5
    vmovdqu 768(%rdi, %rax), %ymm6
    vmovdqu 896(%rdi, %rax), %ymm7

    // len = 128: zetas[1]
    vpbroadcastd 4(%rsi), %ymm9
    AVX2_DSA_CT_BFLY %ymm0, %ymm4
    AVX2_DSA_CT_BFLY %ymm1, %ymm5
    AVX2_DSA_CT_BFLY %ymm2, %ymm6
    AVX2_DSA_CT_BFLY %ymm3, %ymm7

    // len = 64: zetas[2..3]
    vpbroadcastd 8(%rsi), %ymm9
    AVX2_DSA_CT_BFLY %ymm0, %ymm2
    AVX2_DSA_CT_BFLY %ymm1, %ymm3
    vpbroadcastd 12(%rsi), %ymm9
    AVX2_DSA_CT_BFLY %ymm4, %ymm6
    AVX2_DSA_CT_BFLY %ymm5, %ymm7

    // len = 32: zetas[4..7]
    vpbroadcastd 16(%rsi), %ymm9
    AVX2_DSA_CT_BFLY %ymm0, %ymm1
    vpbroadcastd 20(%rsi), %ymm9
    AVX2_DSA_CT_BFLY %ymm2, %ymm3
    vpbroadcastd 24(%rsi), %ymm9
    AVX2_DSA_CT_BFLY %ymm4, %ymm5
    vpbroadcastd 28(%rsi), %ymm9
    AVX2_DSA_CT_BFLY %ymm6, %ymm7

    vmovdqu %ymm0,    (%rdi, %rax)
    vmovdqu %ymm1, 128(%rdi, %rax)
    vmovdqu %ymm2, 256(%rdi, %rax)
    vmovdqu %ymm3, 384(%rdi, %rax)
    vmovdqu %ymm4, 512(%rdi, %rax)
    vmovdqu %ymm5, 640(%rdi, %rax)
    vmovdqu %ymm6, 768(%rdi, %rax)
    vmovdqu %ymm7, 896(%rdi, %rax)
    addq    $32, %rax
    cmpq    $128, %rax
    jne     L_avx2_dsa_ntt_p1

    // Pass 2: Fused layers len = 16, 8 (4 YMM vectors resident per 32-coeff block, 8 blocks!)
L_avx2_dsa_ntt_p2_entry:
    xorq    %r8, %r8
    .p2align 4
L_avx2_dsa_ntt_p2:
    movq    %r8, %rax
    shlq    $7, %rax                // 128 * b bytes (32 int32_t)
    vmovdqu   (%rdi, %rax), %ymm0
    vmovdqu 32(%rdi, %rax), %ymm1
    vmovdqu 64(%rdi, %rax), %ymm2
    vmovdqu 96(%rdi, %rax), %ymm3

    // len = 16: zetas[8 + b]
    vpbroadcastd 32(%rsi, %r8, 4), %ymm9
    AVX2_DSA_CT_BFLY %ymm0, %ymm2
    AVX2_DSA_CT_BFLY %ymm1, %ymm3

    // len = 8: zetas[16 + 2*b .. +1]
    vpbroadcastd 64(%rsi, %r8, 8), %ymm9
    AVX2_DSA_CT_BFLY %ymm0, %ymm1
    vpbroadcastd 68(%rsi, %r8, 8), %ymm9
    AVX2_DSA_CT_BFLY %ymm2, %ymm3

    vmovdqu %ymm0,   (%rdi, %rax)
    vmovdqu %ymm1, 32(%rdi, %rax)
    vmovdqu %ymm2, 64(%rdi, %rax)
    vmovdqu %ymm3, 96(%rdi, %rax)
    incq    %r8
    cmpq    $8, %r8
    jne     L_avx2_dsa_ntt_p2

    // Layers len = 4, 2, 1 fused IN-REGISTERS per 16-coeff block (16 blocks, 2 YMM regs each!)
    xorq    %r10, %r10              // block b = 0..15
L_avx2_dsa_ntt_tail:
    movq    %r10, %rax
    shlq    $6, %rax                // 64 * b bytes (16 int32_t)
    vmovdqu (%rdi, %rax), %ymm0     // [c0..c7]
    vmovdqu 32(%rdi, %rax), %ymm1   // [c8..c15]

    // Layer len = 4: zetas[32 + 2*b .. +1]
    vperm2i128 $0x20, %ymm1, %ymm0, %ymm4  // [c0..c3, c8..c11]
    vperm2i128 $0x31, %ymm1, %ymm0, %ymm5  // [c4..c7, c12..c15]
    vpbroadcastd 128(%rsi, %r10, 8), %xmm9
    vpbroadcastd 132(%rsi, %r10, 8), %xmm6
    vinserti128  $1, %xmm6, %ymm9, %ymm9
    AVX2_DSA_MONTMUL %ymm2, %ymm5, %ymm9
    vpsubd  %ymm2, %ymm4, %ymm5
    vpaddd  %ymm2, %ymm4, %ymm4
    vperm2i128 $0x20, %ymm5, %ymm4, %ymm0
    vperm2i128 $0x31, %ymm5, %ymm4, %ymm1

    // Layer len = 2: 4 zetas at zetas[64 + 4*b .. +3]
    // vpunpcklqdq(ymm0, ymm1) -> lane0: [c0,c1, c8,c9], lane1: [c4,c5, c12,c13]
    // vpunpckhqdq(ymm0, ymm1) -> lane0: [c2,c3, c10,c11], lane1: [c6,c7, c14,c15]
    vpunpcklqdq %ymm1, %ymm0, %ymm4
    vpunpckhqdq %ymm1, %ymm0, %ymm5
    movq    %r10, %rcx
    shlq    $4, %rcx                // 16 * b
    vmovdqu 256(%rsi, %rcx), %xmm6  // [z0, z1, z2, z3]
    // Build ymm9 = [z0,z0, z2,z2 | z1,z1, z3,z3]
    vpshufd $0xA0, %xmm6, %xmm7     // [z0,z0, z2,z2]? Wait: 0xA0 = (0,0,2,2)! YES!
    vpshufd $0xF5, %xmm6, %xmm8     // (1,1,3,3) = [z1,z1, z3,z3]! YES!
    vinserti128 $1, %xmm8, %ymm7, %ymm9
    AVX2_DSA_MONTMUL %ymm2, %ymm5, %ymm9
    vpsubd  %ymm2, %ymm4, %ymm5
    vpaddd  %ymm2, %ymm4, %ymm4
    vpunpcklqdq %ymm5, %ymm4, %ymm0
    vpunpckhqdq %ymm5, %ymm4, %ymm1

    // Layer len = 1: 8 zetas at zetas[128 + 8*b .. +7]
    // Within each 128-bit lane: vpshufd $0xD8 -> [c0,c2, c1,c3]
    // vpunpcklqdq(y0', y1') -> lane0: [c0,c2, c8,c10], lane1: [c4,c6, c12,c14]
    // vpunpckhqdq(y0', y1') -> lane0: [c1,c3, c9,c11], lane1: [c5,c7, c13,c15]
    vpshufd $0xD8, %ymm0, %ymm6
    vpshufd $0xD8, %ymm1, %ymm7
    vpunpcklqdq %ymm7, %ymm6, %ymm4
    vpunpckhqdq %ymm7, %ymm6, %ymm5
    movq    %r10, %rcx
    shlq    $5, %rcx                // 32 * b
    vmovdqu 512(%rsi, %rcx), %xmm6  // [z0,z1,z2,z3]
    vmovdqu 528(%rsi, %rcx), %xmm7  // [z4,z5,z6,z7]
    vpunpcklqdq %xmm7, %xmm6, %xmm9 // [z0,z1, z4,z5]
    vpunpckhqdq %xmm7, %xmm6, %xmm8 // [z2,z3, z6,z7]
    vinserti128 $1, %xmm8, %ymm9, %ymm9
    AVX2_DSA_MONTMUL %ymm2, %ymm5, %ymm9
    vpsubd  %ymm2, %ymm4, %ymm5
    vpaddd  %ymm2, %ymm4, %ymm4
    vpunpcklqdq %ymm5, %ymm4, %ymm6
    vpunpckhqdq %ymm5, %ymm4, %ymm7
    vpshufd $0xD8, %ymm6, %ymm0
    vpshufd $0xD8, %ymm7, %ymm1

    vmovdqu %ymm0, (%rdi, %rax)
    vmovdqu %ymm1, 32(%rdi, %rax)
    incq    %r10
    cmpq    $16, %r10
    jne     L_avx2_dsa_ntt_tail

    vzeroupper
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_ntt_out_avx2(int32_t dst[256], const int32_t src[256], const int32_t* zetas)
//   rdi = dst, rsi = src, rdx = zetas. Out-of-place Pass 1 (eliminates 5 KiB memcpy/attempt!)
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_ntt_out_avx2)
SYM(fsus_mldsa_ntt_out_avx2):
    vpbroadcastd L_dsa_q(%rip), %ymm15
    vpbroadcastd L_dsa_qinv(%rip), %ymm14
    xorq    %rax, %rax
    .p2align 4
L_avx2_dsa_ntt_out_p1:
    vmovdqu    (%rsi, %rax), %ymm0
    vmovdqu 128(%rsi, %rax), %ymm1
    vmovdqu 256(%rsi, %rax), %ymm2
    vmovdqu 384(%rsi, %rax), %ymm3
    vmovdqu 512(%rsi, %rax), %ymm4
    vmovdqu 640(%rsi, %rax), %ymm5
    vmovdqu 768(%rsi, %rax), %ymm6
    vmovdqu 896(%rsi, %rax), %ymm7

    // len = 128: zetas[1]
    vpbroadcastd 4(%rdx), %ymm9
    AVX2_DSA_CT_BFLY %ymm0, %ymm4
    AVX2_DSA_CT_BFLY %ymm1, %ymm5
    AVX2_DSA_CT_BFLY %ymm2, %ymm6
    AVX2_DSA_CT_BFLY %ymm3, %ymm7

    // len = 64: zetas[2..3]
    vpbroadcastd 8(%rdx), %ymm9
    AVX2_DSA_CT_BFLY %ymm0, %ymm2
    AVX2_DSA_CT_BFLY %ymm1, %ymm3
    vpbroadcastd 12(%rdx), %ymm9
    AVX2_DSA_CT_BFLY %ymm4, %ymm6
    AVX2_DSA_CT_BFLY %ymm5, %ymm7

    // len = 32: zetas[4..7]
    vpbroadcastd 16(%rdx), %ymm9
    AVX2_DSA_CT_BFLY %ymm0, %ymm1
    vpbroadcastd 20(%rdx), %ymm9
    AVX2_DSA_CT_BFLY %ymm2, %ymm3
    vpbroadcastd 24(%rdx), %ymm9
    AVX2_DSA_CT_BFLY %ymm4, %ymm5
    vpbroadcastd 28(%rdx), %ymm9
    AVX2_DSA_CT_BFLY %ymm6, %ymm7

    vmovdqu %ymm0,    (%rdi, %rax)
    vmovdqu %ymm1, 128(%rdi, %rax)
    vmovdqu %ymm2, 256(%rdi, %rax)
    vmovdqu %ymm3, 384(%rdi, %rax)
    vmovdqu %ymm4, 512(%rdi, %rax)
    vmovdqu %ymm5, 640(%rdi, %rax)
    vmovdqu %ymm6, 768(%rdi, %rax)
    vmovdqu %ymm7, 896(%rdi, %rax)
    addq    $32, %rax
    cmpq    $128, %rax
    jne     L_avx2_dsa_ntt_out_p1

    movq    %rdx, %rsi
    jmp     L_avx2_dsa_ntt_p2_entry

// -----------------------------------------------------------------------------
// void fsus_mldsa_pointwise_invntt_avx2(
//     int32_t out[256], const int32_t a[256], const int32_t c[256], const int32_t* inv_zetas)
//   rdi = out, rsi = a, rdx = c, rcx = inv_zetas
//   Fuses 8-wide Montgomery pointwise products into the InvNTT len=1/2/4 head.
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_pointwise_invntt_avx2)
SYM(fsus_mldsa_pointwise_invntt_avx2):
    vpbroadcastd L_dsa_q(%rip), %ymm15
    vpbroadcastd L_dsa_qinv(%rip), %ymm14
    movq    %rdi, %r11
    movq    %rcx, %r8
    leaq    L_avx2_dsa_intt_plain_ret(%rip), %r9
    xorq    %r10, %r10
L_avx2_dsa_pw_intt_head:
    movq    %r10, %rax
    shlq    $6, %rax
    vmovdqu (%rsi, %rax), %ymm0
    vmovdqu 32(%rsi, %rax), %ymm1
    vmovdqu (%rdx, %rax), %ymm2
    vmovdqu 32(%rdx, %rax), %ymm3
    AVX2_DSA_MONTMUL %ymm0, %ymm0, %ymm2
    AVX2_DSA_MONTMUL %ymm1, %ymm1, %ymm3

    vpshufd $0xD8, %ymm0, %ymm6
    vpshufd $0xD8, %ymm1, %ymm7
    vpunpcklqdq %ymm7, %ymm6, %ymm4
    vpunpckhqdq %ymm7, %ymm6, %ymm5
    movq    %r10, %rcx
    shlq    $5, %rcx
    vmovdqu (%r8, %rcx), %xmm6
    vmovdqu 16(%r8, %rcx), %xmm7
    vpunpcklqdq %xmm7, %xmm6, %xmm9
    vpunpckhqdq %xmm7, %xmm6, %xmm8
    vinserti128 $1, %xmm8, %ymm9, %ymm9
    vpsubd  %ymm5, %ymm4, %ymm2
    vpaddd  %ymm5, %ymm4, %ymm4
    AVX2_DSA_MONTMUL %ymm5, %ymm2, %ymm9
    vpunpcklqdq %ymm5, %ymm4, %ymm6
    vpunpckhqdq %ymm5, %ymm4, %ymm7
    vpshufd $0xD8, %ymm6, %ymm0
    vpshufd $0xD8, %ymm7, %ymm1

    vpunpcklqdq %ymm1, %ymm0, %ymm4
    vpunpckhqdq %ymm1, %ymm0, %ymm5
    movq    %r10, %rcx
    shlq    $4, %rcx
    vmovdqu 512(%r8, %rcx), %xmm6
    vpshufd $0xA0, %xmm6, %xmm7
    vpshufd $0xF5, %xmm6, %xmm8
    vinserti128 $1, %xmm8, %ymm7, %ymm9
    vpsubd  %ymm5, %ymm4, %ymm2
    vpaddd  %ymm5, %ymm4, %ymm4
    AVX2_DSA_MONTMUL %ymm5, %ymm2, %ymm9
    vpunpcklqdq %ymm5, %ymm4, %ymm0
    vpunpckhqdq %ymm5, %ymm4, %ymm1

    vperm2i128 $0x20, %ymm1, %ymm0, %ymm4
    vperm2i128 $0x31, %ymm1, %ymm0, %ymm5
    vpbroadcastd 768(%r8, %r10, 8), %xmm9
    vpbroadcastd 772(%r8, %r10, 8), %xmm6
    vinserti128  $1, %xmm6, %ymm9, %ymm9
    vpsubd  %ymm5, %ymm4, %ymm2
    vpaddd  %ymm5, %ymm4, %ymm4
    AVX2_DSA_MONTMUL %ymm5, %ymm2, %ymm9
    vperm2i128 $0x20, %ymm5, %ymm4, %ymm0
    vperm2i128 $0x31, %ymm5, %ymm4, %ymm1

    vmovdqu %ymm0, (%r11, %rax)
    vmovdqu %ymm1, 32(%r11, %rax)
    incq    %r10
    cmpq    $16, %r10
    jne     L_avx2_dsa_pw_intt_head

    movq    %r11, %rdi
    movq    %r8, %rsi
    xorq    %r8, %r8
    jmp     L_avx2_dsa_intt_p2

// -----------------------------------------------------------------------------
// void fsus_mldsa_invntt_avx2(int32_t a[256], const int32_t* inv_zetas)
//   inv_zetas[0..254] = -zetas[255..1], inv_zetas[255] = 41978
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_invntt_avx2)
SYM(fsus_mldsa_invntt_avx2):
    vpbroadcastd L_dsa_q(%rip), %ymm15
    vpbroadcastd L_dsa_qinv(%rip), %ymm14
    leaq    L_avx2_dsa_intt_plain_ret(%rip), %r9

    // Fused layers len = 1, 2, 4 per 16-coeff block (16 blocks)
    xorq    %r10, %r10
L_avx2_dsa_intt_head:
    movq    %r10, %rax
    shlq    $6, %rax
    vmovdqu (%rdi, %rax), %ymm0
    vmovdqu 32(%rdi, %rax), %ymm1

    // Layer len = 1: inv_zetas[8*b .. +7]
    vpshufd $0xD8, %ymm0, %ymm6
    vpshufd $0xD8, %ymm1, %ymm7
    vpunpcklqdq %ymm7, %ymm6, %ymm4
    vpunpckhqdq %ymm7, %ymm6, %ymm5
    movq    %r10, %rcx
    shlq    $5, %rcx
    vmovdqu (%rsi, %rcx), %xmm6
    vmovdqu 16(%rsi, %rcx), %xmm7
    vpunpcklqdq %xmm7, %xmm6, %xmm9
    vpunpckhqdq %xmm7, %xmm6, %xmm8
    vinserti128 $1, %xmm8, %ymm9, %ymm9
    vpsubd  %ymm5, %ymm4, %ymm2
    vpaddd  %ymm5, %ymm4, %ymm4
    AVX2_DSA_MONTMUL %ymm5, %ymm2, %ymm9
    vpunpcklqdq %ymm5, %ymm4, %ymm6
    vpunpckhqdq %ymm5, %ymm4, %ymm7
    vpshufd $0xD8, %ymm6, %ymm0
    vpshufd $0xD8, %ymm7, %ymm1

    // Layer len = 2: inv_zetas[128 + 4*b .. +3]
    vpunpcklqdq %ymm1, %ymm0, %ymm4
    vpunpckhqdq %ymm1, %ymm0, %ymm5
    movq    %r10, %rcx
    shlq    $4, %rcx
    vmovdqu 512(%rsi, %rcx), %xmm6
    vpshufd $0xA0, %xmm6, %xmm7
    vpshufd $0xF5, %xmm6, %xmm8
    vinserti128 $1, %xmm8, %ymm7, %ymm9
    vpsubd  %ymm5, %ymm4, %ymm2
    vpaddd  %ymm5, %ymm4, %ymm4
    AVX2_DSA_MONTMUL %ymm5, %ymm2, %ymm9
    vpunpcklqdq %ymm5, %ymm4, %ymm0
    vpunpckhqdq %ymm5, %ymm4, %ymm1

    // Layer len = 4: inv_zetas[192 + 2*b .. +1]
    vperm2i128 $0x20, %ymm1, %ymm0, %ymm4
    vperm2i128 $0x31, %ymm1, %ymm0, %ymm5
    vpbroadcastd 768(%rsi, %r10, 8), %xmm9
    vpbroadcastd 772(%rsi, %r10, 8), %xmm6
    vinserti128  $1, %xmm6, %ymm9, %ymm9
    vpsubd  %ymm5, %ymm4, %ymm2
    vpaddd  %ymm5, %ymm4, %ymm4
    AVX2_DSA_MONTMUL %ymm5, %ymm2, %ymm9
    vperm2i128 $0x20, %ymm5, %ymm4, %ymm0
    vperm2i128 $0x31, %ymm5, %ymm4, %ymm1

    vmovdqu %ymm0, (%rdi, %rax)
    vmovdqu %ymm1, 32(%rdi, %rax)
    incq    %r10
    cmpq    $16, %r10
    jne     L_avx2_dsa_intt_head

    .macro AVX2_DSA_GS_BFLY u, v
        vpsubd  \v, \u, %ymm8
        vpaddd  \v, \u, \u
        AVX2_DSA_MONTMUL \v, %ymm8, %ymm9
    .endm

    .macro AVX2_DSA_GS_FINAL u, v
        vpsubd  \v, \u, %ymm10
        vpaddd  \v, \u, \u
        vmovdqa %ymm10, \v
        AVX2_DSA_MONTMUL \u, \u, %ymm9
        AVX2_DSA_MONTMUL \v, \v, %ymm8
    .endm

    // Pass 2: Fused layers len = 8, 16 (4 YMM vectors resident per 32-coeff block, 8 blocks!)
    xorq    %r8, %r8
    .p2align 4
L_avx2_dsa_intt_p2:
    movq    %r8, %rax
    shlq    $7, %rax                // 128 * b bytes (32 int32_t)
    vmovdqu   (%rdi, %rax), %ymm0
    vmovdqu 32(%rdi, %rax), %ymm1
    vmovdqu 64(%rdi, %rax), %ymm2
    vmovdqu 96(%rdi, %rax), %ymm3

    // len = 8: inv_zetas[224 + 2*b .. +1]
    vpbroadcastd 896(%rsi, %r8, 8), %ymm9
    AVX2_DSA_GS_BFLY %ymm0, %ymm1
    vpbroadcastd 900(%rsi, %r8, 8), %ymm9
    AVX2_DSA_GS_BFLY %ymm2, %ymm3

    // len = 16: inv_zetas[240 + b]
    vpbroadcastd 960(%rsi, %r8, 4), %ymm9
    AVX2_DSA_GS_BFLY %ymm0, %ymm2
    AVX2_DSA_GS_BFLY %ymm1, %ymm3

    vmovdqu %ymm0,   (%rdi, %rax)
    vmovdqu %ymm1, 32(%rdi, %rax)
    vmovdqu %ymm2, 64(%rdi, %rax)
    vmovdqu %ymm3, 96(%rdi, %rax)
    incq    %r8
    cmpq    $8, %r8
    jne     L_avx2_dsa_intt_p2

    // Pass 3: Fused layers len = 32, 64, 128 + final scale by f = inv_zetas[255] = 41978 (4 iters!)
    xorq    %rax, %rax
    .p2align 4
L_avx2_dsa_intt_p3:
    vmovdqu    (%rdi, %rax), %ymm0
    vmovdqu 128(%rdi, %rax), %ymm1
    vmovdqu 256(%rdi, %rax), %ymm2
    vmovdqu 384(%rdi, %rax), %ymm3
    vmovdqu 512(%rdi, %rax), %ymm4
    vmovdqu 640(%rdi, %rax), %ymm5
    vmovdqu 768(%rdi, %rax), %ymm6
    vmovdqu 896(%rdi, %rax), %ymm7

    // len = 32: inv_zetas[248..251]
    vpbroadcastd  992(%rsi), %ymm9
    AVX2_DSA_GS_BFLY %ymm0, %ymm1
    vpbroadcastd  996(%rsi), %ymm9
    AVX2_DSA_GS_BFLY %ymm2, %ymm3
    vpbroadcastd 1000(%rsi), %ymm9
    AVX2_DSA_GS_BFLY %ymm4, %ymm5
    vpbroadcastd 1004(%rsi), %ymm9
    AVX2_DSA_GS_BFLY %ymm6, %ymm7

    // len = 64: inv_zetas[252..253]
    vpbroadcastd 1008(%rsi), %ymm9
    AVX2_DSA_GS_BFLY %ymm0, %ymm2
    AVX2_DSA_GS_BFLY %ymm1, %ymm3
    vpbroadcastd 1012(%rsi), %ymm9
    AVX2_DSA_GS_BFLY %ymm4, %ymm6
    AVX2_DSA_GS_BFLY %ymm5, %ymm7

    // len = 128 + scale by f: inv_zetas[254] = mont_reduce((-z[1])*f), inv_zetas[255] = f
    vpbroadcastd 1016(%rsi), %ymm8
    vpbroadcastd 1020(%rsi), %ymm9
    AVX2_DSA_GS_FINAL %ymm0, %ymm4
    AVX2_DSA_GS_FINAL %ymm1, %ymm5
    AVX2_DSA_GS_FINAL %ymm2, %ymm6
    AVX2_DSA_GS_FINAL %ymm3, %ymm7

    vmovdqu %ymm0,    (%rdi, %rax)
    vmovdqu %ymm1, 128(%rdi, %rax)
    vmovdqu %ymm2, 256(%rdi, %rax)
    vmovdqu %ymm3, 384(%rdi, %rax)
    vmovdqu %ymm4, 512(%rdi, %rax)
    vmovdqu %ymm5, 640(%rdi, %rax)
    vmovdqu %ymm6, 768(%rdi, %rax)
    vmovdqu %ymm7, 896(%rdi, %rax)
    addq    $32, %rax
    cmpq    $128, %rax
    jne     L_avx2_dsa_intt_p3

    jmp     *%r9

L_avx2_dsa_intt_plain_ret:
    vzeroupper
    ret

// Freeze one InvNTT YMM from (-q, q) into [0, q), matching the AVX2 C++ path.
.macro AVX2_DSA_FREEZE dst, src
    vpbroadcastd L_dsa_half(%rip), %ymm11
    vpaddd  %ymm11, \src, %ymm10
    vpsrad  $23, %ymm10, %ymm10
    vpmulld %ymm15, %ymm10, %ymm10
    vpsubd  %ymm10, \src, \dst
    vpsrad  $31, \dst, %ymm10
    vpand   %ymm15, %ymm10, %ymm10
    vpaddd  %ymm10, \dst, \dst
    vpsubd  %ymm15, \dst, \dst
    vpsrad  $31, \dst, %ymm10
    vpand   %ymm15, %ymm10, %ymm10
    vpaddd  %ymm10, \dst, \dst
.endm

.macro AVX2_DSA_REDUCE32 dst, src
    vpbroadcastd L_dsa_half(%rip), %ymm11
    vpaddd  %ymm11, \src, %ymm10
    vpsrad  $23, %ymm10, %ymm10
    vpmulld %ymm15, %ymm10, %ymm10
    vpsubd  %ymm10, \src, \dst
.endm

// Decompose 8 frozen coeffs in \src into w0 at \w0mem and 4 packed w1 bytes at (\w1ptr).
.macro AVX2_DSA_DECOMPOSE_PACK src, w0mem, w1ptr
    vpbroadcastd L_dsa_127(%rip), %ymm11
    vpaddd  %ymm11, \src, %ymm8
    vpsrad  $7, %ymm8, %ymm8
    vpbroadcastd L_dsa_1025(%rip), %ymm11
    vpmulld %ymm11, %ymm8, %ymm8
    vpbroadcastd L_dsa_2p21(%rip), %ymm11
    vpaddd  %ymm11, %ymm8, %ymm8
    vpsrad  $22, %ymm8, %ymm8
    vpbroadcastd L_dsa_15(%rip), %ymm11
    vpand   %ymm11, %ymm8, %ymm8
    vpbroadcastd L_dsa_2g2(%rip), %ymm11
    vpmulld %ymm11, %ymm8, %ymm10
    vpsubd  %ymm10, \src, %ymm10
    vpbroadcastd L_dsa_qhalf(%rip), %ymm11
    vpsubd  %ymm10, %ymm11, %ymm11
    vpsrad  $31, %ymm11, %ymm11
    vpand   %ymm15, %ymm11, %ymm11
    vpsubd  %ymm11, %ymm10, %ymm10
    vmovdqu %ymm10, \w0mem
    vmovdqu %ymm8, (%rsp)
    movl    (%rsp), %eax
    movl    4(%rsp), %ecx
    shll    $4, %ecx
    orl     %ecx, %eax
    movb    %al, (\w1ptr)
    movl    8(%rsp), %eax
    movl    12(%rsp), %ecx
    shll    $4, %ecx
    orl     %ecx, %eax
    movb    %al, 1(\w1ptr)
    movl    16(%rsp), %eax
    movl    20(%rsp), %ecx
    shll    $4, %ecx
    orl     %ecx, %eax
    movb    %al, 2(\w1ptr)
    movl    24(%rsp), %eax
    movl    28(%rsp), %ecx
    shll    $4, %ecx
    orl     %ecx, %eax
    movb    %al, 3(\w1ptr)
.endm

.macro AVX2_DSA_CHKNORM_ACC src, acc, boundm1
    vpabsd  \src, %ymm10
    vpcmpgtd \boundm1, %ymm10, %ymm10
    vpor    %ymm10, \acc, \acc
.endm

// -----------------------------------------------------------------------------
// void fsus_mldsa_invntt_decompose_pack_w1_avx2(
//     int32_t w[256], int32_t w0[256], uint8_t out_w1_128[128], const int32_t* inv_zetas)
//   rdi = w, rsi = w0, rdx = out_w1_128, rcx = inv_zetas
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_invntt_decompose_pack_w1_avx2)
SYM(fsus_mldsa_invntt_decompose_pack_w1_avx2):
    pushq   %r12
    pushq   %r13
    subq    $32, %rsp
    movq    %rsi, %r12
    movq    %rdx, %r13
    movq    %rcx, %rsi
    vpbroadcastd L_dsa_q(%rip), %ymm15
    vpbroadcastd L_dsa_qinv(%rip), %ymm14
    leaq    L_avx2_dsa_intt_decompose_tail(%rip), %r9
    xorq    %r10, %r10
    jmp     L_avx2_dsa_intt_head

L_avx2_dsa_intt_decompose_tail:
    xorq    %r8, %r8
    .p2align 4
L_avx2_dsa_decompose_loop:
    vmovdqu (%rdi, %r8), %ymm0
    AVX2_DSA_FREEZE %ymm1, %ymm0
    movq    %r8, %rax
    shrq    $3, %rax
    leaq    (%r13, %rax), %rdx
    AVX2_DSA_DECOMPOSE_PACK %ymm1, (%r12, %r8), %rdx
    addq    $32, %r8
    cmpq    $1024, %r8
    jne     L_avx2_dsa_decompose_loop
    addq    $32, %rsp
    popq    %r13
    popq    %r12
    vzeroupper
    ret

// -----------------------------------------------------------------------------
// int fsus_mldsa_pointwise_invntt_chknorm_avx2(
//     int32_t out[256], const int32_t a[256], const int32_t c[256],
//     const int32_t* inv_zetas, int32_t bound)
//   rdi = out, rsi = a, rdx = c, rcx = inv_zetas, r8d = bound
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_pointwise_invntt_chknorm_avx2)
SYM(fsus_mldsa_pointwise_invntt_chknorm_avx2):
    pushq   %r12
    movl    %r8d, %r12d
    vpbroadcastd L_dsa_q(%rip), %ymm15
    vpbroadcastd L_dsa_qinv(%rip), %ymm14
    movq    %rdi, %r11
    movq    %rcx, %r8
    leaq    L_avx2_dsa_intt_chknorm_tail(%rip), %r9
    xorq    %r10, %r10
    jmp     L_avx2_dsa_pw_intt_head

L_avx2_dsa_intt_chknorm_tail:
    leal    -1(%r12d), %eax
    vmovd   %eax, %xmm2
    vpbroadcastd %xmm2, %ymm2
    vpxor   %ymm3, %ymm3, %ymm3
    xorq    %rax, %rax
    .p2align 4
L_avx2_dsa_chknorm_loop:
    vmovdqu (%rdi, %rax), %ymm0
    AVX2_DSA_REDUCE32 %ymm1, %ymm0
    vmovdqu %ymm1, (%rdi, %rax)
    AVX2_DSA_CHKNORM_ACC %ymm1, %ymm3, %ymm2
    addq    $32, %rax
    cmpq    $1024, %rax
    jne     L_avx2_dsa_chknorm_loop
    vptest  %ymm3, %ymm3
    setnz   %al
    movzbl  %al, %eax
    popq    %r12
    vzeroupper
    ret

// -----------------------------------------------------------------------------
// int fsus_mldsa_pointwise_invntt_add_chknorm_avx2(
//     int32_t out[256], const int32_t a[256], const int32_t c[256],
//     const int32_t add_src[256], const int32_t* inv_zetas, int32_t bound)
//   rdi = out, rsi = a, rdx = c, rcx = add_src, r8 = inv_zetas, r9d = bound
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_pointwise_invntt_add_chknorm_avx2)
SYM(fsus_mldsa_pointwise_invntt_add_chknorm_avx2):
    pushq   %r12
    pushq   %r13
    movl    %r9d, %r12d
    movq    %rcx, %r13
    movq    %r8, %rcx
    vpbroadcastd L_dsa_q(%rip), %ymm15
    vpbroadcastd L_dsa_qinv(%rip), %ymm14
    movq    %rdi, %r11
    movq    %rcx, %r8
    leaq    L_avx2_dsa_intt_add_chknorm_tail(%rip), %r9
    xorq    %r10, %r10
    jmp     L_avx2_dsa_pw_intt_head

L_avx2_dsa_intt_add_chknorm_tail:
    leal    -1(%r12d), %eax
    vmovd   %eax, %xmm2
    vpbroadcastd %xmm2, %ymm2
    vpxor   %ymm3, %ymm3, %ymm3
    xorq    %rax, %rax
    .p2align 4
L_avx2_dsa_add_chknorm_loop:
    vmovdqu (%rdi, %rax), %ymm0
    vpaddd  (%r13, %rax), %ymm0, %ymm0
    AVX2_DSA_REDUCE32 %ymm1, %ymm0
    vmovdqu %ymm1, (%rdi, %rax)
    AVX2_DSA_CHKNORM_ACC %ymm1, %ymm3, %ymm2
    addq    $32, %rax
    cmpq    $1024, %rax
    jne     L_avx2_dsa_add_chknorm_loop
    vptest  %ymm3, %ymm3
    setnz   %al
    movzbl  %al, %eax
    popq    %r13
    popq    %r12
    vzeroupper
    ret

// -----------------------------------------------------------------------------
// int fsus_mldsa_pointwise_invntt_sub_chknorm_avx2(
//     int32_t lhs[256], int32_t scratch[256], const int32_t a[256],
//     const int32_t c[256], const int32_t* inv_zetas, int32_t bound)
//   rdi = lhs, rsi = scratch, rdx = a, rcx = c, r8 = inv_zetas, r9d = bound
//   Computes scratch = InvNTT(a * c), then lhs = reduce32(lhs - scratch).
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_pointwise_invntt_sub_chknorm_avx2)
SYM(fsus_mldsa_pointwise_invntt_sub_chknorm_avx2):
    pushq   %r12
    pushq   %r13
    movl    %r9d, %r12d
    movq    %rdi, %r13
    movq    %rsi, %rdi
    movq    %rdx, %rsi
    movq    %rcx, %rdx
    movq    %r8, %rcx
    vpbroadcastd L_dsa_q(%rip), %ymm15
    vpbroadcastd L_dsa_qinv(%rip), %ymm14
    movq    %rdi, %r11
    movq    %rcx, %r8
    leaq    L_avx2_dsa_intt_sub_chknorm_tail(%rip), %r9
    xorq    %r10, %r10
    jmp     L_avx2_dsa_pw_intt_head

L_avx2_dsa_intt_sub_chknorm_tail:
    leal    -1(%r12d), %eax
    vmovd   %eax, %xmm2
    vpbroadcastd %xmm2, %ymm2
    vpxor   %ymm3, %ymm3, %ymm3
    xorq    %rax, %rax
    .p2align 4
L_avx2_dsa_sub_chknorm_loop:
    vmovdqu (%r13, %rax), %ymm0
    vpsubd  (%rdi, %rax), %ymm0, %ymm0
    AVX2_DSA_REDUCE32 %ymm1, %ymm0
    vmovdqu %ymm1, (%r13, %rax)
    AVX2_DSA_CHKNORM_ACC %ymm1, %ymm3, %ymm2
    addq    $32, %rax
    cmpq    $1024, %rax
    jne     L_avx2_dsa_sub_chknorm_loop
    vptest  %ymm3, %ymm3
    setnz   %al
    movzbl  %al, %eax
    popq    %r13
    popq    %r12
    vzeroupper
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_polyvec_dot5_avx2(int32_t r[256], const int32_t a[5][256], const int32_t b[5][256])
//   rdi = r, rsi = a, rdx = b. Fused 5-way lazy 64-bit dot product with 1 Montgomery reduction!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_polyvec_dot5_avx2)
SYM(fsus_mldsa_polyvec_dot5_avx2):
    vpbroadcastd L_dsa_q(%rip), %ymm15
    vpbroadcastd L_dsa_qinv(%rip), %ymm14
    xorq    %rax, %rax

    .p2align 4
L_avx2_dsa_dot5:
    vmovdqu (%rsi, %rax), %ymm2
    vmovdqu (%rdx, %rax), %ymm3
    vpmuldq %ymm3, %ymm2, %ymm0
    vpsrlq  $32, %ymm2, %ymm2
    vpsrlq  $32, %ymm3, %ymm3
    vpmuldq %ymm3, %ymm2, %ymm1

    .irp disp, 1024, 2048, 3072, 4096
    vmovdqu \disp(%rsi, %rax), %ymm2
    vmovdqu \disp(%rdx, %rax), %ymm3
    vpmuldq %ymm3, %ymm2, %ymm4
    vpaddq  %ymm4, %ymm0, %ymm0
    vpsrlq  $32, %ymm2, %ymm2
    vpsrlq  $32, %ymm3, %ymm3
    vpmuldq %ymm3, %ymm2, %ymm5
    vpaddq  %ymm5, %ymm1, %ymm1
    .endr

    vpmuldq %ymm14, %ymm0, %ymm4
    vpmuldq %ymm15, %ymm4, %ymm4
    vpsubq  %ymm4, %ymm0, %ymm0
    vpsrlq  $32, %ymm0, %ymm0

    vpmuldq %ymm14, %ymm1, %ymm5
    vpmuldq %ymm15, %ymm5, %ymm5
    vpsubq  %ymm5, %ymm1, %ymm1

    vpblendd $0xAA, %ymm1, %ymm0, %ymm0
    vmovdqu %ymm0, (%rdi, %rax)
    addq    $32, %rax
    cmpq    $1024, %rax
    jne     L_avx2_dsa_dot5

    vzeroupper
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_polyvec_dot5_sub_avx2(
//     int32_t r[256], const int32_t a[5][256], const int32_t b[5][256],
//     const int32_t c[256], const int32_t t1[256])
//   rdi = r, rsi = a, rdx = b, rcx = c, r8 = t1.
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_polyvec_dot5_sub_avx2)
SYM(fsus_mldsa_polyvec_dot5_sub_avx2):
    vpbroadcastd L_dsa_q(%rip), %ymm15
    vpbroadcastd L_dsa_qinv(%rip), %ymm14
    xorq    %rax, %rax

    .p2align 4
L_avx2_dsa_dot5s:
    vmovdqu (%rsi, %rax), %ymm2
    vmovdqu (%rdx, %rax), %ymm3
    vpmuldq %ymm3, %ymm2, %ymm0
    vpsrlq  $32, %ymm2, %ymm2
    vpsrlq  $32, %ymm3, %ymm3
    vpmuldq %ymm3, %ymm2, %ymm1

    .irp disp, 1024, 2048, 3072, 4096
    vmovdqu \disp(%rsi, %rax), %ymm2
    vmovdqu \disp(%rdx, %rax), %ymm3
    vpmuldq %ymm3, %ymm2, %ymm4
    vpaddq  %ymm4, %ymm0, %ymm0
    vpsrlq  $32, %ymm2, %ymm2
    vpsrlq  $32, %ymm3, %ymm3
    vpmuldq %ymm3, %ymm2, %ymm5
    vpaddq  %ymm5, %ymm1, %ymm1
    .endr

    vmovdqu (%rcx, %rax), %ymm2
    vmovdqu (%r8,  %rax), %ymm3
    vpmuldq %ymm3, %ymm2, %ymm4
    vpsubq  %ymm4, %ymm0, %ymm0
    vpsrlq  $32, %ymm2, %ymm2
    vpsrlq  $32, %ymm3, %ymm3
    vpmuldq %ymm3, %ymm2, %ymm5
    vpsubq  %ymm5, %ymm1, %ymm1

    vpmuldq %ymm14, %ymm0, %ymm4
    vpmuldq %ymm15, %ymm4, %ymm4
    vpsubq  %ymm4, %ymm0, %ymm0
    vpsrlq  $32, %ymm0, %ymm0

    vpmuldq %ymm14, %ymm1, %ymm5
    vpmuldq %ymm15, %ymm5, %ymm5
    vpsubq  %ymm5, %ymm1, %ymm1

    vpblendd $0xAA, %ymm1, %ymm0, %ymm0
    vmovdqu %ymm0, (%rdi, %rax)
    addq    $32, %rax
    cmpq    $1024, %rax
    jne     L_avx2_dsa_dot5s

    vzeroupper
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_polyvec_dot5_x2_avx2(
//     int32_t r0[256], int32_t r1[256],
//     const int32_t a0[5][256], const int32_t a1[5][256], const int32_t b[5][256])
//   rdi = r0, rsi = r1, rdx = a0, rcx = a1, r8 = b. Reads b[0..4] ONCE for 2 rows!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_polyvec_dot5_x2_avx2)
SYM(fsus_mldsa_polyvec_dot5_x2_avx2):
    vpbroadcastd L_dsa_q(%rip), %ymm15
    vpbroadcastd L_dsa_qinv(%rip), %ymm14
    xorq    %rax, %rax

    .p2align 4
L_avx2_dsa_dot5_x2:
    // j = 0
    vmovdqu (%r8,  %rax), %ymm3     // b_lo
    vpsrlq  $32, %ymm3, %ymm9       // b_hi
    vmovdqu (%rdx, %rax), %ymm2     // a0
    vpmuldq %ymm3, %ymm2, %ymm0
    vpsrlq  $32, %ymm2, %ymm2
    vpmuldq %ymm9, %ymm2, %ymm1
    vmovdqu (%rcx, %rax), %ymm2     // a1
    vpmuldq %ymm3, %ymm2, %ymm6
    vpsrlq  $32, %ymm2, %ymm2
    vpmuldq %ymm9, %ymm2, %ymm7

    .irp disp, 1024, 2048, 3072, 4096
    vmovdqu \disp(%r8,  %rax), %ymm3
    vpsrlq  $32, %ymm3, %ymm9
    vmovdqu \disp(%rdx, %rax), %ymm2
    vpmuldq %ymm3, %ymm2, %ymm4
    vpaddq  %ymm4, %ymm0, %ymm0
    vpsrlq  $32, %ymm2, %ymm2
    vpmuldq %ymm9, %ymm2, %ymm5
    vpaddq  %ymm5, %ymm1, %ymm1
    vmovdqu \disp(%rcx, %rax), %ymm2
    vpmuldq %ymm3, %ymm2, %ymm4
    vpaddq  %ymm4, %ymm6, %ymm6
    vpsrlq  $32, %ymm2, %ymm2
    vpmuldq %ymm9, %ymm2, %ymm5
    vpaddq  %ymm5, %ymm7, %ymm7
    .endr

    // Reduce row 0 (ymm0 even, ymm1 odd)
    vpmuldq %ymm14, %ymm0, %ymm4
    vpmuldq %ymm15, %ymm4, %ymm4
    vpsubq  %ymm4, %ymm0, %ymm0
    vpsrlq  $32, %ymm0, %ymm0
    vpmuldq %ymm14, %ymm1, %ymm5
    vpmuldq %ymm15, %ymm5, %ymm5
    vpsubq  %ymm5, %ymm1, %ymm1
    vpblendd $0xAA, %ymm1, %ymm0, %ymm0
    vmovdqu %ymm0, (%rdi, %rax)

    // Reduce row 1 (ymm6 even, ymm7 odd)
    vpmuldq %ymm14, %ymm6, %ymm4
    vpmuldq %ymm15, %ymm4, %ymm4
    vpsubq  %ymm4, %ymm6, %ymm6
    vpsrlq  $32, %ymm6, %ymm6
    vpmuldq %ymm14, %ymm7, %ymm5
    vpmuldq %ymm15, %ymm5, %ymm5
    vpsubq  %ymm5, %ymm7, %ymm7
    vpblendd $0xAA, %ymm7, %ymm6, %ymm6
    vmovdqu %ymm6, (%rsi, %rax)

    addq    $32, %rax
    cmpq    $1024, %rax
    jne     L_avx2_dsa_dot5_x2

    vzeroupper
    ret

// -----------------------------------------------------------------------------
// void fsus_mldsa_polyvec_dot5_sub_x2_avx2(
//     int32_t r0[256], int32_t r1[256],
//     const int32_t a0[5][256], const int32_t a1[5][256], const int32_t b[5][256],
//     const int32_t c[256], const int32_t t1_0[256], const int32_t t1_1[256])
//   rdi=r0, rsi=r1, rdx=a0, rcx=a1, r8=b, r9=c, 8(%rsp)=t1_0, 16(%rsp)=t1_1 (leaf, 0 pushes!)
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_mldsa_polyvec_dot5_sub_x2_avx2)
SYM(fsus_mldsa_polyvec_dot5_sub_x2_avx2):
    movq    8(%rsp), %r10           // t1_0
    movq    16(%rsp), %r11          // t1_1
    vpbroadcastd L_dsa_q(%rip), %ymm15
    vpbroadcastd L_dsa_qinv(%rip), %ymm14
    xorq    %rax, %rax

    .p2align 4
L_avx2_dsa_dot5s_x2:
    // j = 0
    vmovdqu (%r8,  %rax), %ymm3     // b_lo
    vpsrlq  $32, %ymm3, %ymm9       // b_hi
    vmovdqu (%rdx, %rax), %ymm2     // a0
    vpmuldq %ymm3, %ymm2, %ymm0
    vpsrlq  $32, %ymm2, %ymm2
    vpmuldq %ymm9, %ymm2, %ymm1
    vmovdqu (%rcx, %rax), %ymm2     // a1
    vpmuldq %ymm3, %ymm2, %ymm6
    vpsrlq  $32, %ymm2, %ymm2
    vpmuldq %ymm9, %ymm2, %ymm7

    .irp disp, 1024, 2048, 3072, 4096
    vmovdqu \disp(%r8,  %rax), %ymm3
    vpsrlq  $32, %ymm3, %ymm9
    vmovdqu \disp(%rdx, %rax), %ymm2
    vpmuldq %ymm3, %ymm2, %ymm4
    vpaddq  %ymm4, %ymm0, %ymm0
    vpsrlq  $32, %ymm2, %ymm2
    vpmuldq %ymm9, %ymm2, %ymm5
    vpaddq  %ymm5, %ymm1, %ymm1
    vmovdqu \disp(%rcx, %rax), %ymm2
    vpmuldq %ymm3, %ymm2, %ymm4
    vpaddq  %ymm4, %ymm6, %ymm6
    vpsrlq  $32, %ymm2, %ymm2
    vpmuldq %ymm9, %ymm2, %ymm5
    vpaddq  %ymm5, %ymm7, %ymm7
    .endr

    // Subtract c * t1_0 and c * t1_1 (reads c ONCE for both rows!)
    vmovdqu (%r9,  %rax), %ymm3     // c_lo
    vpsrlq  $32, %ymm3, %ymm9       // c_hi
    vmovdqu (%r10, %rax), %ymm2     // t1_0
    vpmuldq %ymm3, %ymm2, %ymm4
    vpsubq  %ymm4, %ymm0, %ymm0
    vpsrlq  $32, %ymm2, %ymm2
    vpmuldq %ymm9, %ymm2, %ymm5
    vpsubq  %ymm5, %ymm1, %ymm1
    vmovdqu (%r11, %rax), %ymm2     // t1_1
    vpmuldq %ymm3, %ymm2, %ymm4
    vpsubq  %ymm4, %ymm6, %ymm6
    vpsrlq  $32, %ymm2, %ymm2
    vpmuldq %ymm9, %ymm2, %ymm5
    vpsubq  %ymm5, %ymm7, %ymm7

    // Reduce row 0
    vpmuldq %ymm14, %ymm0, %ymm4
    vpmuldq %ymm15, %ymm4, %ymm4
    vpsubq  %ymm4, %ymm0, %ymm0
    vpsrlq  $32, %ymm0, %ymm0
    vpmuldq %ymm14, %ymm1, %ymm5
    vpmuldq %ymm15, %ymm5, %ymm5
    vpsubq  %ymm5, %ymm1, %ymm1
    vpblendd $0xAA, %ymm1, %ymm0, %ymm0
    vmovdqu %ymm0, (%rdi, %rax)

    // Reduce row 1
    vpmuldq %ymm14, %ymm6, %ymm4
    vpmuldq %ymm15, %ymm4, %ymm4
    vpsubq  %ymm4, %ymm6, %ymm6
    vpsrlq  $32, %ymm6, %ymm6
    vpmuldq %ymm14, %ymm7, %ymm5
    vpmuldq %ymm15, %ymm5, %ymm5
    vpsubq  %ymm5, %ymm7, %ymm7
    vpblendd $0xAA, %ymm7, %ymm6, %ymm6
    vmovdqu %ymm6, (%rsi, %rax)

    addq    $32, %rax
    cmpq    $1024, %rax
    jne     L_avx2_dsa_dot5s_x2

    vzeroupper
    ret

#if defined(__APPLE__)
    .section __TEXT,__const
#else
    .section .rodata
#endif
    .p2align 4
L_dsa_q:
    .long 8380417
L_dsa_qinv:
    .long 58728449
L_dsa_half:
    .long 4194304
L_dsa_127:
    .long 127
L_dsa_1025:
    .long 1025
L_dsa_2p21:
    .long 2097152
L_dsa_15:
    .long 15
L_dsa_2g2:
    .long 523776
L_dsa_qhalf:
    .long 4190208

#endif // __x86_64__

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
