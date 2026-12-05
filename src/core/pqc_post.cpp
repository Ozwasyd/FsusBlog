module fsus.pqc;

import std;
import fsus.types;
import fsus.secure_mem;
import fsus.crypto;
import fsus.drbg;

namespace fsus::pqc {

namespace {

std::atomic<bool> g_post_passed{false};

[[nodiscard]] bool matches_hex(std::span<const std::uint8_t> bytes, std::string_view expected_hex) noexcept {
    auto exp = from_hex(expected_hex, true);
    return exp && sec::ct_equal(bytes, *exp);
}

} // namespace

bool is_post_passed() noexcept {
    return g_post_passed.load(std::memory_order_acquire);
}

PostReport run_power_on_self_tests(bool include_slh_sign) {
    const std::int64_t t0 = monotonic_ns();
    PostReport rep{};
    auto fail = [&](std::string msg) -> PostReport {
        rep.ok = false;
        rep.error = std::move(msg);
        rep.elapsed_ms = static_cast<double>(monotonic_ns() - t0) / 1e6;
        g_post_passed.store(false, std::memory_order_release);
        throw std::runtime_error("FIPS 140-3 POST FAILURE: " + rep.error);
    };

    // 1. FIPS 180-4 SHA-384("abc")
    {
        auto d = crypto::Sha384::hash("abc");
        if (!matches_hex(d, "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7")) {
            return fail("SHA-384 KAT mismatch");
        }
        rep.sha384_ok = true;
    }

    // 2. FIPS 202 SHA3-384("abc") & SHAKE256("abc", 48)
    {
        auto h = sha3_384(as_bytes("abc"));
        auto x = shake256_384(as_bytes("abc"));
        if (!matches_hex(h, "ec01498288516fc926459f58e2c6ad8df9b473cb0fc08c2596da7cf0e49be4b298d88cea927ac7f539f1edf228376d25") ||
            !matches_hex(x, "483366601360a8771c6863080cc4114d8db44530f8f1e1ee4f94ea37e78b5739d5a15bef186a5386c75744c0527e1faa")) {
            return fail("FIPS 202 SHA3-384/SHAKE256 KAT mismatch");
        }
        rep.fips202_ok = true;
    }

    // 3. RFC 8452 Appendix C.2 AES-256-GCM-SIV KAT (cross-verified with OpenSSL 3.6.2)
    {
        std::array<std::uint8_t, 32> key{}; key[0] = 1;
        std::array<std::uint8_t, 12> nonce{}; nonce[0] = 3;
        std::array<std::uint8_t, 12> aad{}; aad[0] = 1;
        std::array<std::uint8_t, 16> pt{}; pt[0] = 2;
        std::array<std::uint8_t, 16> ct{}, tag{}, dec{};

        Aes256GcmSivContext siv;
        siv.init(key);
        siv.seal(nonce, aad, pt, ct.data(), tag);
        if (!matches_hex(ct, "a463fcad737f8a3069d2b7575e79c6b7") ||
            !matches_hex(tag, "feae1d0f24321df9ccf01f22033a0b30")) {
            return fail("RFC 8452 AES-256-GCM-SIV seal KAT mismatch");
        }
        if (!siv.open(nonce, aad, ct, tag, dec.data()) || !sec::ct_equal(dec, pt)) {
            return fail("RFC 8452 AES-256-GCM-SIV open KAT mismatch");
        }
        tag[0] ^= 0x01u;
        if (siv.open(nonce, aad, ct, tag, dec.data())) {
            return fail("RFC 8452 AES-256-GCM-SIV accepted tampered tag");
        }
        rep.aes256_gcm_siv_ok = true;
    }

    // 4. NIST SP 800-90A CTR_DRBG-AES256-df KAT (cross-verified with OpenSSL 3.6.2)
    {
        std::array<std::uint8_t, 32> ent{};
        std::array<std::uint8_t, 16> nonce{}, pers{};
        for (std::size_t i = 0; i < 32; ++i) ent[i] = static_cast<std::uint8_t>(0x10u + i);
        for (std::size_t i = 0; i < 16; ++i) {
            nonce[i] = static_cast<std::uint8_t>(0x80u + i);
            pers[i] = static_cast<std::uint8_t>(0xA0u + i);
        }
        drbg::CtrDrbgAes256 d;
        d.instantiate_deterministic_kat(ent, nonce, pers);
        std::array<std::uint8_t, 64> out{};
        d.generate_kat(std::span<std::uint8_t>(out.data(), 32));
        d.generate_kat(std::span<std::uint8_t>(out.data() + 32, 32));
        if (!matches_hex(out, "721ef1747172d288364e8c232185f641d30904b75d12bcae5a453b1910e1e63e2cc8dbfa6107cc88dc76d80c12e65dca6bad3f8e17285482eaf2acb688aa7c5c")) {
            return fail("NIST SP 800-90A CTR_DRBG-AES256-df KAT mismatch");
        }
        rep.ctr_drbg_ok = true;
    }

    // 5. FIPS 203 ML-KEM-768 KeyGen + Encaps + Decaps + Implicit Rejection KAT (OpenSSL 3.6.2 ACVP)
    {
        std::array<std::uint8_t, 32> d{}, z{}, m{};
        for (std::size_t i = 0; i < 32; ++i) {
            d[i] = static_cast<std::uint8_t>(i);
            z[i] = static_cast<std::uint8_t>(32u + i);
            m[i] = static_cast<std::uint8_t>(64u + i);
        }
        auto kp = ml_kem_768_keygen_internal(d, z);
        if (!matches_hex(crypto::Sha384::hash(kp.ek), "03ffd2545cfbbd7ba73ebe0cbefe4078337fbe2fcb19394135809315ed286e9be842510a847065a5d5d060b3ca0f9d7e") ||
            !matches_hex(crypto::Sha384::hash(kp.dk.cspan()), "adff1fc5666adf87fb1ce722f843b1ae00f33f6e9f768ff095584f14fef3681e03fe298f37e2df57b2c27c3013bea80e")) {
            return fail("FIPS 203 ML-KEM-768 KeyGen KAT mismatch");
        }
        auto enc = ml_kem_768_encaps_internal(kp.ek, m);
        if (!enc ||
            !matches_hex(crypto::Sha384::hash(enc->ct), "94eb03aa09a498e0336cee2dfe3abd2ba62e18a93ccd8eb1f1e303066baa5870c69f200930d150246bd12c09b9b5b191") ||
            !matches_hex(enc->ss.cspan(), "9cddd089ffe70e3996e76f7c8d06746df34d07e8657bc0fcf2bb0e1c3084aea1")) {
            return fail("FIPS 203 ML-KEM-768 Encaps KAT mismatch");
        }
        sec::SecretBytes<32> ss_dec{};
        if (!ml_kem_768_decaps_internal(kp.dk.cspan(), enc->ct, ss_dec.span()) ||
            !sec::ct_equal(ss_dec.cspan(), enc->ss.cspan())) {
            return fail("FIPS 203 ML-KEM-768 Decaps KAT mismatch");
        }
        // Implicit rejection check: tampered ciphertext must yield deterministic pseudorandom K_bar != ss
        auto bad_ct = enc->ct;
        bad_ct[0] ^= 0xFFu;
        sec::SecretBytes<32> ss_bad{};
        if (!ml_kem_768_decaps_internal(kp.dk.cspan(), bad_ct, ss_bad.span()) ||
            sec::ct_equal(ss_bad.cspan(), enc->ss.cspan())) {
            return fail("FIPS 203 ML-KEM-768 implicit rejection failed");
        }
        rep.ml_kem_768_ok = true;
    }

    // 6. FIPS 204 ML-DSA-65 KeyGen + Deterministic Sign + Verify + Tamper Reject KAT (OpenSSL 3.6.2 ACVP)
    {
        std::array<std::uint8_t, 32> seed{}, zero_rnd{};
        for (std::size_t i = 0; i < 32; ++i) seed[i] = static_cast<std::uint8_t>(i);
        auto kp = ml_dsa_65_keygen_internal(seed);
        if (!matches_hex(crypto::Sha384::hash(kp.pk), "3ccc1ab7c3c9b7bcb81b2266f5da286dda4a3b4436f2b2cd2d47fcdf75329d94a4fa3b1daed007c3fa3060a416432ec2") ||
            !matches_hex(crypto::Sha384::hash(kp.sk.cspan()), "58c7af548b1c2e586f3e9c048603933a972676d83942ea531b159ba9003fc8dd8987e5665a236596fa12f982f87b006e")) {
            return fail("FIPS 204 ML-DSA-65 KeyGen KAT mismatch");
        }
        constexpr std::string_view kMsg = "FsusBlogV3-FIPS204-ACVP-KAT";
        constexpr std::string_view kCtx = "fsus-v3";
        std::array<std::uint8_t, kMlDsa65SigBytes> sig{};
        if (!ml_dsa_65_sign_internal(kp.sk.cspan(), as_bytes(kMsg), as_bytes(kCtx), zero_rnd, sig, true) ||
            !matches_hex(crypto::Sha384::hash(sig), "df8a65634898a5025c5167dcdfd979cf26b47108f116b540fbaac9ff3c35b95d34fa4bc0afacb90710139e37a6a3a1ef")) {
            return fail("FIPS 204 ML-DSA-65 Sign KAT mismatch");
        }
        if (!ml_dsa_65_verify(kp.pk, as_bytes(kMsg), sig, as_bytes(kCtx), true)) {
            return fail("FIPS 204 ML-DSA-65 Verify KAT failed");
        }
        sig[10] ^= 0x01u;
        if (ml_dsa_65_verify(kp.pk, as_bytes(kMsg), sig, as_bytes(kCtx), true)) {
            return fail("FIPS 204 ML-DSA-65 accepted tampered signature");
        }
        // Register verified ML-DSA-65 engine as WebAuthn COSE -49 verifier!
        crypto::register_webauthn_mldsa65_verifier(
            [](std::span<const std::uint8_t> pk, std::span<const std::uint8_t> msg, std::span<const std::uint8_t> sig_in) noexcept -> bool {
                if (pk.size() != kMlDsa65PkBytes || sig_in.size() != kMlDsa65SigBytes) return false;
                return ml_dsa_65_verify(
                    std::span<const std::uint8_t, kMlDsa65PkBytes>(pk.data(), kMlDsa65PkBytes),
                    msg,
                    std::span<const std::uint8_t, kMlDsa65SigBytes>(sig_in.data(), kMlDsa65SigBytes));
            });
        rep.ml_dsa_65_ok = true;
    }

    // 7. FIPS 205 SLH-DSA-SHAKE-192s KeyGen (+ optional Sign+Verify) KAT (OpenSSL 3.6.2 ACVP)
    {
        std::array<std::uint8_t, 24> sk_seed{}, sk_prf{}, pk_seed{};
        for (std::size_t i = 0; i < 24; ++i) {
            sk_seed[i] = static_cast<std::uint8_t>(i);
            sk_prf[i]  = static_cast<std::uint8_t>(24u + i);
            pk_seed[i] = static_cast<std::uint8_t>(48u + i);
        }
        auto kp = slh_dsa_shake_192s_keygen_internal(sk_seed, sk_prf, pk_seed);
        if (!matches_hex(kp.pk, "303132333435363738393a3b3c3d3e3f4041424344454647eb247f955d8eca24a5860536c56b2c4d1e8d8e835eb27d2d")) {
            return fail("FIPS 205 SLH-DSA-SHAKE-192s KeyGen KAT mismatch");
        }
        if (include_slh_sign) {
            constexpr std::string_view kMsg = "FsusBlogV3-FIPS205-ACVP-KAT";
            constexpr std::string_view kCtx = "fsus-v3";
            std::vector<std::uint8_t> sig(kSlhDsa192sSigBytes);
            auto sig_span = std::span<std::uint8_t, kSlhDsa192sSigBytes>(sig.data(), sig.size());
            // Deterministic SLH-DSA passes pk_seed as opt_rand per FIPS 205 Alg 19!
            if (!slh_dsa_shake_192s_sign_internal(kp.sk.cspan(), as_bytes(kMsg), as_bytes(kCtx), pk_seed, sig_span, true) ||
                !matches_hex(crypto::Sha384::hash(sig), "c4ea439c1f1537f7bea45522b48f665a92f41a23961b93b0475b8eb97966191b47be9bc2a85a23ddcd477bbac9301a24")) {
                return fail("FIPS 205 SLH-DSA-SHAKE-192s Sign KAT mismatch");
            }
            if (!slh_dsa_shake_192s_verify(kp.pk, as_bytes(kMsg), sig_span, as_bytes(kCtx), true)) {
                return fail("FIPS 205 SLH-DSA-SHAKE-192s Verify KAT failed");
            }
            sig[50] ^= 0x01u;
            if (slh_dsa_shake_192s_verify(kp.pk, as_bytes(kMsg), sig_span, as_bytes(kCtx), true)) {
                return fail("FIPS 205 SLH-DSA-SHAKE-192s accepted tampered signature");
            }
        }
        rep.slh_dsa_192s_ok = true;
    }

    rep.ok = true;
    rep.elapsed_ms = static_cast<double>(monotonic_ns() - t0) / 1e6;
    g_post_passed.store(true, std::memory_order_release);
    return rep;
}

} // namespace fsus::pqc
