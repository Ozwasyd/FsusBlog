import std;
import fsus.types;
import fsus.crypto;
import fsus.aeds;
import fsus.contracts;
import fsus.test;
import fsus.test.http;

using namespace fsus;
using fsus::test::check;
using fsus::test::require;

namespace {

void test_aeds_and_wire() {
    check(wire::known(wire::FrameType::ArticleList), "known(ArticleList)");
    check(wire::known(wire::FrameType::PublicSearchResult), "known(PublicSearchResult)");
    check(!wire::known(static_cast<wire::FrameType>(65534)), "!known(65534)");

    auto empty_ok = wire::Aeds::encode_empty_success();
    auto empty_view = wire::Aeds::empty_success_frame_view();
    check(crypto::fixed_time_equals(empty_ok, empty_view), "Pre-baked EmptySuccess frame view parity");
    auto ok_pay = wire::Aeds::decode(empty_view, wire::FrameType::EmptySuccess);
    check(ok_pay.size() == 4 && ok_pay[0] == 1, "EmptySuccess decode");

    // In-place single-buffer Writer::for_aeds_frame + Aeds::seal_writer
    wire::Writer w = wire::Writer::for_aeds_frame(32);
    w.i32(99);
    w.text("in-place-aeds", 64);
    auto framed = wire::Aeds::seal_writer(std::move(w), wire::FrameType::Draft);
    auto dec_pay = wire::Aeds::decode(framed, wire::FrameType::Draft);
    wire::Reader dr(dec_pay);
    check(dr.i32() == 99 && dr.text(64) == "in-place-aeds", "In-place AEDS seal_writer parity");
    dr.finish();

    wire::Draft d{42, 7, "C++23 Modules", "Zero external libraries.", true};
    auto frame = wire::Aeds::encode_record(d);
    auto d2 = wire::Aeds::decode_record<wire::Draft>(frame);
    check(d == d2, "Draft roundtrip");

    // V2.1.0 AdminArticleTrashPurge records, CommentAuthorWireView badge & unified AuthLoginFlow admin frame
    {
        wire::AdminArticleTrashPurgePreview prev{9, 1, wire::ArticleTrashPurgeDisposition::HardDelete, 0, "Trashed Title"};
        auto pf = wire::Aeds::encode_record(prev);
        check(wire::Aeds::decode_record<wire::AdminArticleTrashPurgePreview>(pf) == prev, "TrashPurgePreview roundtrip");

        wire::AdminArticleTrashPurgeIntent intent{9, 1, wire::ArticleTrashPurgeDisposition::HardDelete, crypto::make_uuid_v4()};
        auto inf = wire::Aeds::encode_record(intent);
        check(wire::Aeds::decode_record<wire::AdminArticleTrashPurgeIntent>(inf) == intent, "TrashPurgeIntent roundtrip");

        wire::AdminArticleTrashPurgeReceipt rcpt{9, 1, wire::ArticleTrashPurgeDisposition::HardDelete};
        auto rf = wire::Aeds::encode_record(rcpt);
        check(wire::Aeds::decode_record<wire::AdminArticleTrashPurgeReceipt>(rf) == rcpt, "TrashPurgeReceipt roundtrip");

        auto adm_auth = contracts::encode_auth_authenticated_admin_frame(7);
        auto adm_pay = wire::Aeds::decode(adm_auth, wire::FrameType::AuthLoginFlow);
        check(adm_pay.size() == wire::layouts::PasskeyAuthLoginFlowSize &&
              read_i32_le(adm_pay.data()) == 7 && adm_pay[4] == 1 && adm_pay[7] == 1,
              "Unified AuthLoginFlow admin frame preserves account_id");

        contracts::CommentAuthorWireView badge_author{3, "Alice", "zh-CN", "author", ""};
        contracts::CommentRootWireView rv{};
        rv.node.id = 101;
        rv.node.root_id = 101;
        rv.node.content = "Official note";
        rv.node.author = badge_author;
        std::array<contracts::CommentRootWireView, 1> roots = {rv};
        auto root_frame = contracts::encode_comment_roots_frame(roots, std::nullopt);
        auto root_pay = wire::Aeds::decode(root_frame, wire::FrameType::CommentTreeRootCursor);
        std::string_view root_sv(reinterpret_cast<const char*>(root_pay.data()), root_pay.size());
        check(root_sv.find("author") != std::string_view::npos, "CommentNodeWireView carries official author badge");
    }

    // Zero-copy pointer-span list & hot encoders match value-span encoders bit-for-bit
    std::vector<contracts::PublishedArticleRecord> recs(2);
    recs[0].id = 11; recs[0].views = 50; recs[0].published_at_ms = 1730000000000LL;
    recs[0].revision_text = std::make_shared<const contracts::PublishedRevisionText>(
        contracts::PublishedRevisionText{"First", {}, {}});
    recs[1].id = 12; recs[1].views = 80; recs[1].published_at_ms = 1730000100000LL;
    recs[1].revision_text = std::make_shared<const contracts::PublishedRevisionText>(
        contracts::PublishedRevisionText{"Second", {}, {}});
    std::array<const contracts::PublishedArticleRecord*, 2> ptrs = {&recs[0], &recs[1]};
    auto list_val = contracts::encode_article_list_frame(5, 2, recs, "cur-1");
    auto list_ptr = contracts::encode_article_list_frame_ptrs(5, 2, ptrs, "cur-1");
    check(list_val == list_ptr, "encode_article_list_frame_ptrs bit-exact parity");
    auto hot_val = contracts::encode_article_hot_frame(5, recs);
    auto hot_ptr = contracts::encode_article_hot_frame_ptrs(5, ptrs);
    check(hot_val == hot_ptr, "encode_article_hot_frame_ptrs bit-exact parity");

    // Phase 34: SWAR short-ASCII UTF-8 validation (0..96 B NUL & invalid byte sweep) + Writer move/spill
    for (std::size_t len = 1; len <= 96; ++len) {
        std::string s(len, 'A');
        check(is_valid_utf8(s) && is_valid_utf8_no_nul(s), "SWAR UTF-8 accepts pure ASCII");
        for (std::size_t pos : {std::size_t{0}, len / 2, len - 1}) {
            std::string with_nul = s;
            with_nul[pos] = '\0';
            check(is_valid_utf8(with_nul), "SWAR UTF-8 accepts NUL when allowed");
            check(!is_valid_utf8_no_nul(with_nul), "SWAR UTF-8 no-NUL rejects embedded NUL at every position");
            std::string bad = s;
            bad[pos] = static_cast<char>(0xFF);
            check(!is_valid_utf8(bad) && !is_valid_utf8_no_nul(bad), "SWAR UTF-8 rejects invalid 0xFF byte");
        }
    }
    check(is_valid_utf8_no_nul("FsusBlogV3 中文🚀") && is_valid_utf8_no_nul(std::string(70, 'x') + "中文🚀"),
          "UTF-8 validates multibyte sequences across <64 and >=64 boundaries");
    {
        wire::Writer w1 = wire::Writer::for_aeds_frame(16);
        w1.i32(777);
        wire::Writer w2(std::move(w1)); // inline move
        w2.text(std::string(600, 'z'), 1024); // spill inline -> heap
        wire::Writer w3(std::move(w2)); // heap move
        auto f = wire::Aeds::seal_writer(std::move(w3), wire::FrameType::Draft);
        wire::Reader rr(wire::Aeds::decode(f, wire::FrameType::Draft));
        check(rr.i32() == 777 && rr.text(1024) == std::string(600, 'z'), "Direct-pointer Writer move and spill parity");
        rr.finish();
    }

    // Check both sides of the inline payload boundary, including moved writers.
    std::vector<std::uint8_t> storage(wire::limits::MaxPayloadBytes + 1);
    for (std::size_t i = 0; i < storage.size(); ++i) storage[i] = static_cast<std::uint8_t>(i * 73 + (i >> 8));
    const std::span<const std::uint8_t> source(storage);
    const auto type = wire::FrameType::ArticleDetail;
    for (const std::size_t n : {0, 1, 16, 496, 497, 511, 512, 513, 1024, 1025, 65536, 4194304}) {
        const auto data = source.first(n);
        const auto expected = wire::Aeds::encode(type, data);
        check(std::ranges::equal(wire::Aeds::decode(expected, type), data), "AEDS contiguous frame parity");
        for (const auto split : {std::size_t{0}, n / 2, n}) {
            check(wire::Aeds::encode(type, data.first(split), data.subspan(split)) == expected,
                  "AEDS two-span frame parity");
        }

        auto first = wire::Writer::for_aeds_frame();
        first.fixed_bytes(data.first(n / 2));
        auto second = std::move(first);
        second.fixed_bytes(data.subspan(n / 2));
        wire::Writer final_writer(2048);
        final_writer = std::move(second);
        const bool heap = final_writer.using_heap();
        check(heap == (n > wire::Writer::InlineCap), "Reserved frame header preserves inline payload space");
        const auto* allocation = final_writer.raw_data();
        auto sealed = wire::Aeds::seal_writer(std::move(final_writer), type);
        check(sealed == expected && (!heap || sealed.data() == allocation), "AEDS transfers heap storage in place");
        check(final_writer.written().empty() && final_writer.reserved_header() == 0, "Sealed writer can be reused");
    }
    // Grow from inline into a length-prefixed field, spill again from
    // heap, then append a fixed field and a scalar.
    for (const std::size_t n : {4095, 4096, 4097, 65536}) {
        auto fields = wire::Writer::for_aeds_frame();
        const std::string body(n, 'z');
        fields.i32(17).text(body, 65536).bytes(source.first(n)).fixed_bytes(source.first(n)).i64(42);
        auto sealed = wire::Aeds::seal_writer(std::move(fields), type);
        wire::Reader reader(wire::Aeds::decode(sealed, type));
        check(reader.i32() == 17 && reader.text(65536) == body, "Large AEDS text retained across growth");
        check(reader.i32() == static_cast<std::int32_t>(n) && std::ranges::equal(reader.fixed_bytes(n), source.first(n)),
              "Large AEDS byte string and length retained");
        check(std::ranges::equal(reader.fixed_bytes(n), source.first(n)) && reader.i64() == 42,
              "AEDS fixed field and trailing scalar retained");
        reader.finish();
    }
    {
        auto self = wire::Writer::for_aeds_frame(600);
        self.fixed_bytes(source.first(600));
        self.bytes(self.written().first(73));
        auto sealed = wire::Aeds::seal_writer(std::move(self), type);
        wire::Reader r(wire::Aeds::decode(sealed, type));
        check(std::ranges::equal(r.fixed_bytes(600), source.first(600)) && r.i32() == 73 &&
              std::ranges::equal(r.fixed_bytes(73), source.first(73)), "Writer can grow while appending its own view");
        r.finish();
    }
    auto rejects = [](auto fn) {
        try {
            fn();
        } catch (const ProtocolError&) {
            return true;
        }
        return false;
    };
    check(rejects([&] { (void)wire::Aeds::encode(type, source); }), "AEDS oversized source rejected");
    check(rejects([&] { (void)wire::Aeds::encode(type, source.first(1), source.subspan(1)); }),
          "AEDS oversized combined source rejected");
    check(rejects([] { (void)wire::Writer::for_aeds_frame(std::numeric_limits<std::size_t>::max()); }),
          "AEDS header reservation cannot wrap");

    // Flip one bit. All checksum paths must reject corruption.
    frame.back() ^= 0x01;
    bool caught = false;
    try {
        (void)wire::Aeds::decode_record<wire::Draft>(frame);
    } catch (const ProtocolError&) {
        caught = true;
    }
    check(caught, "CRC16 corruption detection");
    std::cout << "  [PASS] AEDS v2 In-Place Framing, Zero-Copy Ptr Encoders, CRC16 & Record Codec\n";
}

void test_aeds_crc16_fold_boundaries() {
    check(wire::Aeds::crc16(as_bytes("123456789")) == 0x4b37u, "AEDS CRC16 standard vector");
    auto reference = [](std::span<const std::uint8_t> bytes) {
        std::uint32_t crc = wire::header::CrcInitial;
        for (const auto byte : bytes) {
            crc ^= byte;
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc >> 1) ^ ((crc & 1) != 0 ? wire::header::CrcPolynomial : 0);
            }
        }
        return crc;
    };
    std::vector<std::uint8_t> input(65536 + 64);
    std::uint32_t random = 0x7654321u;
    for (auto& byte : input) {
        random = random * 1664525u + 1013904223u;
        byte = static_cast<std::uint8_t>(random >> 24);
    }
    // End at the allocation boundary as well, so ASan sees any tail overread.
    for (std::size_t len = 16; len <= 544; ++len) {
        const auto last = std::span<const std::uint8_t>(input).last(len);
        check(wire::Aeds::crc16(last) == reference(last), "AEDS CRC16 ends at the input boundary");
    }
    for (std::size_t offset = 0; offset < 64; ++offset) {
        auto tail = std::span<const std::uint8_t>(input).subspan(offset);
        for (std::size_t len = 0; len <= 544; ++len) {
            check(wire::Aeds::crc16(tail.first(len)) == reference(tail.first(len)),
                  "AEDS CRC16 matches bitwise reference at vector and lane boundaries");
        }
        for (const std::size_t len : {767, 768, 769, 1023, 1024, 1025, 4093, 4096, 4099, 65536}) {
            check(wire::Aeds::crc16(tail.first(len)) == reference(tail.first(len)),
                  "AEDS CRC16 matches bitwise reference on large unaligned frames");
        }
    }
}

const fsus::test::Registrar reg_aeds_wire{"aeds", "wire_records", fsus::test::Tier::Fast, test_aeds_and_wire};
const fsus::test::Registrar reg_aeds_crc16{"aeds", "crc16_fold_boundaries", fsus::test::Tier::Fast, test_aeds_crc16_fold_boundaries};

} // namespace
