template<size_t N>
static bool matches(const std::array<uint8_t, N>& actual, const uint8_t (&expected)[N]) {
    for (size_t j = 0; j < N; ++j) if (actual[j] != expected[j]) return false;
    return true;
}
template<class Hash>
static auto fragments(std::span<const uint8_t> data) {
    Hash hash;
    for (size_t n : {127u, 1282u}) {
        auto chunk = data.first(std::min(n, data.size()));
        hash.update(chunk);
        data = data.subspan(chunk.size());
    }
    hash.update(data);
    return hash.finalize();
}

extern "C" void run() {
    say(has_sha512_ni() ? "SHA512-NI " : __builtin_cpu_supports("avx2") &&
        __builtin_cpu_supports("bmi2") ? "AVX2 " : "Scalar ");
    std::array<uint8_t, 48> key{};
    for (size_t j = 0; j < key.size(); ++j) key[j] = j;
    for (const auto& i : inputs) {
        auto* p = scratch + (i.length & 63);
        for (unsigned j = 0; j < i.length; ++j) p[j] = j * 37 + j / 19 + i.length;
        const std::span<const uint8_t> msg(p, i.length);
        if (!matches(Sha384::hash(msg), i.digest384)) { say("FAIL 384\n"); return; }
        if (!matches(Sha512::hash(msg), i.digest512)) { say("FAIL 512\n"); return; }
        if (!matches(fragments<Sha384>(msg), i.digest384)) { say("FAIL incremental 384\n"); return; }
        if (!matches(fragments<Sha512>(msg), i.digest512)) { say("FAIL incremental 512\n"); return; }
        if (!matches(hmac_sha384(key, msg), i.mac)) { say("FAIL HMAC\n"); return; }
    }
    say("SHA384 SHA512 HMAC-SHA384 165 checks PASSED\n");
}
