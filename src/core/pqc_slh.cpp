module fsus.pqc;

import std;
import fsus.types;
import fsus.sys;
import fsus.secure_mem;
import fsus.drbg;

namespace fsus::pqc {

// =============================================================================
// FIPS 205: SLH-DSA-SHAKE-192s (n=24, h=63, d=7, h'=9, a=14, k=17, w=16, len=51)
// Uses 4-way batched SHAKE256 for WOTS+ chains and FORS Merkle leaves.
// =============================================================================
namespace {

constexpr std::size_t kN       = 24;
constexpr std::size_t kH       = 63;
constexpr std::size_t kD       = 7;
constexpr std::size_t kHp      = 9;          // h / d = 9 -> 512 leaves per XMSS tree
constexpr std::size_t kA       = 14;         // FORS tree height -> 16384 leaves per FORS tree
constexpr std::size_t kK       = 17;         // FORS trees
constexpr std::size_t kW       = 16;
constexpr std::size_t kLen1    = 48;         // 2 * n
constexpr std::size_t kLen     = 51;         // len1 + len2 (len2 = 3)
constexpr std::size_t kM       = 39;         // ceil(k*a/8)=30 + ceil((h-h')/8)=7 + ceil(h'/8)=2

constexpr std::uint32_t kAdrsWotsHash = 0;
constexpr std::uint32_t kAdrsWotsPk   = 1;
constexpr std::uint32_t kAdrsTree     = 2;
constexpr std::uint32_t kAdrsForsTree = 3;
constexpr std::uint32_t kAdrsForsRoots= 4;
constexpr std::uint32_t kAdrsWotsPrf  = 5;
constexpr std::uint32_t kAdrsForsPrf  = 6;

using Adrs = std::array<std::uint8_t, 32>;
using Node = std::array<std::uint8_t, kN>;

inline void adrs_set_layer(Adrs& a, std::uint32_t v) noexcept { write_u32_be(a.data() + 0, v); }
inline void adrs_set_tree(Adrs& a, std::uint64_t v) noexcept {
    std::memset(a.data() + 4, 0, 4);
    write_u64_be(a.data() + 8, v);
}
inline void adrs_set_type_and_clear(Adrs& a, std::uint32_t t) noexcept {
    write_u32_be(a.data() + 16, t);
    std::memset(a.data() + 20, 0, 12);
}
inline void adrs_set_keypair(Adrs& a, std::uint32_t v) noexcept { write_u32_be(a.data() + 20, v); }
inline void adrs_set_chain(Adrs& a, std::uint32_t v) noexcept { write_u32_be(a.data() + 24, v); }
inline void adrs_set_tree_height(Adrs& a, std::uint32_t v) noexcept { write_u32_be(a.data() + 24, v); }
inline void adrs_set_hash(Adrs& a, std::uint32_t v) noexcept { write_u32_be(a.data() + 28, v); }
inline void adrs_set_tree_index(Adrs& a, std::uint32_t v) noexcept { write_u32_be(a.data() + 28, v); }
inline std::uint32_t adrs_get_keypair(const Adrs& a) noexcept { return read_u32_be(a.data() + 20); }

// FIPS 205 §11.1 SHAKE256 tweakable hashes
void slh_f(const std::uint8_t pk_seed[kN], const Adrs& adrs, const std::uint8_t m1[kN], std::uint8_t out[kN]) noexcept {
    std::array<std::uint8_t, kN + 32 + kN> buf{};
    std::memcpy(buf.data(), pk_seed, kN);
    std::memcpy(buf.data() + kN, adrs.data(), 32);
    std::memcpy(buf.data() + kN + 32, m1, kN);
    shake256(buf, std::span<std::uint8_t>(out, kN));
}

void slh_h(const std::uint8_t pk_seed[kN], const Adrs& adrs, const std::uint8_t left[kN], const std::uint8_t right[kN], std::uint8_t out[kN]) noexcept {
    std::array<std::uint8_t, kN + 32 + 2 * kN> buf{};
    std::memcpy(buf.data(), pk_seed, kN);
    std::memcpy(buf.data() + kN, adrs.data(), 32);
    std::memcpy(buf.data() + kN + 32, left, kN);
    std::memcpy(buf.data() + kN + 32 + kN, right, kN);
    shake256(buf, std::span<std::uint8_t>(out, kN));
}

void slh_prf(const std::uint8_t pk_seed[kN], const std::uint8_t sk_seed[kN], const Adrs& adrs, std::uint8_t out[kN]) noexcept {
    sec::SecretBytes<kN + 32 + kN> buf{};
    std::memcpy(buf.data(), pk_seed, kN);
    std::memcpy(buf.data() + kN, adrs.data(), 32);
    std::memcpy(buf.data() + kN + 32, sk_seed, kN);
    shake256(buf.cspan(), std::span<std::uint8_t>(out, kN));
}

void slh_tl(const std::uint8_t pk_seed[kN], const Adrs& adrs, std::span<const std::uint8_t> ml, std::uint8_t out[kN]) noexcept {
    KeccakSponge sp(136, 0x1Fu);
    sp.absorb(std::span<const std::uint8_t>(pk_seed, kN));
    sp.absorb(adrs);
    sp.absorb(ml);
    sp.squeeze(std::span<std::uint8_t>(out, kN));
}

// Zero-copy 4-way batched F / PRF / H using Shake4x native layout!
inline void slh_f_x4(
    const std::uint8_t pk_seed[kN],
    const Adrs adrs[4],
    const std::uint8_t* in0, const std::uint8_t* in1, const std::uint8_t* in2, const std::uint8_t* in3,
    std::uint8_t* out0, std::uint8_t* out1, std::uint8_t* out2, std::uint8_t* out3) noexcept {
    Shake4x::shake256_x4_80_24(
        pk_seed,
        adrs[0].data(), adrs[1].data(), adrs[2].data(), adrs[3].data(),
        in0, in1, in2, in3,
        out0, out1, out2, out3);
}

inline void slh_prf_x4(
    const std::uint8_t pk_seed[kN], const std::uint8_t sk_seed[kN],
    const Adrs adrs[4],
    std::uint8_t* out0, std::uint8_t* out1, std::uint8_t* out2, std::uint8_t* out3) noexcept {
    Shake4x::shake256_x4_80_24(
        pk_seed,
        adrs[0].data(), adrs[1].data(), adrs[2].data(), adrs[3].data(),
        sk_seed, sk_seed, sk_seed, sk_seed,
        out0, out1, out2, out3);
}

inline void slh_h_x4(
    const std::uint8_t pk_seed[kN],
    const Adrs adrs[4],
    const std::uint8_t* l0, const std::uint8_t* l1, const std::uint8_t* l2, const std::uint8_t* l3,
    const std::uint8_t* r0, const std::uint8_t* r1, const std::uint8_t* r2, const std::uint8_t* r3,
    std::uint8_t* out0, std::uint8_t* out1, std::uint8_t* out2, std::uint8_t* out3) noexcept {
    Shake4x::shake256_x4_104_24(
        pk_seed,
        adrs[0].data(), adrs[1].data(), adrs[2].data(), adrs[3].data(),
        l0, l1, l2, l3,
        r0, r1, r2, r3,
        out0, out1, out2, out3);
}

void wots_chain(
    const std::uint8_t pk_seed[kN], Adrs& adrs,
    std::uint8_t buf[kN], std::uint32_t start, std::uint32_t steps) noexcept {
    for (std::uint32_t i = start; i < start + steps; ++i) {
        adrs_set_hash(adrs, i);
        slh_f(pk_seed, adrs, buf, buf);
    }
}

void wots_base16_lengths(const std::uint8_t msg[kN], std::uint32_t lengths[kLen]) noexcept {
    std::uint32_t csum = 0;
    for (std::size_t i = 0; i < kN; ++i) {
        lengths[2 * i + 0] = static_cast<std::uint32_t>(msg[i] >> 4);
        lengths[2 * i + 1] = static_cast<std::uint32_t>(msg[i] & 0x0Fu);
        csum += (15u - lengths[2 * i + 0]) + (15u - lengths[2 * i + 1]);
    }
    // len2 = 3 nibbles: shift left by 4 (since 16 - (3*4) = 4 -> csum in [0, 720] = 3 hex digits)
    lengths[kLen1 + 0] = (csum >> 8) & 0x0Fu;
    lengths[kLen1 + 1] = (csum >> 4) & 0x0Fu;
    lengths[kLen1 + 2] = csum & 0x0Fu;
}

// Compute WOTS+ public key (ALL 51 chains batched 4-way -> 13*4 = 52 slots, zero 1-way calls!)
void wots_pk_gen(
    const std::uint8_t sk_seed[kN], const std::uint8_t pk_seed[kN],
    const Adrs& base_adrs, std::uint8_t out_pk[kN]) noexcept {
    std::array<std::uint8_t, (kLen + 1) * kN> tmp{}; // 52nd slot is padding for 4-way batching
    Adrs sk_adrs = base_adrs;
    adrs_set_type_and_clear(sk_adrs, kAdrsWotsPrf);
    adrs_set_keypair(sk_adrs, adrs_get_keypair(base_adrs));

    Adrs hash_adrs = base_adrs;
    adrs_set_type_and_clear(hash_adrs, kAdrsWotsHash);
    adrs_set_keypair(hash_adrs, adrs_get_keypair(base_adrs));

    for (std::uint32_t c = 0; c < 52; c += 4) {
        Adrs pa[4] = {sk_adrs, sk_adrs, sk_adrs, sk_adrs};
        Adrs ha[4] = {hash_adrs, hash_adrs, hash_adrs, hash_adrs};
        for (std::uint32_t j = 0; j < 4; ++j) {
            const std::uint32_t ch = (c + j < kLen) ? (c + j) : (kLen - 1);
            adrs_set_chain(pa[j], ch);
            adrs_set_chain(ha[j], ch);
        }
        slh_prf_x4(pk_seed, sk_seed, pa,
                   tmp.data() + (c + 0) * kN, tmp.data() + (c + 1) * kN,
                   tmp.data() + (c + 2) * kN, tmp.data() + (c + 3) * kN);
        for (std::uint32_t s = 0; s < kW - 1; ++s) {
            for (std::uint32_t j = 0; j < 4; ++j) adrs_set_hash(ha[j], s);
            slh_f_x4(pk_seed, ha,
                     tmp.data() + (c + 0) * kN, tmp.data() + (c + 1) * kN,
                     tmp.data() + (c + 2) * kN, tmp.data() + (c + 3) * kN,
                     tmp.data() + (c + 0) * kN, tmp.data() + (c + 1) * kN,
                     tmp.data() + (c + 2) * kN, tmp.data() + (c + 3) * kN);
        }
    }

    Adrs pk_adrs = base_adrs;
    adrs_set_type_and_clear(pk_adrs, kAdrsWotsPk);
    adrs_set_keypair(pk_adrs, adrs_get_keypair(base_adrs));
    slh_tl(pk_seed, pk_adrs, std::span<const std::uint8_t>(tmp.data(), kLen * kN), out_pk);
    sec::secure_zero(tmp);
}

void wots_sign(
    const std::uint8_t msg[kN], const std::uint8_t sk_seed[kN],
    const std::uint8_t pk_seed[kN], const Adrs& base_adrs,
    std::uint8_t* out_sig) noexcept {
    std::uint32_t lengths[kLen];
    wots_base16_lengths(msg, lengths);

    Adrs sk_adrs = base_adrs;
    adrs_set_type_and_clear(sk_adrs, kAdrsWotsPrf);
    adrs_set_keypair(sk_adrs, adrs_get_keypair(base_adrs));

    Adrs hash_adrs = base_adrs;
    adrs_set_type_and_clear(hash_adrs, kAdrsWotsHash);
    adrs_set_keypair(hash_adrs, adrs_get_keypair(base_adrs));

    // Batch all 51 initial PRF derivations 4-way!
    Node dummy{};
    for (std::uint32_t c = 0; c < 52; c += 4) {
        Adrs pa[4] = {sk_adrs, sk_adrs, sk_adrs, sk_adrs};
        for (std::uint32_t j = 0; j < 4; ++j) {
            adrs_set_chain(pa[j], (c + j < kLen) ? (c + j) : (kLen - 1));
        }
        slh_prf_x4(pk_seed, sk_seed, pa,
                   out_sig + (c + 0) * kN,
                   out_sig + (c + 1) * kN,
                   out_sig + (c + 2) * kN,
                   (c + 3 < kLen) ? (out_sig + (c + 3) * kN) : dummy.data());
    }
    sec::secure_zero(dummy);

    // Step active chains 4-way (note: lengths[c] is derived purely from public digest/root msg!)
    std::uint32_t pos[kLen]{};
    for (;;) {
        std::uint32_t active[4];
        std::size_t n_act = 0;
        for (std::uint32_t c = 0; c < kLen && n_act < 4; ++c) {
            if (pos[c] < lengths[c]) active[n_act++] = c;
        }
        if (n_act == 0) break;
        if (n_act >= 2) {
            Adrs ha[4] = {hash_adrs, hash_adrs, hash_adrs, hash_adrs};
            Node sink{};
            std::uint8_t* ptrs[4];
            for (std::size_t j = 0; j < 4; ++j) {
                if (j < n_act) {
                    adrs_set_chain(ha[j], active[j]);
                    adrs_set_hash(ha[j], pos[active[j]]++);
                    ptrs[j] = out_sig + active[j] * kN;
                } else {
                    adrs_set_chain(ha[j], active[0]);
                    adrs_set_hash(ha[j], 0);
                    ptrs[j] = sink.data();
                }
            }
            slh_f_x4(pk_seed, ha, ptrs[0], ptrs[1], ptrs[2], ptrs[3], ptrs[0], ptrs[1], ptrs[2], ptrs[3]);
        } else {
            const std::uint32_t c = active[0];
            adrs_set_chain(hash_adrs, c);
            wots_chain(pk_seed, hash_adrs, out_sig + c * kN, pos[c], lengths[c] - pos[c]);
            pos[c] = lengths[c];
        }
    }
}

void wots_pk_from_sig(
    const std::uint8_t* sig, const std::uint8_t msg[kN],
    const std::uint8_t pk_seed[kN], const Adrs& base_adrs,
    std::uint8_t out_pk[kN]) noexcept {
    std::uint32_t lengths[kLen];
    wots_base16_lengths(msg, lengths);

    std::array<std::uint8_t, kLen * kN> tmp{};
    std::memcpy(tmp.data(), sig, kLen * kN);
    Adrs hash_adrs = base_adrs;
    adrs_set_type_and_clear(hash_adrs, kAdrsWotsHash);
    adrs_set_keypair(hash_adrs, adrs_get_keypair(base_adrs));

    // Public verification: batch 4 chains at a time across remaining chain steps!
    std::uint32_t pos[kLen];
    for (std::size_t c = 0; c < kLen; ++c) pos[c] = lengths[c];
    for (;;) {
        std::uint32_t active[4];
        std::size_t n_act = 0;
        for (std::uint32_t c = 0; c < kLen && n_act < 4; ++c) {
            if (pos[c] < kW - 1) active[n_act++] = c;
        }
        if (n_act == 0) break;
        if (n_act >= 2) {
            Adrs ha[4] = {hash_adrs, hash_adrs, hash_adrs, hash_adrs};
            Node sink{};
            std::uint8_t* ptrs[4];
            for (std::size_t j = 0; j < 4; ++j) {
                if (j < n_act) {
                    adrs_set_chain(ha[j], active[j]);
                    adrs_set_hash(ha[j], pos[active[j]]++);
                    ptrs[j] = tmp.data() + active[j] * kN;
                } else {
                    adrs_set_chain(ha[j], active[0]);
                    adrs_set_hash(ha[j], 0);
                    ptrs[j] = sink.data();
                }
            }
            slh_f_x4(pk_seed, ha, ptrs[0], ptrs[1], ptrs[2], ptrs[3], ptrs[0], ptrs[1], ptrs[2], ptrs[3]);
        } else {
            const std::uint32_t c = active[0];
            adrs_set_chain(hash_adrs, c);
            wots_chain(pk_seed, hash_adrs, tmp.data() + c * kN, pos[c], (kW - 1) - pos[c]);
            pos[c] = kW - 1;
        }
    }

    Adrs pk_adrs = base_adrs;
    adrs_set_type_and_clear(pk_adrs, kAdrsWotsPk);
    adrs_set_keypair(pk_adrs, adrs_get_keypair(base_adrs));
    slh_tl(pk_seed, pk_adrs, tmp, out_pk);
}

// Compute XMSS Merkle root + optional authentication path for target_leaf (h' = 9 -> 512 leaves)
// Parallelized deterministically across 16 independent 32-leaf subtrees via run_bounded_cpu_batch!
void xmss_treehash(
    const std::uint8_t sk_seed[kN], const std::uint8_t pk_seed[kN],
    std::uint32_t layer, std::uint64_t tree_addr,
    std::optional<std::uint32_t> target_leaf,
    std::uint8_t out_root[kN],
    std::uint8_t* out_auth_path) noexcept {
    constexpr std::uint32_t kSubtrees = 16;
    constexpr std::uint32_t kSubHeight = 5;            // 2^5 = 32 leaves per subtree
    constexpr std::uint32_t kSubLeaves = 1u << kSubHeight;
    std::array<Node, kSubtrees> subroots{};

    sys::run_heavy_cpu_batch(kSubtrees, 0, [&](std::size_t s) noexcept {
        Adrs leaf_adrs{};
        adrs_set_layer(leaf_adrs, layer);
        adrs_set_tree(leaf_adrs, tree_addr);

        Adrs node_adrs{};
        adrs_set_layer(node_adrs, layer);
        adrs_set_tree(node_adrs, tree_addr);
        adrs_set_type_and_clear(node_adrs, kAdrsTree);

        const std::uint32_t base_idx = static_cast<std::uint32_t>(s) * kSubLeaves;
        const bool has_target = target_leaf.has_value() && ((*target_leaf >> kSubHeight) == static_cast<std::uint32_t>(s));
        Node stack[kSubHeight + 1]{};
        std::uint32_t heights[kSubHeight + 1]{};
        std::size_t sp = 0;

        for (std::uint32_t local = 0; local < kSubLeaves; ++local) {
            const std::uint32_t idx = base_idx + local;
            adrs_set_keypair(leaf_adrs, idx);
            Node cur{};
            wots_pk_gen(sk_seed, pk_seed, leaf_adrs, cur.data());

            if (has_target && (idx == (*target_leaf ^ 1u))) {
                std::memcpy(out_auth_path, cur.data(), kN);
            }

            std::uint32_t h = 0;
            std::uint32_t node_idx = idx;
            while (sp > 0 && heights[sp - 1] == h) {
                node_idx >>= 1;
                adrs_set_tree_height(node_adrs, h + 1);
                adrs_set_tree_index(node_adrs, node_idx);
                Node parent{};
                slh_h(pk_seed, node_adrs, stack[sp - 1].data(), cur.data(), parent.data());
                cur = parent;
                --sp;
                ++h;
                if (has_target && h < kSubHeight && (node_idx == ((*target_leaf >> h) ^ 1u))) {
                    std::memcpy(out_auth_path + h * kN, cur.data(), kN);
                }
            }
            stack[sp] = cur;
            heights[sp] = h;
            ++sp;
        }
        subroots[s] = stack[0];
    });

    // Merge the 16 subtree roots (heights 5..9) using 4-way slh_h_x4 where applicable!
    Adrs node_adrs{};
    adrs_set_layer(node_adrs, layer);
    adrs_set_tree(node_adrs, tree_addr);
    adrs_set_type_and_clear(node_adrs, kAdrsTree);

    if (target_leaf) {
        const std::uint32_t sib5 = (*target_leaf >> 5) ^ 1u;
        std::memcpy(out_auth_path + 5 * kN, subroots[sib5].data(), kN);
    }

    // Height 5 -> 6 (8 nodes via 2 x slh_h_x4)
    std::array<Node, 8> lvl6{};
    for (std::uint32_t g = 0; g < 8; g += 4) {
        Adrs ha[4] = {node_adrs, node_adrs, node_adrs, node_adrs};
        for (std::uint32_t w = 0; w < 4; ++w) {
            adrs_set_tree_height(ha[w], 6);
            adrs_set_tree_index(ha[w], g + w);
        }
        slh_h_x4(pk_seed, ha,
                 subroots[2 * (g + 0)].data(), subroots[2 * (g + 1)].data(),
                 subroots[2 * (g + 2)].data(), subroots[2 * (g + 3)].data(),
                 subroots[2 * (g + 0) + 1].data(), subroots[2 * (g + 1) + 1].data(),
                 subroots[2 * (g + 2) + 1].data(), subroots[2 * (g + 3) + 1].data(),
                 lvl6[g + 0].data(), lvl6[g + 1].data(), lvl6[g + 2].data(), lvl6[g + 3].data());
    }
    if (target_leaf) {
        const std::uint32_t sib6 = (*target_leaf >> 6) ^ 1u;
        std::memcpy(out_auth_path + 6 * kN, lvl6[sib6].data(), kN);
    }

    // Height 6 -> 7 (4 nodes via 1 x slh_h_x4)
    std::array<Node, 4> lvl7{};
    {
        Adrs ha[4] = {node_adrs, node_adrs, node_adrs, node_adrs};
        for (std::uint32_t w = 0; w < 4; ++w) {
            adrs_set_tree_height(ha[w], 7);
            adrs_set_tree_index(ha[w], w);
        }
        slh_h_x4(pk_seed, ha,
                 lvl6[0].data(), lvl6[2].data(), lvl6[4].data(), lvl6[6].data(),
                 lvl6[1].data(), lvl6[3].data(), lvl6[5].data(), lvl6[7].data(),
                 lvl7[0].data(), lvl7[1].data(), lvl7[2].data(), lvl7[3].data());
    }
    if (target_leaf) {
        const std::uint32_t sib7 = (*target_leaf >> 7) ^ 1u;
        std::memcpy(out_auth_path + 7 * kN, lvl7[sib7].data(), kN);
    }

    // Height 7 -> 8 (2 nodes) & Height 8 -> 9 (root)
    std::array<Node, 2> lvl8{};
    for (std::uint32_t w = 0; w < 2; ++w) {
        adrs_set_tree_height(node_adrs, 8);
        adrs_set_tree_index(node_adrs, w);
        slh_h(pk_seed, node_adrs, lvl7[2 * w].data(), lvl7[2 * w + 1].data(), lvl8[w].data());
    }
    if (target_leaf) {
        const std::uint32_t sib8 = (*target_leaf >> 8) ^ 1u;
        std::memcpy(out_auth_path + 8 * kN, lvl8[sib8].data(), kN);
    }
    adrs_set_tree_height(node_adrs, 9);
    adrs_set_tree_index(node_adrs, 0);
    slh_h(pk_seed, node_adrs, lvl8[0].data(), lvl8[1].data(), out_root);
}

void compute_merkle_root_from_auth(
    const std::uint8_t pk_seed[kN], Adrs& tree_adrs,
    const std::uint8_t leaf[kN], std::uint32_t leaf_idx,
    const std::uint8_t* auth_path, std::uint32_t tree_height,
    std::uint8_t out_root[kN]) noexcept {
    Node cur{};
    std::memcpy(cur.data(), leaf, kN);
    std::uint32_t idx = leaf_idx;
    for (std::uint32_t h = 0; h < tree_height; ++h) {
        const bool is_right = (idx & 1u) != 0;
        idx >>= 1;
        adrs_set_tree_height(tree_adrs, h + 1);
        adrs_set_tree_index(tree_adrs, idx);
        Node parent{};
        if (is_right) {
            slh_h(pk_seed, tree_adrs, auth_path + h * kN, cur.data(), parent.data());
        } else {
            slh_h(pk_seed, tree_adrs, cur.data(), auth_path + h * kN, parent.data());
        }
        cur = parent;
    }
    std::memcpy(out_root, cur.data(), kN);
}

// Extract k=17 indices of a=14 bits each from md[0..29] (big-endian bit stream per FIPS 205 Alg 4 base_2b)
void fors_extract_indices(const std::uint8_t md[30], std::uint32_t indices[kK]) noexcept {
    std::uint64_t acc = 0;
    int bits = 0;
    std::size_t in_pos = 0;
    for (std::size_t i = 0; i < kK; ++i) {
        while (bits < static_cast<int>(kA)) {
            acc = (acc << 8) | md[in_pos++];
            bits += 8;
        }
        bits -= static_cast<int>(kA);
        indices[i] = static_cast<std::uint32_t>((acc >> bits) & ((1u << kA) - 1u));
    }
}

void fors_sign_and_pk(
    const std::uint8_t md[30],
    const std::uint8_t sk_seed[kN], const std::uint8_t pk_seed[kN],
    const Adrs& base_adrs,
    std::uint8_t* out_sig, std::uint8_t out_pk[kN]) noexcept {
    std::uint32_t indices[kK];
    fors_extract_indices(md, indices);

    std::array<std::uint8_t, kK * kN> roots{};
    constexpr std::uint32_t kLeaves = 1u << kA; // 16384

    // All 17 FORS trees are independent; parallelize across CPU cores + 4-way batch leaves & height-1 parents!
    sys::run_heavy_cpu_batch(kK, 0, [&](std::size_t ii) noexcept {
        Adrs sk_adrs = base_adrs;
        adrs_set_type_and_clear(sk_adrs, kAdrsForsPrf);
        adrs_set_keypair(sk_adrs, adrs_get_keypair(base_adrs));

        Adrs tree_adrs = base_adrs;
        adrs_set_type_and_clear(tree_adrs, kAdrsForsTree);
        adrs_set_keypair(tree_adrs, adrs_get_keypair(base_adrs));

        const std::uint32_t i = static_cast<std::uint32_t>(ii);
        const std::uint32_t offset = i * kLeaves;
        const std::uint32_t target = indices[i];
        std::uint8_t* sig_i = out_sig + i * (kA + 1) * kN;
        std::uint8_t* auth_i = sig_i + kN;

        // Secret value for target leaf
        adrs_set_tree_height(sk_adrs, 0);
        adrs_set_tree_index(sk_adrs, offset + target);
        slh_prf(pk_seed, sk_seed, sk_adrs, sig_i);

        // Process 8 leaves at a time: 2x slh_prf_x4 -> 2x slh_f_x4 -> 1x slh_h_x4 (height 1) -> fold upward!
        Node stack[kA + 1]{};
        std::uint32_t heights[kA + 1]{};
        std::size_t sp = 0;

        for (std::uint32_t base_j = 0; base_j < kLeaves; base_j += 8) {
            Node leaf8[8]{};
            for (std::uint32_t half = 0; half < 2; ++half) {
                const std::uint32_t j0 = base_j + half * 4;
                Adrs pa[4] = {sk_adrs, sk_adrs, sk_adrs, sk_adrs};
                Adrs fa[4] = {tree_adrs, tree_adrs, tree_adrs, tree_adrs};
                for (std::uint32_t w = 0; w < 4; ++w) {
                    adrs_set_tree_height(pa[w], 0);
                    adrs_set_tree_index(pa[w], offset + j0 + w);
                    adrs_set_tree_height(fa[w], 0);
                    adrs_set_tree_index(fa[w], offset + j0 + w);
                }
                Node sk4[4]{};
                slh_prf_x4(pk_seed, sk_seed, pa, sk4[0].data(), sk4[1].data(), sk4[2].data(), sk4[3].data());
                slh_f_x4(pk_seed, fa, sk4[0].data(), sk4[1].data(), sk4[2].data(), sk4[3].data(),
                         leaf8[half * 4 + 0].data(), leaf8[half * 4 + 1].data(),
                         leaf8[half * 4 + 2].data(), leaf8[half * 4 + 3].data());
                sec::secure_zero(sk4, sizeof(sk4));
            }

            // Capture height-0 auth sibling if in [base_j .. base_j+7]
            const std::uint32_t sib0 = target ^ 1u;
            if (sib0 >= base_j && sib0 < base_j + 8) {
                std::memcpy(auth_i, leaf8[sib0 - base_j].data(), kN);
            }

            // 4-way batched height-1 Merkle parent hashing (4 pairs -> 4 height-1 nodes in 1 Shake4x!)
            Adrs ha1[4] = {tree_adrs, tree_adrs, tree_adrs, tree_adrs};
            const std::uint32_t h1_base = (offset + base_j) >> 1;
            for (std::uint32_t w = 0; w < 4; ++w) {
                adrs_set_tree_height(ha1[w], 1);
                adrs_set_tree_index(ha1[w], h1_base + w);
            }
            Node h1_nodes[4]{};
            slh_h_x4(pk_seed, ha1,
                     leaf8[0].data(), leaf8[2].data(), leaf8[4].data(), leaf8[6].data(),
                     leaf8[1].data(), leaf8[3].data(), leaf8[5].data(), leaf8[7].data(),
                     h1_nodes[0].data(), h1_nodes[1].data(), h1_nodes[2].data(), h1_nodes[3].data());

            for (std::uint32_t w = 0; w < 4; ++w) {
                std::uint32_t h = 1;
                std::uint32_t nidx = (base_j >> 1) + w;
                Node cur = h1_nodes[w];
                if (nidx == ((target >> 1) ^ 1u)) {
                    std::memcpy(auth_i + 1 * kN, cur.data(), kN);
                }
                while (sp > 0 && heights[sp - 1] == h) {
                    nidx >>= 1;
                    adrs_set_tree_height(tree_adrs, h + 1);
                    adrs_set_tree_index(tree_adrs, (offset >> (h + 1)) + nidx);
                    Node parent{};
                    slh_h(pk_seed, tree_adrs, stack[sp - 1].data(), cur.data(), parent.data());
                    cur = parent;
                    --sp;
                    ++h;
                    if (h < kA && nidx == ((target >> h) ^ 1u)) {
                        std::memcpy(auth_i + h * kN, cur.data(), kN);
                    }
                }
                stack[sp] = cur;
                heights[sp] = h;
                ++sp;
            }
        }
        std::memcpy(roots.data() + i * kN, stack[0].data(), kN);
    });

    Adrs roots_adrs = base_adrs;
    adrs_set_type_and_clear(roots_adrs, kAdrsForsRoots);
    adrs_set_keypair(roots_adrs, adrs_get_keypair(base_adrs));
    slh_tl(pk_seed, roots_adrs, roots, out_pk);
}

void fors_pk_from_sig(
    const std::uint8_t* sig, const std::uint8_t md[30],
    const std::uint8_t pk_seed[kN], const Adrs& base_adrs,
    std::uint8_t out_pk[kN]) noexcept {
    std::uint32_t indices[kK];
    fors_extract_indices(md, indices);

    std::array<std::uint8_t, kK * kN> roots{};
    constexpr std::uint32_t kLeaves = 1u << kA;

    Adrs tree_adrs = base_adrs;
    adrs_set_type_and_clear(tree_adrs, kAdrsForsTree);
    adrs_set_keypair(tree_adrs, adrs_get_keypair(base_adrs));

    // Batch 16 of the 17 FORS trees 4-way (4 groups x 4 trees -> 15 Shake4x per group instead of 60 1-way!)
    for (std::uint32_t base_i = 0; base_i < 16; base_i += 4) {
        std::uint32_t cur_idx[4];
        const std::uint8_t* sig_p[4];
        const std::uint8_t* auth_p[4];
        Adrs fa[4] = {tree_adrs, tree_adrs, tree_adrs, tree_adrs};
        for (std::uint32_t w = 0; w < 4; ++w) {
            const std::uint32_t i = base_i + w;
            sig_p[w] = sig + i * (kA + 1) * kN;
            auth_p[w] = sig_p[w] + kN;
            cur_idx[w] = i * kLeaves + indices[i];
            adrs_set_tree_height(fa[w], 0);
            adrs_set_tree_index(fa[w], cur_idx[w]);
        }
        Node cur[4]{};
        slh_f_x4(pk_seed, fa, sig_p[0], sig_p[1], sig_p[2], sig_p[3],
                 cur[0].data(), cur[1].data(), cur[2].data(), cur[3].data());

        for (std::uint32_t h = 0; h < kA; ++h) {
            const std::uint8_t* lhs[4];
            const std::uint8_t* rhs[4];
            for (std::uint32_t w = 0; w < 4; ++w) {
                const bool is_right = (cur_idx[w] & 1u) != 0;
                cur_idx[w] >>= 1;
                adrs_set_tree_height(fa[w], h + 1);
                adrs_set_tree_index(fa[w], cur_idx[w]);
                lhs[w] = is_right ? (auth_p[w] + h * kN) : cur[w].data();
                rhs[w] = is_right ? cur[w].data() : (auth_p[w] + h * kN);
            }
            Node parent[4]{};
            slh_h_x4(pk_seed, fa, lhs[0], lhs[1], lhs[2], lhs[3], rhs[0], rhs[1], rhs[2], rhs[3],
                     parent[0].data(), parent[1].data(), parent[2].data(), parent[3].data());
            for (std::uint32_t w = 0; w < 4; ++w) cur[w] = parent[w];
        }
        for (std::uint32_t w = 0; w < 4; ++w) {
            std::memcpy(roots.data() + (base_i + w) * kN, cur[w].data(), kN);
        }
    }

    // 17th FORS tree (i = 16)
    {
        const std::uint32_t i = 16;
        const std::uint8_t* sig_i = sig + i * (kA + 1) * kN;
        const std::uint8_t* auth_i = sig_i + kN;
        std::uint32_t cur_idx = i * kLeaves + indices[i];

        adrs_set_tree_height(tree_adrs, 0);
        adrs_set_tree_index(tree_adrs, cur_idx);
        Node cur{};
        slh_f(pk_seed, tree_adrs, sig_i, cur.data());

        for (std::uint32_t h = 0; h < kA; ++h) {
            const bool is_right = (cur_idx & 1u) != 0;
            cur_idx >>= 1;
            adrs_set_tree_height(tree_adrs, h + 1);
            adrs_set_tree_index(tree_adrs, cur_idx);
            Node parent{};
            if (is_right) slh_h(pk_seed, tree_adrs, auth_i + h * kN, cur.data(), parent.data());
            else          slh_h(pk_seed, tree_adrs, cur.data(), auth_i + h * kN, parent.data());
            cur = parent;
        }
        std::memcpy(roots.data() + i * kN, cur.data(), kN);
    }

    Adrs roots_adrs = base_adrs;
    adrs_set_type_and_clear(roots_adrs, kAdrsForsRoots);
    adrs_set_keypair(roots_adrs, adrs_get_keypair(base_adrs));
    slh_tl(pk_seed, roots_adrs, roots, out_pk);
}

void slh_h_msg(
    const std::uint8_t R[kN], const std::uint8_t pk_seed[kN], const std::uint8_t pk_root[kN],
    std::span<const std::uint8_t> msg, std::span<const std::uint8_t> ctx, bool external_domain_sep,
    std::uint8_t out[kM]) noexcept {
    KeccakSponge sp(136, 0x1Fu);
    sp.absorb(std::span<const std::uint8_t>(R, kN));
    sp.absorb(std::span<const std::uint8_t>(pk_seed, kN));
    sp.absorb(std::span<const std::uint8_t>(pk_root, kN));
    if (external_domain_sep) {
        const std::array<std::uint8_t, 2> dom = {0x00u, static_cast<std::uint8_t>(ctx.size())};
        sp.absorb(dom);
        if (!ctx.empty()) sp.absorb(ctx);
    }
    if (!msg.empty()) sp.absorb(msg);
    sp.squeeze(std::span<std::uint8_t>(out, kM));
}

void slh_prf_msg(
    const std::uint8_t sk_prf[kN], const std::uint8_t opt_rand[kN],
    std::span<const std::uint8_t> msg, std::span<const std::uint8_t> ctx, bool external_domain_sep,
    std::uint8_t out_R[kN]) noexcept {
    KeccakSponge sp(136, 0x1Fu);
    sp.absorb(std::span<const std::uint8_t>(sk_prf, kN));
    sp.absorb(std::span<const std::uint8_t>(opt_rand, kN));
    if (external_domain_sep) {
        const std::array<std::uint8_t, 2> dom = {0x00u, static_cast<std::uint8_t>(ctx.size())};
        sp.absorb(dom);
        if (!ctx.empty()) sp.absorb(ctx);
    }
    if (!msg.empty()) sp.absorb(msg);
    sp.squeeze(std::span<std::uint8_t>(out_R, kN));
}

inline void parse_digest_indices(const std::uint8_t digest[kM], std::uint64_t& idx_tree, std::uint32_t& idx_leaf) noexcept {
    // bytes [30..36] (7 bytes = 56 bits) -> lower 54 bits (h - h' = 54)
    std::uint64_t t = 0;
    for (int i = 0; i < 7; ++i) t = (t << 8) | digest[30 + i];
    idx_tree = t & ((1ULL << (kH - kHp)) - 1ULL);
    // bytes [37..38] (2 bytes = 16 bits) -> lower 9 bits (h' = 9)
    const std::uint32_t l = (static_cast<std::uint32_t>(digest[37]) << 8) | digest[38];
    idx_leaf = l & ((1u << kHp) - 1u);
}

} // namespace

SlhDsa192sKeyPair slh_dsa_shake_192s_keygen_internal(
    std::span<const std::uint8_t, 24> sk_seed,
    std::span<const std::uint8_t, 24> sk_prf,
    std::span<const std::uint8_t, 24> pk_seed) noexcept {
    SlhDsa192sKeyPair kp{};
    std::memcpy(kp.sk.data() + 0 * kN, sk_seed.data(), kN);
    std::memcpy(kp.sk.data() + 1 * kN, sk_prf.data(), kN);
    std::memcpy(kp.sk.data() + 2 * kN, pk_seed.data(), kN);
    std::memcpy(kp.pk.data() + 0 * kN, pk_seed.data(), kN);

    // Top layer (layer = d - 1 = 6, tree = 0) XMSS root -> pk.root
    xmss_treehash(sk_seed.data(), pk_seed.data(), static_cast<std::uint32_t>(kD - 1), 0, std::nullopt,
                  kp.pk.data() + kN, nullptr);
    std::memcpy(kp.sk.data() + 3 * kN, kp.pk.data() + kN, kN);
    return kp;
}

SlhDsa192sKeyPair slh_dsa_shake_192s_keygen() {
    sec::SecretBytes<24> sk_seed{}, sk_prf{};
    std::array<std::uint8_t, 24> pk_seed{};
    drbg::fill_random(sk_seed.span());
    drbg::fill_random(sk_prf.span());
    drbg::fill_random(pk_seed);
    return slh_dsa_shake_192s_keygen_internal(sk_seed.cspan(), sk_prf.cspan(), pk_seed);
}

bool slh_dsa_shake_192s_sign_internal(
    std::span<const std::uint8_t, kSlhDsa192sSkBytes> sk,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> ctx,
    std::span<const std::uint8_t, 24> opt_rand,
    std::span<std::uint8_t, kSlhDsa192sSigBytes> out_sig,
    bool external_domain_sep) noexcept {
    if (ctx.size() > 255) return false;
    const std::uint8_t* sk_seed = sk.data() + 0 * kN;
    const std::uint8_t* sk_prf  = sk.data() + 1 * kN;
    const std::uint8_t* pk_seed = sk.data() + 2 * kN;
    const std::uint8_t* pk_root = sk.data() + 3 * kN;

    // 1. Randomizer R (24 B) -> out_sig[0..23]
    slh_prf_msg(sk_prf, opt_rand.data(), msg, ctx, external_domain_sep, out_sig.data());

    // 2. Message digest (39 B) -> md[0..29], idx_tree (54 bits), idx_leaf (9 bits)
    std::uint8_t digest[kM]{};
    slh_h_msg(out_sig.data(), pk_seed, pk_root, msg, ctx, external_domain_sep, digest);
    std::uint64_t idx_tree = 0;
    std::uint32_t idx_leaf = 0;
    parse_digest_indices(digest, idx_tree, idx_leaf);

    // 3. FORS signature (6120 B) -> out_sig[24..6143] & FORS public key (24 B)
    Adrs adrs{};
    adrs_set_layer(adrs, 0);
    adrs_set_tree(adrs, idx_tree);
    adrs_set_type_and_clear(adrs, kAdrsForsTree);
    adrs_set_keypair(adrs, idx_leaf);

    Node cur_msg{};
    fors_sign_and_pk(digest, sk_seed, pk_seed, adrs, out_sig.data() + kN, cur_msg.data());

    // 4. Hypertree signature (d = 7 layers, each (51 + 9) * 24 = 1440 B -> 10080 B)
    std::size_t sig_off = kN + kK * (kA + 1) * kN;
    for (std::uint32_t layer = 0; layer < kD; ++layer) {
        Adrs layer_adrs{};
        adrs_set_layer(layer_adrs, layer);
        adrs_set_tree(layer_adrs, idx_tree);
        adrs_set_type_and_clear(layer_adrs, kAdrsWotsHash);
        adrs_set_keypair(layer_adrs, idx_leaf);

        std::uint8_t* wots_sig = out_sig.data() + sig_off;
        std::uint8_t* auth_path = wots_sig + kLen * kN;
        wots_sign(cur_msg.data(), sk_seed, pk_seed, layer_adrs, wots_sig);

        Node root{};
        xmss_treehash(sk_seed, pk_seed, layer, idx_tree, idx_leaf, root.data(), auth_path);
        cur_msg = root;

        sig_off += (kLen + kHp) * kN;
        idx_leaf = static_cast<std::uint32_t>(idx_tree & ((1ULL << kHp) - 1ULL));
        idx_tree >>= kHp;
    }
    return true;
}

std::vector<std::uint8_t> slh_dsa_shake_192s_sign(
    std::span<const std::uint8_t, kSlhDsa192sSkBytes> sk,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> ctx,
    bool verify_after_sign) {
    sec::SecretBytes<24> opt_rand{};
    drbg::fill_random(opt_rand.span());
    std::vector<std::uint8_t> sig(kSlhDsa192sSigBytes);
    if (!slh_dsa_shake_192s_sign_internal(
            sk, msg, ctx, opt_rand.cspan(),
            std::span<std::uint8_t, kSlhDsa192sSigBytes>(sig.data(), sig.size()), true)) {
        throw std::runtime_error("SLH-DSA-SHAKE-192s signing failed.");
    }
    if (verify_after_sign) {
        std::array<std::uint8_t, kSlhDsa192sPkBytes> pk{};
        std::memcpy(pk.data(), sk.data() + 2 * kN, kSlhDsa192sPkBytes);
        if (!slh_dsa_shake_192s_verify(
                pk, msg, std::span<const std::uint8_t, kSlhDsa192sSigBytes>(sig.data(), sig.size()), ctx, true)) {
            sec::secure_zero(sig);
            throw std::runtime_error("SLH-DSA-SHAKE-192s verify-after-sign fault check failed!");
        }
    }
    return sig;
}

bool slh_dsa_shake_192s_verify(
    std::span<const std::uint8_t, kSlhDsa192sPkBytes> pk,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t, kSlhDsa192sSigBytes> sig,
    std::span<const std::uint8_t> ctx,
    bool external_domain_sep) noexcept {
    if (ctx.size() > 255) return false;
    const std::uint8_t* pk_seed = pk.data();
    const std::uint8_t* pk_root = pk.data() + kN;

    std::uint8_t digest[kM]{};
    slh_h_msg(sig.data(), pk_seed, pk_root, msg, ctx, external_domain_sep, digest);
    std::uint64_t idx_tree = 0;
    std::uint32_t idx_leaf = 0;
    parse_digest_indices(digest, idx_tree, idx_leaf);

    Adrs adrs{};
    adrs_set_layer(adrs, 0);
    adrs_set_tree(adrs, idx_tree);
    adrs_set_type_and_clear(adrs, kAdrsForsTree);
    adrs_set_keypair(adrs, idx_leaf);

    Node cur_node{};
    fors_pk_from_sig(sig.data() + kN, digest, pk_seed, adrs, cur_node.data());

    std::size_t sig_off = kN + kK * (kA + 1) * kN;
    for (std::uint32_t layer = 0; layer < kD; ++layer) {
        const std::uint8_t* wots_sig = sig.data() + sig_off;
        const std::uint8_t* auth_path = wots_sig + kLen * kN;

        Adrs wots_adrs{};
        adrs_set_layer(wots_adrs, layer);
        adrs_set_tree(wots_adrs, idx_tree);
        adrs_set_type_and_clear(wots_adrs, kAdrsWotsHash);
        adrs_set_keypair(wots_adrs, idx_leaf);

        Node wots_pk{};
        wots_pk_from_sig(wots_sig, cur_node.data(), pk_seed, wots_adrs, wots_pk.data());

        Adrs tree_adrs{};
        adrs_set_layer(tree_adrs, layer);
        adrs_set_tree(tree_adrs, idx_tree);
        adrs_set_type_and_clear(tree_adrs, kAdrsTree);

        Node root{};
        compute_merkle_root_from_auth(pk_seed, tree_adrs, wots_pk.data(), idx_leaf, auth_path, static_cast<std::uint32_t>(kHp), root.data());
        cur_node = root;

        sig_off += (kLen + kHp) * kN;
        idx_leaf = static_cast<std::uint32_t>(idx_tree & ((1ULL << kHp) - 1ULL));
        idx_tree >>= kHp;
    }

    return sec::ct_equal(cur_node, std::span<const std::uint8_t>(pk_root, kN));
}

} // namespace fsus::pqc
