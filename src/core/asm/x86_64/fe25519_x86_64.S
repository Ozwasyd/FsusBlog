// Hand-written x86_64 BMI2 + ADX (mulx / adcx / adox) GF(2^255 - 19) field arithmetic.
// System V AMD64 ABI; strictly constant-time (zero secret-dependent branches or memory accesses).
// Exports:
//   - fsus_fe25519_mul_adx(uint64_t out[4], const uint64_t a[4], const uint64_t b[4])
//   - fsus_fe25519_sq_adx(uint64_t out[4], const uint64_t a[4])
//   - fsus_fe25519_sqn_adx(uint64_t out[4], const uint64_t a[4], uint64_t count)
//   - fsus_x25519_ladder_adx(uint64_t x2_out[4], uint64_t z2_out[4],
//                           const uint8_t scalar[32], const uint64_t x1[4])

#if defined(__x86_64__)

#if defined(__APPLE__)
#define SYM(name) _##name
#else
#define SYM(name) name
#endif

    .text
    .p2align 4

// -----------------------------------------------------------------------------
// void fsus_fe25519_mul_adx(uint64_t out[4], const uint64_t a[4], const uint64_t b[4])
//   rdi = out, rsi = a, rdx = b
// -----------------------------------------------------------------------------
    .globl SYM(fsus_fe25519_mul_adx)
SYM(fsus_fe25519_mul_adx):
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

    // Row 1: b[1] * a[0..3] -> accumulate into (r9..r13)
    xorl    %r13d, %r13d            // r13 = 0, clears CF=0 and OF=0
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

    // Row 2: b[2] * a[0..3] -> accumulate into (r10..r14)
    xorl    %r14d, %r14d            // r14 = 0, clears CF=0 and OF=0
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

    // Row 3: b[3] * a[0..3] -> accumulate into (r11..r15)
    xorl    %r15d, %r15d            // r15 = 0, clears CF=0 and OF=0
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

    // Reduce 512-bit product (r8..r15) mod (2^255 - 19) using 2^256 == 38 into (r8..r11)
    movl    $38, %edx
    xorl    %ebp, %ebp              // rbp = 0; clears CF=0 and OF=0
    mulx    %r12, %rax, %rbx
    adcxq   %rax, %r8
    adoxq   %rbx, %r9
    mulx    %r13, %rax, %rbx
    adcxq   %rax, %r9
    adoxq   %rbx, %r10
    mulx    %r14, %rax, %rbx
    adcxq   %rax, %r10
    adoxq   %rbx, %r11
    mulx    %r15, %rax, %rbx
    adcxq   %rax, %r11
    adoxq   %rbp, %rbx              // rbx <= 37 + 1 = 38
    adcxq   %rbp, %rbx              // rbx <= 38 + 1 = 39
    imulq   $38, %rbx, %rbx         // rbx <= 39 * 38 = 1482
    addq    %rbx, %r8
    adcq    %rbp, %r9
    adcq    %rbp, %r10
    adcq    %rbp, %r11
    sbbq    %rax, %rax              // rax = CF ? ~0 : 0 (constant-time)
    andq    $38, %rax               // rax = CF ? 38 : 0
    addq    %rax, %r8               // if CF==1 then r8 < 1482, so r8 + 38 < 1520 (never carries)

    movq    %r8,  0(%rdi)
    movq    %r9,  8(%rdi)
    movq    %r10, 16(%rdi)
    movq    %r11, 24(%rdi)

    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbp
    popq    %rbx
    ret

// -----------------------------------------------------------------------------
// void fsus_fe25519_sq_adx(uint64_t out[4], const uint64_t a[4])
// void fsus_fe25519_sqn_adx(uint64_t out[4], const uint64_t a[4], uint64_t count)
//   rdi = out, rsi = a, rdx = count
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_fe25519_sq_adx)
SYM(fsus_fe25519_sq_adx):
    movl    $1, %edx
    .globl SYM(fsus_fe25519_sqn_adx)
SYM(fsus_fe25519_sqn_adx):
    pushq   %rbx
    pushq   %rbp
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15
    subq    $32, %rsp               // 32 B L1d-hot working limb slot (scrubbed before return)

    movq    0(%rsi),  %r8
    movq    8(%rsi),  %r9
    movq    16(%rsi), %r10
    movq    24(%rsi), %r11
    movq    %rdx, %rcx              // rcx = count
    testq   %rcx, %rcx
    jz      L_fe25519_sqn_store

    movq    %r8,  0(%rsp)
    movq    %r9,  8(%rsp)
    movq    %r10, 16(%rsp)
    movq    %r11, 24(%rsp)

    .p2align 4
L_fe25519_sqn_loop:
    // Off-diagonal cross products: a0*(a1,a2,a3) + a1*(a2,a3) + a2*a3 -> (r9..r14)
    movq    0(%rsp), %rdx
    mulx    8(%rsp),  %r9, %r10
    mulx    16(%rsp), %rax, %r11
    addq    %rax, %r10
    mulx    24(%rsp), %rax, %r12
    adcq    %rax, %r11
    adcq    $0, %r12

    xorl    %r13d, %r13d            // r13 = 0, clears CF=0 and OF=0
    movq    8(%rsp), %rdx
    mulx    16(%rsp), %rax, %rbx
    adcxq   %rax, %r11
    adoxq   %rbx, %r12
    mulx    24(%rsp), %rax, %rbx
    adcxq   %rax, %r12
    adoxq   %rbx, %r13
    movl    $0, %eax
    adcxq   %rax, %r13

    movq    16(%rsp), %rdx
    mulx    24(%rsp), %rax, %r14
    addq    %rax, %r13
    adcq    $0, %r14

    // Double cross products: (r9..r14) <<= 1 -> (r9..r15)
    xorl    %r15d, %r15d            // r15 = 0, clears CF=0 and OF=0
    adcxq   %r9,  %r9
    adcxq   %r10, %r10
    adcxq   %r11, %r11
    adcxq   %r12, %r12
    adcxq   %r13, %r13
    adcxq   %r14, %r14
    adcxq   %r15, %r15

    // Add diagonal squares a0^2, a1^2, a2^2, a3^2 into (r8..r15)
    movq    0(%rsp), %rdx
    mulx    %rdx, %r8, %rax
    addq    %rax, %r9

    movq    8(%rsp), %rdx
    mulx    %rdx, %rax, %rbx
    adcq    %rax, %r10
    adcq    %rbx, %r11

    movq    16(%rsp), %rdx
    mulx    %rdx, %rax, %rbx
    adcq    %rax, %r12
    adcq    %rbx, %r13

    movq    24(%rsp), %rdx
    mulx    %rdx, %rax, %rbx
    adcq    %rax, %r14
    adcq    %rbx, %r15

    // Reduce 512-bit square (r8..r15) mod (2^255 - 19) using 2^256 == 38 into (r8..r11)
    movl    $38, %edx
    xorl    %ebp, %ebp              // rbp = 0; clears CF=0 and OF=0
    mulx    %r12, %rax, %rbx
    adcxq   %rax, %r8
    adoxq   %rbx, %r9
    mulx    %r13, %rax, %rbx
    adcxq   %rax, %r9
    adoxq   %rbx, %r10
    mulx    %r14, %rax, %rbx
    adcxq   %rax, %r10
    adoxq   %rbx, %r11
    mulx    %r15, %rax, %rbx
    adcxq   %rax, %r11
    adoxq   %rbp, %rbx              // rbx <= 37 + 1 = 38
    adcxq   %rbp, %rbx              // rbx <= 38 + 1 = 39
    imulq   $38, %rbx, %rbx         // rbx <= 39 * 38 = 1482
    addq    %rbx, %r8
    adcq    %rbp, %r9
    adcq    %rbp, %r10
    adcq    %rbp, %r11
    sbbq    %rax, %rax              // rax = CF ? ~0 : 0 (constant-time)
    andq    $38, %rax               // rax = CF ? 38 : 0
    addq    %rax, %r8               // if CF==1 then r8 < 1482, so r8 + 38 < 1520 (never carries)

    decq    %rcx
    jz      L_fe25519_sqn_store

    movq    %r8,  0(%rsp)
    movq    %r9,  8(%rsp)
    movq    %r10, 16(%rsp)
    movq    %r11, 24(%rsp)
    jmp     L_fe25519_sqn_loop

L_fe25519_sqn_store:
    movq    %r8,  0(%rdi)
    movq    %r9,  8(%rdi)
    movq    %r10, 16(%rdi)
    movq    %r11, 24(%rdi)

    // Scrub working stack slot (zero secret residue)
    xorl    %eax, %eax
    movq    %rax, 0(%rsp)
    movq    %rax, 8(%rsp)
    movq    %rax, 16(%rsp)
    movq    %rax, 24(%rsp)

    addq    $32, %rsp
    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbp
    popq    %rbx
    ret

// -----------------------------------------------------------------------------
// Local BMI2/ADX helpers for the fused X25519 ladder.
// Callee-saved registers are already preserved by the ladder frame.
// -----------------------------------------------------------------------------
    .p2align 4
L_fe25519_mul_adx:
    movq    %rdx, %rcx
    movq    0(%rcx), %rdx
    mulx    0(%rsi), %r8, %r9
    mulx    8(%rsi), %rax, %r10
    addq    %rax, %r9
    mulx    16(%rsi), %rax, %r11
    adcq    %rax, %r10
    mulx    24(%rsi), %rax, %r12
    adcq    %rax, %r11
    adcq    $0, %r12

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

    movl    $38, %edx
    xorl    %ebp, %ebp
    mulx    %r12, %rax, %rbx
    adcxq   %rax, %r8
    adoxq   %rbx, %r9
    mulx    %r13, %rax, %rbx
    adcxq   %rax, %r9
    adoxq   %rbx, %r10
    mulx    %r14, %rax, %rbx
    adcxq   %rax, %r10
    adoxq   %rbx, %r11
    mulx    %r15, %rax, %rbx
    adcxq   %rax, %r11
    adoxq   %rbp, %rbx
    adcxq   %rbp, %rbx
    imulq   $38, %rbx, %rbx
    addq    %rbx, %r8
    adcq    %rbp, %r9
    adcq    %rbp, %r10
    adcq    %rbp, %r11
    sbbq    %rax, %rax
    andq    $38, %rax
    addq    %rax, %r8

    movq    %r8,  0(%rdi)
    movq    %r9,  8(%rdi)
    movq    %r10, 16(%rdi)
    movq    %r11, 24(%rdi)
    ret

    .p2align 4
L_fe25519_sq_adx:
    subq    $32, %rsp
    movq    0(%rsi), %r8
    movq    8(%rsi), %r9
    movq    16(%rsi), %r10
    movq    24(%rsi), %r11
    movq    %r8,  0(%rsp)
    movq    %r9,  8(%rsp)
    movq    %r10, 16(%rsp)
    movq    %r11, 24(%rsp)

    movq    0(%rsp), %rdx
    mulx    8(%rsp),  %r9, %r10
    mulx    16(%rsp), %rax, %r11
    addq    %rax, %r10
    mulx    24(%rsp), %rax, %r12
    adcq    %rax, %r11
    adcq    $0, %r12

    xorl    %r13d, %r13d
    movq    8(%rsp), %rdx
    mulx    16(%rsp), %rax, %rbx
    adcxq   %rax, %r11
    adoxq   %rbx, %r12
    mulx    24(%rsp), %rax, %rbx
    adcxq   %rax, %r12
    adoxq   %rbx, %r13
    movl    $0, %eax
    adcxq   %rax, %r13

    movq    16(%rsp), %rdx
    mulx    24(%rsp), %rax, %r14
    addq    %rax, %r13
    adcq    $0, %r14

    xorl    %r15d, %r15d
    adcxq   %r9,  %r9
    adcxq   %r10, %r10
    adcxq   %r11, %r11
    adcxq   %r12, %r12
    adcxq   %r13, %r13
    adcxq   %r14, %r14
    adcxq   %r15, %r15

    movq    0(%rsp), %rdx
    mulx    %rdx, %r8, %rax
    addq    %rax, %r9
    movq    8(%rsp), %rdx
    mulx    %rdx, %rax, %rbx
    adcq    %rax, %r10
    adcq    %rbx, %r11
    movq    16(%rsp), %rdx
    mulx    %rdx, %rax, %rbx
    adcq    %rax, %r12
    adcq    %rbx, %r13
    movq    24(%rsp), %rdx
    mulx    %rdx, %rax, %rbx
    adcq    %rax, %r14
    adcq    %rbx, %r15

    movl    $38, %edx
    xorl    %ebp, %ebp
    mulx    %r12, %rax, %rbx
    adcxq   %rax, %r8
    adoxq   %rbx, %r9
    mulx    %r13, %rax, %rbx
    adcxq   %rax, %r9
    adoxq   %rbx, %r10
    mulx    %r14, %rax, %rbx
    adcxq   %rax, %r10
    adoxq   %rbx, %r11
    mulx    %r15, %rax, %rbx
    adcxq   %rax, %r11
    adoxq   %rbp, %rbx
    adcxq   %rbp, %rbx
    imulq   $38, %rbx, %rbx
    addq    %rbx, %r8
    adcq    %rbp, %r9
    adcq    %rbp, %r10
    adcq    %rbp, %r11
    sbbq    %rax, %rax
    andq    $38, %rax
    addq    %rax, %r8

    xorl    %eax, %eax
    movq    %rax, 0(%rsp)
    movq    %rax, 8(%rsp)
    movq    %rax, 16(%rsp)
    movq    %rax, 24(%rsp)
    addq    $32, %rsp

    movq    %r8,  0(%rdi)
    movq    %r9,  8(%rdi)
    movq    %r10, 16(%rdi)
    movq    %r11, 24(%rdi)
    ret

    .p2align 4
L_fe25519_add:
    movq    0(%rsi), %rax
    addq    0(%rdx), %rax
    movq    8(%rsi), %r8
    adcq    8(%rdx), %r8
    movq    16(%rsi), %r9
    adcq    16(%rdx), %r9
    movq    24(%rsi), %r10
    adcq    24(%rdx), %r10
    movl    $0, %r11d
    adcq    $0, %r11
    imulq   $38, %r11, %r11
    addq    %r11, %rax
    adcq    $0, %r8
    adcq    $0, %r9
    adcq    $0, %r10
    movl    $0, %r11d
    adcq    $0, %r11
    imulq   $38, %r11, %r11
    addq    %r11, %rax
    movq    %rax, 0(%rdi)
    movq    %r8,  8(%rdi)
    movq    %r9,  16(%rdi)
    movq    %r10, 24(%rdi)
    ret

    .p2align 4
L_fe25519_sub:
    movq    0(%rsi), %rax
    subq    0(%rdx), %rax
    movq    8(%rsi), %r8
    sbbq    8(%rdx), %r8
    movq    16(%rsi), %r9
    sbbq    16(%rdx), %r9
    movq    24(%rsi), %r10
    sbbq    24(%rdx), %r10
    movl    $0, %r11d
    sbbq    $0, %r11
    andq    $38, %r11
    subq    %r11, %rax
    sbbq    $0, %r8
    sbbq    $0, %r9
    sbbq    $0, %r10
    movl    $0, %r11d
    sbbq    $0, %r11
    andq    $38, %r11
    subq    %r11, %rax
    movq    %rax, 0(%rdi)
    movq    %r8,  8(%rdi)
    movq    %r9,  16(%rdi)
    movq    %r10, 24(%rdi)
    ret

    .p2align 4
L_fe25519_cswap:
    negq    %rdx
    movq    0(%rdi), %rax
    xorq    0(%rsi), %rax
    andq    %rdx, %rax
    xorq    %rax, 0(%rdi)
    xorq    %rax, 0(%rsi)
    movq    8(%rdi), %rax
    xorq    8(%rsi), %rax
    andq    %rdx, %rax
    xorq    %rax, 8(%rdi)
    xorq    %rax, 8(%rsi)
    movq    16(%rdi), %rax
    xorq    16(%rsi), %rax
    andq    %rdx, %rax
    xorq    %rax, 16(%rdi)
    xorq    %rax, 16(%rsi)
    movq    24(%rdi), %rax
    xorq    24(%rsi), %rax
    andq    %rdx, %rax
    xorq    %rax, 24(%rdi)
    xorq    %rax, 24(%rsi)
    ret

    .p2align 4
L_fe25519_mul_a24:
    movl    $121665, %edx
    mulx    0(%rsi), %r8, %r9
    mulx    8(%rsi), %r10, %r11
    addq    %r10, %r9
    mulx    16(%rsi), %r10, %rax
    adcq    %r10, %r11
    mulx    24(%rsi), %r10, %rcx
    adcq    %r10, %rax
    adcq    $0, %rcx
    imulq   $38, %rcx, %rcx
    addq    %rcx, %r8
    adcq    $0, %r9
    adcq    $0, %r11
    adcq    $0, %rax
    movl    $0, %ecx
    adcq    $0, %rcx
    imulq   $38, %rcx, %rcx
    addq    %rcx, %r8
    movq    %r8,  0(%rdi)
    movq    %r9,  8(%rdi)
    movq    %r11, 16(%rdi)
    movq    %rax, 24(%rdi)
    ret

// -----------------------------------------------------------------------------
// void fsus_x25519_ladder_adx(uint64_t x2_out[4], uint64_t z2_out[4],
//                            const uint8_t scalar[32], const uint64_t x1[4])
//   rdi = x2_out, rsi = z2_out, rdx = scalar, rcx = x1
// -----------------------------------------------------------------------------
    .p2align 4
    .globl SYM(fsus_x25519_ladder_adx)
SYM(fsus_x25519_ladder_adx):
    pushq   %rbx
    pushq   %rbp
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15
    subq    $448, %rsp

    movq    %rdi, 416(%rsp)
    movq    %rsi, 424(%rsp)

    movq    0(%rcx), %r8
    movq    8(%rcx), %r9
    movq    16(%rcx), %r10
    movq    24(%rcx), %r11
    movq    %r8,  0(%rsp)
    movq    %r9,  8(%rsp)
    movq    %r10, 16(%rsp)
    movq    %r11, 24(%rsp)
    movq    %r8,  96(%rsp)
    movq    %r9,  104(%rsp)
    movq    %r10, 112(%rsp)
    movq    %r11, 120(%rsp)

    movq    $1, 32(%rsp)
    movq    $0, 40(%rsp)
    movq    $0, 48(%rsp)
    movq    $0, 56(%rsp)
    movq    $0, 64(%rsp)
    movq    $0, 72(%rsp)
    movq    $0, 80(%rsp)
    movq    $0, 88(%rsp)
    movq    $1, 128(%rsp)
    movq    $0, 136(%rsp)
    movq    $0, 144(%rsp)
    movq    $0, 152(%rsp)

    movq    0(%rdx), %r8
    movq    8(%rdx), %r9
    movq    16(%rdx), %r10
    movq    24(%rdx), %r11
    andq    $-8, %r8
    movabsq $0x7fffffffffffffff, %rax
    andq    %rax, %r11
    movabsq $0x4000000000000000, %rax
    orq     %rax, %r11
    movq    %r8,  384(%rsp)
    movq    %r9,  392(%rsp)
    movq    %r10, 400(%rsp)
    movq    %r11, 408(%rsp)

    movl    $254, 432(%rsp)
    movq    $0, 440(%rsp)

    .p2align 4
L_x25519_step:
    movl    432(%rsp), %eax
    movl    %eax, %r12d
    shrl    $3, %eax
    movzbl  384(%rsp,%rax), %eax
    movl    %r12d, %ecx
    andl    $7, %ecx
    shrl    %cl, %eax
    andl    $1, %eax
    xorq    440(%rsp), %rax
    movq    %rax, 440(%rsp)

    leaq    32(%rsp), %rdi
    leaq    96(%rsp), %rsi
    movq    440(%rsp), %rdx
    call    L_fe25519_cswap
    leaq    64(%rsp), %rdi
    leaq    128(%rsp), %rsi
    movq    440(%rsp), %rdx
    call    L_fe25519_cswap
    movl    432(%rsp), %eax
    movl    %eax, %r12d
    shrl    $3, %eax
    movzbl  384(%rsp,%rax), %eax
    movl    %r12d, %ecx
    andl    $7, %ecx
    shrl    %cl, %eax
    andl    $1, %eax
    movq    %rax, 440(%rsp)

    leaq    160(%rsp), %rdi
    leaq    32(%rsp), %rsi
    leaq    64(%rsp), %rdx
    call    L_fe25519_add
    leaq    192(%rsp), %rdi
    leaq    160(%rsp), %rsi
    call    L_fe25519_sq_adx

    leaq    224(%rsp), %rdi
    leaq    32(%rsp), %rsi
    leaq    64(%rsp), %rdx
    call    L_fe25519_sub
    leaq    256(%rsp), %rdi
    leaq    224(%rsp), %rsi
    call    L_fe25519_sq_adx

    leaq    288(%rsp), %rdi
    leaq    192(%rsp), %rsi
    leaq    256(%rsp), %rdx
    call    L_fe25519_sub

    leaq    320(%rsp), %rdi
    leaq    96(%rsp), %rsi
    leaq    128(%rsp), %rdx
    call    L_fe25519_add
    leaq    352(%rsp), %rdi
    leaq    96(%rsp), %rsi
    leaq    128(%rsp), %rdx
    call    L_fe25519_sub

    leaq    160(%rsp), %rdi
    leaq    352(%rsp), %rsi
    leaq    160(%rsp), %rdx
    call    L_fe25519_mul_adx
    leaq    224(%rsp), %rdi
    leaq    320(%rsp), %rsi
    leaq    224(%rsp), %rdx
    call    L_fe25519_mul_adx

    leaq    320(%rsp), %rdi
    leaq    160(%rsp), %rsi
    leaq    224(%rsp), %rdx
    call    L_fe25519_add
    leaq    96(%rsp), %rdi
    leaq    320(%rsp), %rsi
    call    L_fe25519_sq_adx

    leaq    352(%rsp), %rdi
    leaq    160(%rsp), %rsi
    leaq    224(%rsp), %rdx
    call    L_fe25519_sub
    leaq    352(%rsp), %rdi
    leaq    352(%rsp), %rsi
    call    L_fe25519_sq_adx
    leaq    128(%rsp), %rdi
    leaq    0(%rsp), %rsi
    leaq    352(%rsp), %rdx
    call    L_fe25519_mul_adx

    leaq    32(%rsp), %rdi
    leaq    192(%rsp), %rsi
    leaq    256(%rsp), %rdx
    call    L_fe25519_mul_adx

    leaq    320(%rsp), %rdi
    leaq    288(%rsp), %rsi
    call    L_fe25519_mul_a24
    leaq    320(%rsp), %rdi
    leaq    192(%rsp), %rsi
    leaq    320(%rsp), %rdx
    call    L_fe25519_add
    leaq    64(%rsp), %rdi
    leaq    288(%rsp), %rsi
    leaq    320(%rsp), %rdx
    call    L_fe25519_mul_adx

    decl    432(%rsp)
    jns     L_x25519_step

    leaq    32(%rsp), %rdi
    leaq    96(%rsp), %rsi
    movq    440(%rsp), %rdx
    call    L_fe25519_cswap
    leaq    64(%rsp), %rdi
    leaq    128(%rsp), %rsi
    movq    440(%rsp), %rdx
    call    L_fe25519_cswap

    movq    416(%rsp), %rdi
    movq    424(%rsp), %rsi
    movq    32(%rsp), %r8
    movq    40(%rsp), %r9
    movq    48(%rsp), %r10
    movq    56(%rsp), %r11
    movq    %r8,  0(%rdi)
    movq    %r9,  8(%rdi)
    movq    %r10, 16(%rdi)
    movq    %r11, 24(%rdi)
    movq    64(%rsp), %r8
    movq    72(%rsp), %r9
    movq    80(%rsp), %r10
    movq    88(%rsp), %r11
    movq    %r8,  0(%rsi)
    movq    %r9,  8(%rsi)
    movq    %r10, 16(%rsi)
    movq    %r11, 24(%rsi)

    xorl    %eax, %eax
    movq    %rsp, %rdi
    movl    $56, %ecx
    rep stosq

    addq    $448, %rsp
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
