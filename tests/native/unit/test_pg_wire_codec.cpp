import std;
import fsus.types;
import fsus.crypto;
import fsus.json;
import fsus.pg;
import fsus.test;

using namespace fsus;
using fsus::test::check;
using fsus::test::require;

namespace {

void test_pg_incremental_message_reader() {
    using pg::wire_detail::MessageReader;
    using pg::wire_detail::MessageView;
    MessageReader rx;
    MessageView out;
    auto frame = [](char type, std::size_t size) {
        std::vector<std::uint8_t> bytes(5 + size);
        bytes[0] = static_cast<std::uint8_t>(type);
        write_u32_be(bytes.data() + 1, static_cast<std::uint32_t>(4 + size));
        for (std::size_t i = 0; i < size; ++i) bytes[5 + i] = static_cast<std::uint8_t>(i * 37 + type);
        return bytes;
    };
    auto feed = [&](std::span<const std::uint8_t> bytes) {
        const auto space = rx.writable();
        check(bytes.size() <= space.size(), "Fragment fits offered PG buffer");
        std::ranges::copy(bytes, space.begin());
        rx.commit(bytes.size());
    };

    const auto small = frame('D', 9);
    check(!rx.take(out), "Empty PG decoder has no message");
    feed(std::span(small).first(2));
    check(!rx.take(out), "PG decoder retains a partial header");
    feed(std::span(small).subspan(2, 5));
    check(!rx.take(out) && rx.has_buffered(), "PG decoder retains a partial body");
    feed(std::span(small).subspan(7));
    check(rx.take(out) && out.type == 'D' && std::ranges::equal(out.body, std::span(small).subspan(5)),
          "Fragmented PostgreSQL message yields the exact body");
    check(!rx.has_buffered() && !rx.take(out), "PG message consumed exactly once");

    const auto empty = frame('I', 0);
    std::vector<std::uint8_t> pair(small);
    pair.insert(pair.end(), empty.begin(), empty.end());
    const auto* initial = rx.writable().data();
    feed(pair);
    check(rx.take(out) && out.body.data() == initial + 5, "Buffered PG row is borrowed without a copy");
    check(rx.take(out) && out.type == 'I' && out.body.empty() && !rx.has_buffered(),
          "Coalesced zero-body PG message preserves order");

    const auto discarded = frame('N', MessageReader::BufferCapacity + 256);
    feed(std::span(discarded).first(517));
    check(!rx.take(out), "Partial overflow PG body waits for more bytes");
    rx.reset();
    check(!rx.has_buffered() && !rx.take(out), "Reset discards a partial overflow PG body");

    char type = 'D';
    for (const auto size : {MessageReader::BufferCapacity, MessageReader::BufferCapacity + 77,
                            MessageReader::BufferCapacity * 3, MessageReader::BufferCapacity + 125,
                            MessageReader::BufferCapacity * 2}) {
        const auto large = frame(type, size);
        std::size_t pos = 0;
        for (;;) {
            const bool ready = rx.take(out);
            if (ready) break;
            check(pos < large.size(), "A completed PG body never asks for extra bytes");
            const auto space = rx.writable().size();
            if (size > MessageReader::BufferCapacity && pos >= 5) {
                check(space == large.size() - pos, "Overflow writable span stops at the current PG body boundary");
            }
            const auto count = std::min({space, large.size() - pos, std::size_t{4093}});
            check(count > 0, "PG decoder always offers progress on incomplete inputs");
            feed(std::span(large).subspan(pos, count));
            pos += count;
        }
        check(pos == large.size() && out.type == type && std::ranges::equal(out.body, std::span(large).subspan(5)),
              "PG buffer compaction and overflow keep exact data");
        check(!rx.take(out), "PG overflow state resets after delivery");
        feed(empty);
        check(rx.take(out) && out.type == 'I' && !rx.has_buffered(), "PG decoder resumes with next message");
        ++type;
    }

    // Proactive tail compaction: fill near BufferCapacity with a small split tail frame,
    // verify writable() compacts instead of forcing a tiny tail read, and preserves exact payload.
    {
        const auto filler = frame('D', MessageReader::BufferCapacity - 600);
        const auto tail_msg = frame('D', 500);
        std::vector<std::uint8_t> combined(filler);
        combined.insert(combined.end(), tail_msg.begin(), tail_msg.begin() + 200);
        feed(combined);
        check(rx.take(out) && out.body.size() == MessageReader::BufferCapacity - 600, "Take bulk filler frame");
        check(!rx.take(out), "Tail split frame waits for remaining 305 bytes");
        const auto room_after_compact = rx.writable();
        check(room_after_compact.size() >= MessageReader::BufferCapacity - 256,
              "Proactive tail compaction restores full read window instead of short tail read");
        feed(std::span(tail_msg).subspan(200));
        check(rx.take(out) && std::ranges::equal(out.body, std::span(tail_msg).subspan(5)),
              "Proactively compacted split PG frame preserves exact payload");
    }
}

void test_pg_wire_sbo_binary_arrays_and_rowview() {
    // 1. Verify 32-byte SBO PgParam performs ZERO heap allocations for scalars, UUIDs, SHA-256 digests, short text, and empty arrays
    auto p_bool = pg::PgParam::boolean(true);
    auto p_i16 = pg::PgParam::i16(-1234);
    auto p_i32 = pg::PgParam::i32(424242);
    auto p_i64 = pg::PgParam::i64(9'000'000'000'123LL);
    auto p_f64 = pg::PgParam::f64(3.1415926535);
    Uuid u{};
    for (std::size_t i = 0; i < 16; ++i) u.bytes[i] = static_cast<std::uint8_t>(0xA0 + i);
    auto p_uuid = pg::PgParam::uuid(u);
    auto p_ts = pg::PgParam::timestamptz_ms(1'730'000'000'500LL);
    std::array<std::uint8_t, 32> dig{};
    for (std::size_t i = 0; i < 32; ++i) dig[i] = static_cast<std::uint8_t>(i * 7);
    auto p_dig = pg::PgParam::bytea(dig);
    auto p_txt = pg::PgParam::text("hello-pg18-sbo");
    auto p_empty_arr = pg::PgParam::i32_array({});

    check(!p_bool.use_heap && p_bool.data_span().size() == 1 && p_bool.data_span()[0] == 1, "PgParam::boolean SBO");
    check(!p_i16.use_heap && p_i16.data_span().size() == 2, "PgParam::i16 SBO");
    check(!p_i32.use_heap && p_i32.data_span().size() == 4, "PgParam::i32 SBO");
    check(!p_i64.use_heap && p_i64.data_span().size() == 8, "PgParam::i64 SBO");
    check(!p_f64.use_heap && p_f64.data_span().size() == 8, "PgParam::f64 SBO");
    check(!p_uuid.use_heap && p_uuid.data_span().size() == 16, "PgParam::uuid SBO");
    check(!p_ts.use_heap && p_ts.data_span().size() == 8, "PgParam::timestamptz_ms SBO");
    check(!p_dig.use_heap && p_dig.data_span().size() == 32, "PgParam::bytea 32-byte SHA-256 digest fits inline SBO");
    check(!p_txt.use_heap && p_txt.data_span().size() == 14, "PgParam::text short SBO");
    check(!p_empty_arr.use_heap && p_empty_arr.is_binary && p_empty_arr.data_span().size() == 12, "PgParam empty binary array SBO");

    // 1b. Verify zero-copy borrowed-span PgParam (text_view, jsonb_view, bytea_view, from_borrowed)
    std::string large_body(4096, 'Z');
    auto p_btxt = pg::PgParam::text_view(large_body);
    check(p_btxt.use_borrowed && !p_btxt.use_heap && !p_btxt.is_null && !p_btxt.is_binary &&
          p_btxt.type_oid == pg::oid::Text && p_btxt.data_span().size() == large_body.size() &&
          p_btxt.data_span().data() == reinterpret_cast<const std::uint8_t*>(large_body.data()),
          "PgParam::text_view borrows large payload with zero heap allocation or copy");

    auto p_btxt_empty = pg::PgParam::text_view(std::string_view{});
    check(p_btxt_empty.use_borrowed && !p_btxt_empty.use_heap && !p_btxt_empty.is_null &&
          p_btxt_empty.data_span().empty(),
          "PgParam::text_view preserves empty non-null string_view");

    std::string json_payload = R"({"kind":"phase25","ok":true,"padding":"0123456789abcdef0123456789abcdef"})";
    auto p_bjson = pg::PgParam::jsonb_view(json_payload);
    check(p_bjson.use_borrowed && !p_bjson.use_heap && !p_bjson.is_null && !p_bjson.is_binary &&
          p_bjson.type_oid == pg::oid::Jsonb && p_bjson.data_span().size() == json_payload.size() &&
          p_bjson.data_span().data() == reinterpret_cast<const std::uint8_t*>(json_payload.data()),
          "PgParam::jsonb_view borrows JSONB text payload without copying");

    std::vector<std::uint8_t> raw_blob(256, 0x5AU);
    auto p_bbytea = pg::PgParam::bytea_view(raw_blob);
    check(p_bbytea.use_borrowed && !p_bbytea.use_heap && !p_bbytea.is_null && p_bbytea.is_binary &&
          p_bbytea.type_oid == pg::oid::Bytea && p_bbytea.data_span().size() == raw_blob.size() &&
          p_bbytea.data_span().data() == raw_blob.data(),
          "PgParam::bytea_view borrows binary payload without copying");

    auto p_bbytea_empty = pg::PgParam::bytea_view({});
    check(p_bbytea_empty.use_borrowed && !p_bbytea_empty.use_heap && !p_bbytea_empty.is_null &&
          p_bbytea_empty.is_binary && p_bbytea_empty.data_span().empty(),
          "PgParam::bytea_view preserves empty non-null bytea");

    std::optional<std::string> opt_present = large_body;
    std::optional<std::string> opt_missing = std::nullopt;
    auto p_fb_str = pg::PgParam::from_borrowed(large_body);
    auto p_fb_opt_val = pg::PgParam::from_borrowed(opt_present);
    auto p_fb_opt_null = pg::PgParam::from_borrowed(opt_missing);
    auto p_fb_blob = pg::PgParam::from_borrowed(raw_blob);
    auto p_fb_int = pg::PgParam::from_borrowed(std::int64_t{123456});
    check(p_fb_str.use_borrowed && !p_fb_str.use_heap && p_fb_str.data_span().size() == large_body.size(),
          "PgParam::from_borrowed(std::string) borrows zero-copy");
    check(p_fb_opt_val.use_borrowed && !p_fb_opt_val.is_null && p_fb_opt_val.data_span().size() == large_body.size(),
          "PgParam::from_borrowed(std::optional<std::string> with value) borrows zero-copy");
    check(p_fb_opt_null.is_null && !p_fb_opt_null.use_heap && !p_fb_opt_null.use_borrowed,
          "PgParam::from_borrowed(nullopt) encodes SQL NULL");
    check(p_fb_blob.use_borrowed && p_fb_blob.is_binary && p_fb_blob.data_span().data() == raw_blob.data(),
          "PgParam::from_borrowed(std::vector<uint8_t>) borrows zero-copy");
    check(!p_fb_int.use_borrowed && !p_fb_int.use_heap && p_fb_int.is_binary && p_fb_int.data_span().size() == 8,
          "PgParam::from_borrowed(int64_t) keeps inline SBO");

    // 2. Verify native PostgreSQL binary array encode -> PgCell binary decode roundtrip
    std::array<std::int32_t, 4> i32s = {-7, 0, 42, 1'000'001};
    auto pa32 = pg::PgParam::i32_array(i32s);
    check(pa32.is_binary && pa32.type_oid == pg::oid::Int4Array, "PgParam::i32_array binary wire");
    pg::PgCell c32;
    c32.type_oid = pg::oid::Int4Array;
    c32.is_binary = true;
    c32.assign_bytes(pa32.data_span().data(), pa32.data_span().size());
    auto dec32 = c32.as_i32_array();
    check(dec32.size() == 4 && dec32[0] == -7 && dec32[2] == 42 && dec32[3] == 1'000'001, "PgCell binary int4[] decode");
    check(c32.as_str() == "{-7,0,42,1000001}", "PgCell binary int4[] as_str fallback");

    std::array<std::int64_t, 3> i64s = {-9'000'000'000LL, 0LL, 9'000'000'000LL};
    auto pa64 = pg::PgParam::i64_array(i64s);
    pg::PgCell c64;
    c64.type_oid = pg::oid::Int8Array;
    c64.is_binary = true;
    c64.assign_bytes(pa64.data_span().data(), pa64.data_span().size());
    auto dec64 = c64.as_i64_array();
    check(dec64.size() == 3 && dec64[0] == -9'000'000'000LL && dec64[2] == 9'000'000'000LL, "PgCell binary int8[] decode");

    std::array<std::string, 3> txts = {"alpha", "beta,with,commas", "gamma\"quote"};
    auto patxt = pg::PgParam::text_array(txts);
    pg::PgCell ctxt;
    ctxt.type_oid = pg::oid::TextArray;
    ctxt.is_binary = true;
    ctxt.assign_bytes(patxt.data_span().data(), patxt.data_span().size());
    auto dectxt = ctxt.as_text_array();
    check(dectxt.size() == 3 && dectxt[0] == "alpha" && dectxt[1] == "beta,with,commas" && dectxt[2] == "gamma\"quote",
          "PgCell binary text[] decode preserves commas and quotes without escaping");

    // 3. Verify zero-copy PgRowView direct decoding over wire buffers
    std::array<pg::PgRowView::CellSlice, 6> slices = {{
        {p_bool.data_span().data(), p_bool.data_span().size(), pg::oid::Bool, false, true},
        {p_i32.data_span().data(), p_i32.data_span().size(), pg::oid::Int4, false, true},
        {p_i64.data_span().data(), p_i64.data_span().size(), pg::oid::Int8, false, true},
        {p_uuid.data_span().data(), p_uuid.data_span().size(), pg::oid::Uuid, false, true},
        {p_ts.data_span().data(), p_ts.data_span().size(), pg::oid::Timestamptz, false, true},
        {p_txt.data_span().data(), p_txt.data_span().size(), pg::oid::Text, false, false},
    }};
    pg::PgRowView rv(slices.data(), slices.size());
    auto [ub, ui32, ui64, uu, uts, usv] = rv.unpack<bool, std::int32_t, std::int64_t, Uuid, pg::PgUnixMs, std::string_view>();
    check(ub == true && ui32 == 424242 && ui64 == 9'000'000'000'123LL &&
          uu == u && uts == 1'730'000'000'500LL && usv == "hello-pg18-sbo",
          "PgRowView zero-copy unpack<> binary + text field decoding");

    // 3b. Verify binary timestamptz floor division for pre-2000 negative microseconds (UTC epoch 2000-01-01T00:00:00Z)
    constexpr std::int64_t kPgEpochUnixMs = 946'684'800'000LL;
    auto check_pg_ts_us = [&](std::int64_t pg_us, std::int64_t expected_unix_ms, std::string_view label) {
        std::array<std::uint8_t, 8> raw{};
        write_i64_be(raw.data(), pg_us);
        pg::PgRowView::CellSlice sl{raw.data(), raw.size(), pg::oid::Timestamptz, false, true};
        pg::PgRowView ts_rv(&sl, 1);
        check(ts_rv.as_unix_ms(0) == expected_unix_ms, label);
    };
    check_pg_ts_us(0, kPgEpochUnixMs, "PG epoch 0us maps to 2000-01-01T00:00:00.000Z");
    check_pg_ts_us(999, kPgEpochUnixMs, "+999us floors to +0ms");
    check_pg_ts_us(1000, kPgEpochUnixMs + 1, "+1000us maps to +1ms");
    check_pg_ts_us(-1, kPgEpochUnixMs - 1, "-1us floors to -1ms (1999-12-31T23:59:59.999Z)");
    check_pg_ts_us(-999, kPgEpochUnixMs - 1, "-999us floors to -1ms");
    check_pg_ts_us(-1000, kPgEpochUnixMs - 1, "-1000us maps to -1ms");
    check_pg_ts_us(-1001, kPgEpochUnixMs - 2, "-1001us floors to -2ms");

    // 4. Verify C++23 generic helpers: parse_int, SignedCursor, json::obj/assign_if
    check(parse_int<std::int32_t>("42", true) == 42 && !parse_int<std::int32_t>("042", true).has_value() &&
          !parse_int<std::int32_t>("+1", true).has_value() && parse_int<std::int64_t>("-99", true) == -99,
          "parse_int strict mode semantics");
    std::array<std::uint8_t, 32> ckey{};
    ckey[0] = 0x5A; ckey[31] = 0xA5;
    using TestCur = crypto::SignedCursor<16, std::int64_t, std::int32_t>;
    std::string ctok = TestCur::encode_scoped(ckey, "home|latest", std::int64_t{77}, 20);
    auto cdec = TestCur::decode_scoped(ckey, ctok, "home|latest");
    check(cdec.has_value() && std::get<0>(*cdec) == 77 && std::get<1>(*cdec) == 20 &&
          !TestCur::decode_scoped(ckey, ctok, "wrong").has_value(),
          "SignedCursor encode_scoped / decode_scoped tamper & scope check");
    auto jobj = json::obj("name", "fsus", "n", 7, "ok", true);
    std::string jname; std::int32_t jn = 0; bool jok = false;
    jobj.assign_if("name", jname, true); jobj.assign_if("n", jn); jobj.assign_if("ok", jok);
    check(jname == "fsus" && jn == 7 && jok && jobj.str_or("missing", "def") == "def",
          "json::obj / assign_if / str_or verified");

    std::cout << "  [PASS] PostgreSQL v3 Wire 32B-SBO, Native Binary Arrays & Zero-Copy PgRowView\n";
}

void test_pg_tls_config_parsing() {
    // Default TCP connection string MUST fail-closed to sslmode=verify-full
    auto def_uri = pg::PgConnectionConfig::parse("postgresql://app:pw@10.0.0.5:5432/blog");
    check(def_uri.ssl_mode == pg::PgSslMode::VerifyFull && !def_uri.ssl_pq_only,
          "Default TCP PostgreSQL URI enforces sslmode=verify-full");

    auto pq_uri = pg::PgConnectionConfig::parse(
        "postgresql://app:pw@127.0.0.1:5432/blog?sslmode=verify-full&sslrootcert=/tmp/ca.pem&ssl_pq_only=1");
    check(pq_uri.ssl_mode == pg::PgSslMode::VerifyFull &&
          pq_uri.ssl_root_cert == "/tmp/ca.pem" && pq_uri.ssl_pq_only,
          "URI parses sslmode, sslrootcert, and ssl_pq_only");

    auto kv = pg::PgConnectionConfig::parse(
        "Host=127.0.0.1;Port=5432;Database=blog;Username=app;Password=pw;SSL Mode=Disable");
    check(kv.ssl_mode == pg::PgSslMode::Disable && kv.ssl_mode_explicit,
          "KV connection string parses explicit SSL Mode=Disable");

    bool rejected_bad = false;
    try {
        (void)pg::PgConnectionConfig::parse("postgresql://app@127.0.0.1/blog?sslmode=bogus");
    } catch (const pg::PgError&) {
        rejected_bad = true;
    }
    check(rejected_bad, "Unknown sslmode fails closed with PgError");

    std::cout << "  [PASS] PostgreSQL TLS sslmode/sslrootcert/ssl_pq_only Config Parsing\n";
}

const fsus::test::Registrar reg_pg_reader{"pg_codec", "incremental_message_reader", fsus::test::Tier::Fast, test_pg_incremental_message_reader};
const fsus::test::Registrar reg_pg_sbo{"pg_codec", "wire_sbo_arrays_rowview", fsus::test::Tier::Fast, test_pg_wire_sbo_binary_arrays_and_rowview};
const fsus::test::Registrar reg_pg_tls_cfg{"pg_codec", "tls_config_parsing", fsus::test::Tier::Fast, test_pg_tls_config_parsing};

} // namespace
