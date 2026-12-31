// =============================================================================
// FsusBlogV3 — x86_64 Constant-Time SafeGCD + BMI2/ADX NIST P-256 Montgomery ASM
//   - fsus_safegcd_divsteps62_x86:    62-step branchless CT Bernstein-Yang divsteps (baseline x86_64)
//   - fsus_safegcd_divsteps62_vt_x86: public-input jump-divsteps62 via bsf (baseline x86_64)
//   - fsus_p256_mont_mul_adx:         16-mulx BMI2/ADX P-256 Montgomery multiply + shift-only reduce
//   - fsus_p256_mont_sqr_adx:         10-mulx BMI2/ADX P-256 Montgomery squaring + shift-only reduce
//   - fsus_safegcd_update_fg62_x86:   62-bit SafeGCD f/g matrix update
//   - fsus_safegcd_update_de62_x86:   62-bit SafeGCD d/e matrix update with modular correction
// System V AMD64 ABI; strictly constant-time on all CT entry points.
// =============================================================================

#if defined(__x86_64__)

#if defined(__APPLE__)
#define SYM(name) _##name
#else
#define SYM(name) name
#endif

    .text

// -----------------------------------------------------------------------------
// 1. Constant-Time 62-Step Bernstein-Yang SafeGCD Inner Loop (Baseline x86_64)
// int64_t fsus_safegcd_divsteps62_x86(
//     int64_t zeta, uint64_t f0, uint64_t g0, int64_t out_uvqr[4])
//   rdi = zeta (-delta), rsi = f0, rdx = g0, rcx = out_uvqr
//   Returns updated zeta in rax; stores {u, v, q, r} to out_uvqr[0..3].
//   Zero stack spills, zero secret-dependent branches.
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_safegcd_divsteps62_x86)
SYM(fsus_safegcd_divsteps62_x86):
    pushq   %rbx
    pushq   %rbp
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15

    movl    $1, %r8d                // u = 1
    xorl    %r9d, %r9d              // v = 0
    xorl    %r10d, %r10d            // q = 0
    movl    $1, %r11d               // r = 1
    movl    $62, %r12d              // rem = 62

    .p2align 4
L_divsteps62_x86_loop:
    movq    %rdx, %r13
    andq    $1, %r13
    negq    %r13                    // r13 = c2 = -(g & 1): -1 if g odd, 0 if g even

    movq    %rsi, %rbx
    negq    %rbx                    // rbx = -f
    movq    %r8, %rbp
    negq    %rbp                    // rbp = -u
    movq    %r9, %r14
    negq    %r14                    // r14 = -v

    movq    %rdi, %rax
    sarq    $63, %rax               // rax = c1 = zeta >> 63 (-1 if zeta < 0, 0 else)
    testq   %r13, %rax              // ZF=0 (nz) iff (g odd && zeta < 0)

    movq    %rdx, %r15              // g
    cmovnzq %rbx, %r15              // r15 = g1 = swap ? -f : g
    cmovnzq %rdx, %rsi              // rsi = f  = swap ?  g : f

    movq    %r10, %rbx              // q
    cmovnzq %rbp, %rbx              // rbx = q1 = swap ? -u : q
    cmovnzq %r10, %r8               // r8  = u  = swap ?  q : u

    movq    %r11, %rbp              // r
    cmovnzq %r14, %rbp              // rbp = r1 = swap ? -v : r
    cmovnzq %r11, %r9               // r9  = v  = swap ?  r : v

    movq    %rdi, %rax
    notq    %rax                    // rax = ~zeta = -1 - zeta (preserves flags)
    leaq    -1(%rdi), %rdi          // rdi = zeta - 1 (preserves flags)
    cmovnzq %rax, %rdi              // rdi = swap ? ~zeta : (zeta - 1)

    movq    %rsi, %rax
    andq    %r13, %rax              // f & c2
    leaq    (%r15, %rax), %rdx
    shrq    $1, %rdx                // g = (g1 + (f & c2)) >> 1

    movq    %r8, %rax
    andq    %r13, %rax              // u & c2
    leaq    (%rbx, %rax), %r10      // q = q1 + (u & c2)

    movq    %r9, %rax
    andq    %r13, %rax              // v & c2
    leaq    (%rbp, %rax), %r11      // r = r1 + (v & c2)

    addq    %r8, %r8                // u <<= 1
    addq    %r9, %r9                // v <<= 1
    decl    %r12d
    jnz     L_divsteps62_x86_loop

    movq    %r8,   0(%rcx)
    movq    %r9,   8(%rcx)
    movq    %r10, 16(%rcx)
    movq    %r11, 24(%rcx)
    movq    %rdi, %rax

    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbp
    popq    %rbx
    ret

// -----------------------------------------------------------------------------
// 2. Public-Input Variable-Time Jump-Divsteps62 (Exact Bit-Identical to CT)
//    Collapses runs of k = min(rem, ctz(g)) even steps in 1 bsf + shift!
//    PUBLIC INPUTS ONLY — NEVER call on secret keys or nonces!
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_safegcd_divsteps62_vt_x86)
SYM(fsus_safegcd_divsteps62_vt_x86):
    pushq   %rbx
    pushq   %rbp
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15

    movq    %rcx, %r13              // r13 = out_uvqr (frees rcx for variable shifts)
    movl    $1, %r8d                // u = 1
    xorl    %r9d, %r9d              // v = 0
    xorl    %r10d, %r10d            // q = 0
    movl    $1, %r11d               // r = 1
    movl    $62, %r12d              // rem = 62

    .p2align 4
L_divsteps62_vt_x86_loop:
    bsfq    %rdx, %rcx              // ZF=1 if g == 0, else rcx = ctz(g)
    cmovzq  %r12, %rcx              // if g == 0: k = rem
    cmpq    %r12, %rcx
    cmovaq  %r12, %rcx              // k = min(ctz(g), rem) in [0..62]
    subq    %rcx, %rdi              // zeta -= k
    shrq    %cl, %rdx               // g >>= k
    shlq    %cl, %r8                // u <<= k
    shlq    %cl, %r9                // v <<= k
    subq    %rcx, %r12              // rem -= k
    jz      L_divsteps62_vt_x86_done

    // g is guaranteed odd and rem >= 1; branchless swap iff zeta < 0 (SF=1)
    movq    %rsi, %rbx
    negq    %rbx                    // -f
    movq    %r8, %rbp
    negq    %rbp                    // -u
    movq    %r9, %r14
    negq    %r14                    // -v
    movq    %rdi, %rax
    notq    %rax                    // ~zeta
    leaq    -1(%rdi), %rcx          // zeta - 1

    testq   %rdi, %rdi              // SF=1 (s) iff zeta < 0
    movq    %rdx, %r15
    cmovsq  %rbx, %r15              // g1 = swap ? -f : g
    cmovsq  %rdx, %rsi              // f  = swap ?  g : f
    movq    %r10, %rbx
    cmovsq  %rbp, %rbx              // q1 = swap ? -u : q
    cmovsq  %r10, %r8               // u  = swap ?  q : u
    movq    %r11, %rbp
    cmovsq  %r14, %rbp              // r1 = swap ? -v : r
    cmovsq  %r11, %r9               // v  = swap ?  r : v
    movq    %rcx, %rdi
    cmovsq  %rax, %rdi              // zeta = swap ? ~zeta : zeta - 1

    leaq    (%r15, %rsi), %rdx
    shrq    $1, %rdx                // g = (g1 + f) >> 1
    leaq    (%rbx, %r8), %r10       // q = q1 + u
    leaq    (%rbp, %r9), %r11       // r = r1 + v
    addq    %r8, %r8                // u <<= 1
    addq    %r9, %r9                // v <<= 1
    decq    %r12
    jnz     L_divsteps62_vt_x86_loop

L_divsteps62_vt_x86_done:
    movq    %r8,   0(%r13)
    movq    %r9,   8(%r13)
    movq    %r10, 16(%r13)
    movq    %r11, 24(%r13)
    movq    %rdi, %rax

    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbp
    popq    %rbx
    ret

// -----------------------------------------------------------------------------
// Shift-only single Montgomery reduction step for NIST P-256:
//   P256_P = 2^256 - 2^224 + 2^192 + 2^96 - 1
//   Input:  (m, l1, l2, l3)
//   Output: (l1, l2, l3, m) = ((m, l1, l2, l3) + m * P256_P) / 2^64
//   Clobbers: rax, rbx, rcx
// -----------------------------------------------------------------------------
.macro P256_MONT_REDUCE_STEP m, l1, l2, l3
    movq    \m, %rax
    shlq    $32, %rax               // s0 = m << 32
    movq    \m, %rbx
    shrq    $32, %rbx               // s1 = m >> 32
    movq    \m, %rcx
    subq    %rax, %rcx              // lo = m - s0; CF = bw
    sbbq    %rbx, \m                // hi = m - s1 - bw
    addq    %rax, \l1
    adcq    %rbx, \l2
    adcq    %rcx, \l3
    adcq    $0, \m
.endm

// Finalize 512-bit Montgomery reduction:
//   Input:  (r8..r11) = low 256 bits, (r12..r15) = high 256 bits, rdi = out[4]
//   Output: stores (t * R^-1 mod P256_P) into 0(%rdi)..24(%rdi)
.macro P256_MONT_REDUCE_FINISH dst_ptr
    P256_MONT_REDUCE_STEP %r8,  %r9,  %r10, %r11
    P256_MONT_REDUCE_STEP %r9,  %r10, %r11, %r8
    P256_MONT_REDUCE_STEP %r10, %r11, %r8,  %r9
    P256_MONT_REDUCE_STEP %r11, %r8,  %r9,  %r10

    xorl    %edx, %edx
    addq    %r12, %r8
    adcq    %r13, %r9
    adcq    %r14, %r10
    adcq    %r15, %r11
    adcq    $0, %rdx                // carry in {0, 1}

    movl    $0xFFFFFFFF, %esi       // p1 = 0x00000000FFFFFFFF
    movabsq $0xFFFFFFFF00000001, %rbp // p3 = 0xFFFFFFFF00000001
    movq    %r8,  %rax
    movq    %r9,  %rbx
    movq    %r10, %rcx
    movq    %r11, %r12
    subq    $-1, %rax
    sbbq    %rsi, %rbx
    sbbq    $0, %rcx
    sbbq    %rbp, %r12
    sbbq    $0, %rdx
    cmovncq %rax, %r8
    cmovncq %rbx, %r9
    cmovncq %rcx, %r10
    cmovncq %r12, %r11

    movq    %r8,   0(\dst_ptr)
    movq    %r9,   8(\dst_ptr)
    movq    %r10, 16(\dst_ptr)
    movq    %r11, 24(\dst_ptr)
.endm

// -----------------------------------------------------------------------------
// 3. BMI2 + ADX NIST P-256 Montgomery Multiply (16 mulx + dual carry chains)
// void fsus_p256_mont_mul_adx(uint64_t out[4], const uint64_t a[4], const uint64_t b[4])
//   rdi = out, rsi = a, rdx = b
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_p256_mont_mul_adx)
SYM(fsus_p256_mont_mul_adx):
    pushq   %rbx
    pushq   %rbp
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15

    movq    %rdx, %rcx              // rcx = b

    // Row 0: b[0] * a[0..3] -> (r8..r12)
    movq    0(%rcx), %rdx
    mulx    0(%rsi), %r8, %r9
    mulx    8(%rsi), %rax, %r10
    addq    %rax, %r9
    mulx    16(%rsi), %rax, %r11
    adcq    %rax, %r10
    mulx    24(%rsi), %rax, %r12
    adcq    %rax, %r11
    adcq    $0, %r12

    // Row 1: + b[1] * a[0..3] -> (r9..r13)
    xorl    %r13d, %r13d
    movq    8(%rcx), %rdx
    mulx    0(%rsi), %rax, %rbx
    adcxq   %rax, %r9
    adoxq   %rbx, %r10
    mulx    8(%rsi), %rax, %rbx
    adcxq   %rax, %r10
    adoxq   %rbx, %r11
    mulx    16(%rsi), %rax, %rbx
    adcxq   %rax, %r11
    adoxq   %rbx, %r12
    mulx    24(%rsi), %rax, %rbx
    adcxq   %rax, %r12
    adoxq   %rbx, %r13
    movl    $0, %eax
    adcxq   %rax, %r13

    // Row 2: + b[2] * a[0..3] -> (r10..r14)
    xorl    %r14d, %r14d
    movq    16(%rcx), %rdx
    mulx    0(%rsi), %rax, %rbx
    adcxq   %rax, %r10
    adoxq   %rbx, %r11
    mulx    8(%rsi), %rax, %rbx
    adcxq   %rax, %r11
    adoxq   %rbx, %r12
    mulx    16(%rsi), %rax, %rbx
    adcxq   %rax, %r12
    adoxq   %rbx, %r13
    mulx    24(%rsi), %rax, %rbx
    adcxq   %rax, %r13
    adoxq   %rbx, %r14
    movl    $0, %eax
    adcxq   %rax, %r14

    // Row 3: + b[3] * a[0..3] -> (r11..r15)
    xorl    %r15d, %r15d
    movq    24(%rcx), %rdx
    mulx    0(%rsi), %rax, %rbx
    adcxq   %rax, %r11
    adoxq   %rbx, %r12
    mulx    8(%rsi), %rax, %rbx
    adcxq   %rax, %r12
    adoxq   %rbx, %r13
    mulx    16(%rsi), %rax, %rbx
    adcxq   %rax, %r13
    adoxq   %rbx, %r14
    mulx    24(%rsi), %rax, %rbx
    adcxq   %rax, %r14
    adoxq   %rbx, %r15
    movl    $0, %eax
    adcxq   %rax, %r15

    P256_MONT_REDUCE_FINISH %rdi

    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbp
    popq    %rbx
    ret

// -----------------------------------------------------------------------------
// 4. BMI2 + ADX NIST P-256 Montgomery Squaring (10 mulx + shift-only reduce)
// void fsus_p256_mont_sqr_adx(uint64_t out[4], const uint64_t a[4])
//   rdi = out, rsi = a
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_p256_mont_sqr_adx)
SYM(fsus_p256_mont_sqr_adx):
    pushq   %rbx
    pushq   %rbp
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15

    // Off-diagonal products: a0*(a1,a2,a3) + a1*(a2,a3) + a2*a3 -> (r9..r14)
    movq    0(%rsi), %rdx
    mulx    8(%rsi), %r9, %r10
    mulx    16(%rsi), %rax, %r11
    addq    %rax, %r10
    mulx    24(%rsi), %rax, %r12
    adcq    %rax, %r11
    adcq    $0, %r12

    xorl    %r13d, %r13d
    movq    8(%rsi), %rdx
    mulx    16(%rsi), %rax, %rbx
    adcxq   %rax, %r11
    adoxq   %rbx, %r12
    mulx    24(%rsi), %rax, %rbx
    adcxq   %rax, %r12
    adoxq   %rbx, %r13
    movl    $0, %eax
    adcxq   %rax, %r13

    movq    16(%rsi), %rdx
    mulx    24(%rsi), %rax, %r14
    addq    %rax, %r13
    adcq    $0, %r14

    // Double off-diagonal sum -> (r9..r15)
    xorl    %r15d, %r15d
    adcxq   %r9,  %r9
    adcxq   %r10, %r10
    adcxq   %r11, %r11
    adcxq   %r12, %r12
    adcxq   %r13, %r13
    adcxq   %r14, %r14
    adcxq   %r15, %r15

    // Add 4 diagonal squares a0^2, a1^2, a2^2, a3^2 into (r8..r15)
    movq    0(%rsi), %rdx
    mulx    %rdx, %r8, %rax
    addq    %rax, %r9

    movq    8(%rsi), %rdx
    mulx    %rdx, %rax, %rbx
    adcq    %rax, %r10
    adcq    %rbx, %r11

    movq    16(%rsi), %rdx
    mulx    %rdx, %rax, %rbx
    adcq    %rax, %r12
    adcq    %rbx, %r13

    movq    24(%rsi), %rdx
    mulx    %rdx, %rax, %rbx
    adcq    %rax, %r14
    adcq    %rbx, %r15

    P256_MONT_REDUCE_FINISH %rdi

    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbp
    popq    %rbx
    ret

// -----------------------------------------------------------------------------
// 5. Constant-time 62-bit SafeGCD matrix updates.
//    Signed 64x64 -> 128 products, then arithmetic >>= 62. No secret branches.
// -----------------------------------------------------------------------------
.macro S62_MUL_ACC acc_lo, acc_hi, x, y
    movq    \x, %rax
    imulq   \y
    addq    %rax, \acc_lo
    adcq    %rdx, \acc_hi
.endm

.macro S62_SHR62 acc_lo, acc_hi
    shrdq   $62, \acc_hi, \acc_lo
    sarq    $62, \acc_hi
.endm

    .p2align 4
    .globl SYM(fsus_safegcd_update_fg62_x86)
SYM(fsus_safegcd_update_fg62_x86):
    pushq   %rbx
    pushq   %rbp
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15

    movq    %rdi, %r12              // f
    movq    %rsi, %r13              // g
    movq    0(%rdx), %r8            // u
    movq    8(%rdx), %r9            // v
    movq    16(%rdx), %r10          // q
    movq    24(%rdx), %r11          // r

    movq    %r8, %rax
    imulq   0(%r12)
    movq    %rax, %rbx
    movq    %rdx, %rbp
    S62_MUL_ACC %rbx, %rbp, %r9, 0(%r13)
    S62_SHR62 %rbx, %rbp

    movq    %r10, %rax
    imulq   0(%r12)
    movq    %rax, %r14
    movq    %rdx, %r15
    S62_MUL_ACC %r14, %r15, %r11, 0(%r13)
    S62_SHR62 %r14, %r15

    movq    $0x3fffffffffffffff, %rsi

    .irp idx, 1, 2, 3, 4
    S62_MUL_ACC %rbx, %rbp, %r8, (\idx*8)(%r12)
    S62_MUL_ACC %rbx, %rbp, %r9, (\idx*8)(%r13)
    movq    %rbx, %rax
    andq    %rsi, %rax
    movq    %rax, ((\idx-1)*8)(%r12)
    S62_SHR62 %rbx, %rbp

    S62_MUL_ACC %r14, %r15, %r10, (\idx*8)(%r12)
    S62_MUL_ACC %r14, %r15, %r11, (\idx*8)(%r13)
    movq    %r14, %rax
    andq    %rsi, %rax
    movq    %rax, ((\idx-1)*8)(%r13)
    S62_SHR62 %r14, %r15
    .endr

    movq    %rbx, 32(%r12)
    movq    %r14, 32(%r13)

    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbp
    popq    %rbx
    ret

    .p2align 4
    .globl SYM(fsus_safegcd_update_de62_x86)
SYM(fsus_safegcd_update_de62_x86):
    pushq   %rbx
    pushq   %rbp
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15
    subq    $72, %rsp

    movq    %rdi, 0(%rsp)           // d
    movq    %rsi, 8(%rsp)           // e
    movq    %rcx, 16(%rsp)          // mod
    movq    %r8,  24(%rsp)          // inv62
    movq    0(%rdx), %r8            // u
    movq    8(%rdx), %r9            // v
    movq    16(%rdx), %r10          // q
    movq    24(%rdx), %r11          // r
    movq    %r8,  32(%rsp)
    movq    %r9,  40(%rsp)
    movq    %r10, 48(%rsp)
    movq    %r11, 56(%rsp)

    movq    0(%rsp), %rdi
    movq    8(%rsp), %rsi
    movq    32(%rdi), %rax
    sarq    $63, %rax               // sd
    movq    32(%rsi), %rcx
    sarq    $63, %rcx               // se
    movq    32(%rsp), %rbx
    andq    %rax, %rbx
    movq    40(%rsp), %rbp
    andq    %rcx, %rbp
    addq    %rbp, %rbx              // md_shift
    movq    48(%rsp), %rbp
    andq    %rax, %rbp
    movq    56(%rsp), %r12
    andq    %rcx, %r12
    addq    %r12, %rbp              // me_shift
    movq    %rbx, 64(%rsp)          // save md_shift; reuse later

    movq    32(%rsp), %rax
    imulq   0(%rdi)
    movq    %rax, %r12
    movq    %rdx, %r13
    S62_MUL_ACC %r12, %r13, 40(%rsp), 0(%rsi)   // cd

    movq    48(%rsp), %rax
    imulq   0(%rdi)
    movq    %rax, %r14
    movq    %rdx, %r15
    S62_MUL_ACC %r14, %r15, 56(%rsp), 0(%rsi)   // ce

    movq    16(%rsp), %rcx
    movabsq $0x3fffffffffffffff, %r10
    movq    64(%rsp), %rax
    imulq   0(%rcx)
    addq    %r12, %rax
    andq    %r10, %rax                          // td
    imulq   24(%rsp)
    andq    %r10, %rax
    movq    64(%rsp), %rbx
    subq    %rax, %rbx                          // md
    movq    %rbx, 64(%rsp)

    movq    %rbp, %rax
    imulq   0(%rcx)
    addq    %r14, %rax
    andq    %r10, %rax                          // te
    imulq   24(%rsp)
    andq    %r10, %rax
    subq    %rax, %rbp                          // me
    movq    %rbp, %r11

    movq    64(%rsp), %rax
    imulq   0(%rcx)
    addq    %rax, %r12
    adcq    %rdx, %r13
    S62_SHR62 %r12, %r13

    movq    %r11, %rax
    imulq   0(%rcx)
    addq    %rax, %r14
    adcq    %rdx, %r15
    S62_SHR62 %r14, %r15

    movq    $0x3fffffffffffffff, %r10
    movq    $1, %rbp
.Lsafegcd_de_loop:
    movq    0(%rsp), %rdi
    movq    8(%rsp), %rsi
    movq    16(%rsp), %rcx
    S62_MUL_ACC %r12, %r13, 32(%rsp), (%rdi,%rbp,8)
    S62_MUL_ACC %r12, %r13, 40(%rsp), (%rsi,%rbp,8)
    S62_MUL_ACC %r12, %r13, 64(%rsp), (%rcx,%rbp,8)
    movq    %r12, %rax
    andq    %r10, %rax
    movq    %rax, -8(%rdi,%rbp,8)
    S62_SHR62 %r12, %r13

    S62_MUL_ACC %r14, %r15, 48(%rsp), (%rdi,%rbp,8)
    S62_MUL_ACC %r14, %r15, 56(%rsp), (%rsi,%rbp,8)
    S62_MUL_ACC %r14, %r15, %r11, (%rcx,%rbp,8)
    movq    %r14, %rax
    andq    %r10, %rax
    movq    %rax, -8(%rsi,%rbp,8)
    S62_SHR62 %r14, %r15

    incq    %rbp
    cmpq    $5, %rbp
    jne     .Lsafegcd_de_loop

    movq    0(%rsp), %rdi
    movq    8(%rsp), %rsi
    movq    %r12, 32(%rdi)
    movq    %r14, 32(%rsi)

    addq    $72, %rsp
    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbp
    popq    %rbx
    ret

#endif // __x86_64__

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
