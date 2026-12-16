// Hand-written ARM64 (Apple Silicon / ARMv8-A FEAT_SHA2) SHA-256 multi-block compression kernel.
// Pins all 16 K256 vectors in v16..v31 (zero in-loop constant loads/adrp), software-pipelines
// message schedule + next-block preload + rev32, and saves only d8..d11 (32 B).

#if defined(__aarch64__)
.arch armv8-a+crypto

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
// void fsus_sha256_blocks_arm64(uint32_t state[8], const uint8_t* blocks, size_t nblocks)
//   x0 = state[8], x1 = blocks (64 B each), x2 = nblocks
// -----------------------------------------------------------------------------
    .globl SYM(fsus_sha256_blocks_arm64)
SYM(fsus_sha256_blocks_arm64):
    cbz     x2, L_sha256_done

    stp     d8,  d9,  [sp, #-32]!
    stp     d10, d11, [sp, #16]

    ld1     {v0.4s, v1.4s}, [x0]
    load_sym_addr x3, L_sha256_k
    ld1     {v16.4s, v17.4s, v18.4s, v19.4s}, [x3], #64
    ld1     {v20.4s, v21.4s, v22.4s, v23.4s}, [x3], #64
    ld1     {v24.4s, v25.4s, v26.4s, v27.4s}, [x3], #64
    ld1     {v28.4s, v29.4s, v30.4s, v31.4s}, [x3]

    // Preload first 64-byte message block into v4..v7
    ld1     {v4.16b, v5.16b, v6.16b, v7.16b}, [x1], #64
    rev32   v4.16b, v4.16b
    rev32   v5.16b, v5.16b
    rev32   v6.16b, v6.16b
    rev32   v7.16b, v7.16b

    // 4-round macro with interleaved message schedule and pre-added next round constant:
    //   cur_t already holds (m_cur + k_cur)
    //   Computes next_t = m_next + k_next while running sha256h/sha256h2 and updates m_cur.
    .macro SHA256_R4_SCHED cur_t, next_t, m0, m1, m2, m3, k_next
        sha256su0 \m0\().4s, \m1\().4s
        mov       v10.16b, v0.16b
        sha256h   q0, q1, \cur_t\().4s
        sha256h2  q1, q10, \cur_t\().4s
        add       \next_t\().4s, \m1\().4s, \k_next\().4s
        sha256su1 \m0\().4s, \m2\().4s, \m3\().4s
    .endm

    .p2align 4
L_sha256_blk:
    mov     v2.16b, v0.16b
    mov     v3.16b, v1.16b

    add     v8.4s, v4.4s, v16.4s

    // Rounds 0..47 (12 x 4 rounds with schedule updates)
    SHA256_R4_SCHED v8,  v9,  v4, v5, v6, v7, v17
    SHA256_R4_SCHED v9,  v8,  v5, v6, v7, v4, v18
    SHA256_R4_SCHED v8,  v9,  v6, v7, v4, v5, v19
    SHA256_R4_SCHED v9,  v8,  v7, v4, v5, v6, v20

    SHA256_R4_SCHED v8,  v9,  v4, v5, v6, v7, v21
    SHA256_R4_SCHED v9,  v8,  v5, v6, v7, v4, v22
    SHA256_R4_SCHED v8,  v9,  v6, v7, v4, v5, v23
    SHA256_R4_SCHED v9,  v8,  v7, v4, v5, v6, v24

    SHA256_R4_SCHED v8,  v9,  v4, v5, v6, v7, v25
    SHA256_R4_SCHED v9,  v8,  v5, v6, v7, v4, v26
    SHA256_R4_SCHED v8,  v9,  v6, v7, v4, v5, v27
    SHA256_R4_SCHED v9,  v8,  v7, v4, v5, v6, v28

    // Rounds 48..63: pre-add k13..k15 so v4..v7 are free for next-block preload!
    add     v9.4s,  v5.4s, v29.4s
    add     v11.4s, v6.4s, v30.4s
    add     v5.4s,  v7.4s, v31.4s

    subs    x2, x2, #1
    b.eq    L_sha256_last_tail

    // Pipelined tail + in-order preload of next 64-byte block directly into v4..v7 (0 reorder movs!)
    mov       v10.16b, v0.16b
    sha256h   q0, q1, v8.4s
    sha256h2  q1, q10, v8.4s
    mov       v8.16b, v5.16b        // move t15 -> v8 so v4, v5 are both free immediately!
    ldp       q4, q5, [x1], #32

    mov       v10.16b, v0.16b
    sha256h   q0, q1, v9.4s
    sha256h2  q1, q10, v9.4s
    rev32     v4.16b, v4.16b
    ldp       q6, q7, [x1], #32

    mov       v10.16b, v0.16b
    sha256h   q0, q1, v11.4s
    sha256h2  q1, q10, v11.4s
    rev32     v5.16b, v5.16b
    rev32     v6.16b, v6.16b

    mov       v10.16b, v0.16b
    sha256h   q0, q1, v8.4s
    sha256h2  q1, q10, v8.4s
    rev32     v7.16b, v7.16b

    add     v0.4s, v0.4s, v2.4s
    add     v1.4s, v1.4s, v3.4s
    b       L_sha256_blk

    .p2align 4
L_sha256_last_tail:
    mov       v10.16b, v0.16b
    sha256h   q0, q1, v8.4s
    sha256h2  q1, q10, v8.4s

    mov       v10.16b, v0.16b
    sha256h   q0, q1, v9.4s
    sha256h2  q1, q10, v9.4s

    mov       v10.16b, v0.16b
    sha256h   q0, q1, v11.4s
    sha256h2  q1, q10, v11.4s

    mov       v10.16b, v0.16b
    sha256h   q0, q1, v5.4s
    sha256h2  q1, q10, v5.4s

    add     v0.4s, v0.4s, v2.4s
    add     v1.4s, v1.4s, v3.4s

    st1     {v0.4s, v1.4s}, [x0]

    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #32
L_sha256_done:
    ret

// -----------------------------------------------------------------------------
// void fsus_pbkdf2_hmac_sha256_iter_arm64(
//     uint32_t acc_u[8], const uint32_t ipad_st[8], const uint32_t opad_st[8], uint32_t extra_iters)
//   x0 = acc_u[8] (input: U_1 in host-endian words; output: U_1^...^U_c in host-endian words)
//   x1 = ipad_st[8], x2 = opad_st[8], w3 = extra_iters (iterations - 1)
// Zero memory loads/stores across all iterations: K256 pinned in v16..v31, ipad in v12..v13,
// opad in v14..v15, running XOR accumulator in v2..v3, direct host-word handoff (no rev32).
// -----------------------------------------------------------------------------
    .macro SHA256_PBKDF2_ONE init_abcd, init_efgh
        movi    v6.4s, #0
        mov     v6.s[0], w4             // m2 = {0x80000000, 0, 0, 0}
        movi    v7.4s, #0
        mov     v7.s[3], w5             // m3 = {0, 0, 0, 768}

        mov     v0.16b, \init_abcd\().16b
        mov     v1.16b, \init_efgh\().16b
        add     v8.4s, v4.4s, v16.4s

        SHA256_R4_SCHED v8,  v9,  v4, v5, v6, v7, v17
        SHA256_R4_SCHED v9,  v8,  v5, v6, v7, v4, v18
        SHA256_R4_SCHED v8,  v9,  v6, v7, v4, v5, v19
        SHA256_R4_SCHED v9,  v8,  v7, v4, v5, v6, v20

        SHA256_R4_SCHED v8,  v9,  v4, v5, v6, v7, v21
        SHA256_R4_SCHED v9,  v8,  v5, v6, v7, v4, v22
        SHA256_R4_SCHED v8,  v9,  v6, v7, v4, v5, v23
        SHA256_R4_SCHED v9,  v8,  v7, v4, v5, v6, v24

        SHA256_R4_SCHED v8,  v9,  v4, v5, v6, v7, v25
        SHA256_R4_SCHED v9,  v8,  v5, v6, v7, v4, v26
        SHA256_R4_SCHED v8,  v9,  v6, v7, v4, v5, v27
        SHA256_R4_SCHED v9,  v8,  v7, v4, v5, v6, v28

        add     v9.4s,  v5.4s, v29.4s
        add     v11.4s, v6.4s, v30.4s
        add     v5.4s,  v7.4s, v31.4s

        mov       v10.16b, v0.16b
        sha256h   q0, q1, v8.4s
        sha256h2  q1, q10, v8.4s

        mov       v10.16b, v0.16b
        sha256h   q0, q1, v9.4s
        sha256h2  q1, q10, v9.4s

        mov       v10.16b, v0.16b
        sha256h   q0, q1, v11.4s
        sha256h2  q1, q10, v11.4s

        mov       v10.16b, v0.16b
        sha256h   q0, q1, v5.4s
        sha256h2  q1, q10, v5.4s

        add     v0.4s, v0.4s, \init_abcd\().4s
        add     v1.4s, v1.4s, \init_efgh\().4s
    .endm

    .p2align 4
    .globl SYM(fsus_pbkdf2_hmac_sha256_iter_arm64)
SYM(fsus_pbkdf2_hmac_sha256_iter_arm64):
    cbz     w3, L_pbkdf2_done

    stp     d8,  d9,  [sp, #-64]!
    stp     d10, d11, [sp, #16]
    stp     d12, d13, [sp, #32]
    stp     d14, d15, [sp, #48]

    ld1     {v2.4s, v3.4s}, [x0]
    ld1     {v12.4s, v13.4s}, [x1]
    ld1     {v14.4s, v15.4s}, [x2]

    load_sym_addr x4, L_sha256_k
    ld1     {v16.4s, v17.4s, v18.4s, v19.4s}, [x4], #64
    ld1     {v20.4s, v21.4s, v22.4s, v23.4s}, [x4], #64
    ld1     {v24.4s, v25.4s, v26.4s, v27.4s}, [x4], #64
    ld1     {v28.4s, v29.4s, v30.4s, v31.4s}, [x4]

    mov     w4, #0x80000000
    mov     w5, #768
    mov     v4.16b, v2.16b
    mov     v5.16b, v3.16b

    .p2align 4
L_pbkdf2_loop:
    SHA256_PBKDF2_ONE v12, v13
    mov     v4.16b, v0.16b
    mov     v5.16b, v1.16b

    SHA256_PBKDF2_ONE v14, v15
    eor     v2.16b, v2.16b, v0.16b
    eor     v3.16b, v3.16b, v1.16b
    mov     v4.16b, v0.16b
    mov     v5.16b, v1.16b

    subs    w3, w3, #1
    b.ne    L_pbkdf2_loop

    st1     {v2.4s, v3.4s}, [x0]

    // Scrub secret-derived registers before exit
    movi    v0.16b, #0
    movi    v1.16b, #0
    movi    v2.16b, #0
    movi    v3.16b, #0
    movi    v4.16b, #0
    movi    v5.16b, #0
    movi    v6.16b, #0
    movi    v7.16b, #0
    movi    v8.16b, #0
    movi    v9.16b, #0
    movi    v10.16b, #0
    movi    v11.16b, #0
    movi    v12.16b, #0
    movi    v13.16b, #0
    movi    v14.16b, #0
    movi    v15.16b, #0

    ldp     d14, d15, [sp, #48]
    ldp     d12, d13, [sp, #32]
    ldp     d10, d11, [sp, #16]
    ldp     d8,  d9,  [sp], #64
L_pbkdf2_done:
    ret

#if defined(__APPLE__)
    .section __TEXT,__const
#else
    .section .rodata
#endif
    .p2align 4
L_sha256_k:
    .word 0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5
    .word 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5
    .word 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3
    .word 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174
    .word 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc
    .word 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da
    .word 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7
    .word 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967
    .word 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13
    .word 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85
    .word 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3
    .word 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070
    .word 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5
    .word 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3
    .word 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208
    .word 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2

#endif // __aarch64__

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
