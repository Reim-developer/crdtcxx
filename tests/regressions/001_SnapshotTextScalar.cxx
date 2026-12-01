// 001_SnapshotTextScalar: a snapshot whose text node holds a
// non-string scalar must be rejected.
//
// Bug: the snapshot decoder accepted any scalar tag for a list/text
// element, so a mutated snapshot (one bit-flip from a libFuzzer unit)
// loaded fine while its text element carried an int. load_snapshot
// returned ok, but every read then failed: dump() threw
// std::bad_variant_access in the text renderer's std::get<std::string>
// and came back internal_error. Found by CI's fuzz job on the v0.7.0
// tip (run 46480600688).
//
// Fix commit: 25cd5d2 (the decoder now rejects a text element that
// holds a child node or, when live, anything but one Unicode scalar,
// and rejects a container tag in any scalar slot).
// The crashing bytes live in fuzz/corpus/snapshot_text_scalar.hex and
// are also covered by the corpus replay test.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace {

crdt::path k(const char* a) { return {crdt::path_segment::key_of(a)}; }

std::string dump(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

std::vector<std::uint8_t> snapshot(crdt::doc& d) {
    std::vector<std::uint8_t> out;
    EXPECT_FALSE(d.snapshot(out));
    return out;
}

std::map<std::uint64_t, std::uint64_t> vec(crdt::doc& d) {
    std::map<std::uint64_t, std::uint64_t> out;
    EXPECT_FALSE(d.state_vector(out));
    return out;
}

std::vector<std::uint8_t> decode_hex(const char* hex) {
    std::vector<std::uint8_t> out;
    for (const char* p = hex; *p != '\0'; p += 2) {
        const auto nibble = [](char c) {
            if (c >= '0' && c <= '9') return c - '0';
            return c - 'a' + 10;
        };
        out.push_back(static_cast<std::uint8_t>((nibble(p[0]) << 4) |
                                                nibble(p[1])));
    }
    return out;
}

const std::error_code kBadData =
    crdt::make_error_code(crdt::errc::bad_data);

// A doc with every node kind, for the round-trip check.
void build_mixed(crdt::doc& d) {
    EXPECT_FALSE(d.put({}, "title", crdt::value{"Shopping"}));
    EXPECT_FALSE(d.make_list({}, "items"));
    EXPECT_FALSE(d.insert(k("items"), 0, crdt::value{std::int64_t{3}}));
    EXPECT_FALSE(d.insert(k("items"), 1, crdt::value{"bread"}));
    EXPECT_FALSE(d.put_counter({}, "views"));
    EXPECT_FALSE(d.increment(k("views"), 5));
    EXPECT_FALSE(d.make_text({}, "body"));
    EXPECT_FALSE(d.insert_text(k("body"), 0, "hello"));
    EXPECT_FALSE(d.make_map({}, "meta"));
    EXPECT_FALSE(d.put(k("meta"), "by", crdt::value{"bob"}));
}

}  // namespace

TEST(Snapshot, TextElementScalarRejected) {
    // The crashing libFuzzer input, as hex text (291 bytes).
    const std::vector<std::uint8_t> crash = decode_hex(
        "4352445301000100000003000000000000000400000000000000020000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000003000000010000006c03000000"
        "0000000003000000000000000001030000000000000003000000000000000100"
        "0000780100000000000000030000000000000000000201008000000000000100"
        "0000790200000000000000030000000000000000000202000000000000000300"
        "0000000000000300000000000000030000000000000000000000000000000001"
        "0000006c00000000000000000000000000000000010000000400000000000000"
        "0300000000000000000000000000000000000000000000000000020700000000"
        "000000");
    ASSERT_EQ(crash.size(), 291u);
    crdt::doc a(1);
    build_mixed(a);
    const std::string before = dump(a);
    const std::map<std::uint64_t, std::uint64_t> vec_before = vec(a);
    const std::size_t ops_before = a.op_count();
    EXPECT_EQ(a.load_snapshot(crash), kBadData);
    EXPECT_EQ(dump(a), before);
    EXPECT_EQ(vec(a), vec_before);
    EXPECT_EQ(a.op_count(), ops_before);

    // The same gap, one variant per rule the decoder now enforces:
    // a text element holding two code points, a text element holding
    // a child node, a text element holding invalid UTF-8, a map entry
    // holding a container tag in its scalar slot, and a list element
    // doing the same. None of these is a state a real doc can be in.
    const char* bad_hex[] = {
        // Text element with a 2-code-point string scalar ("ab").
        "435244530100010000000300000000000000040000000000000002000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000001000000010000006c03000000000000000300000000000000000103000000000000000300000000000000030000000000000003000000000000000300000000000000000000000000000000010000006c00000000000000000000000000000000010000000400000000000000030000000000000000000000000000000000000000000000000004020000006162",
        // Text element holding a child node.
        "435244530100010000000300000000000000050000000000000003000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000001000000010000006c03000000000000000300000000000000000103000000000000000300000000000000030000000000000003000000000000000300000000000000000000000000000000010000006c00000000000000000000000000000000010000000400000000000000030000000000000000000000000000000000000000000000000105000000000000000300000000000000050000000000000003000000000000000003000000000000000300000000000000000000000400000000000000030000000000000000000000",
        // Text element holding invalid UTF-8 (one 0x80 byte).
        "435244530100010000000300000000000000040000000000000002000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000001000000010000006c03000000000000000300000000000000000103000000000000000300000000000000030000000000000003000000000000000300000000000000000000000000000000010000006c000000000000000000000000000000000100000004000000000000000300000000000000000000000000000000000000000000000000040100000080",
        // Map entry with a container tag (map) in its scalar slot.
        "435244530100010000000300000000000000010000000000000001000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000001000000010000007801000000000000000300000000000000000005",
        // List element with a container tag (counter) in its scalar slot.
        "435244530100010000000300000000000000030000000000000002000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000001000000010000006c03000000000000000300000000000000000103000000000000000300000000000000030000000000000003000000000000000100000000000000000000000000000000010000006c00000000000000000000000000000000010000000400000000000000030000000000000000000000000000000000000000000000000007",
    };
    for (const char* hex : bad_hex) {
        const std::vector<std::uint8_t> bytes = decode_hex(hex);
        crdt::doc d(2);
        EXPECT_EQ(d.load_snapshot(bytes), kBadData);
        EXPECT_EQ(dump(d), "{}");
        EXPECT_EQ(d.op_count(), 0u);
    }

    // And the rule does not over-reject: a text element holding one
    // multi-byte code point round-trips through a snapshot.
    crdt::doc t(3);
    EXPECT_FALSE(t.make_text({}, "body"));
    EXPECT_FALSE(t.insert_text(k("body"), 0, "\xc3\xa9"));  // U+00E9, 2 bytes, 1 code point
    crdt::doc u(4);
    EXPECT_FALSE(u.load_snapshot(snapshot(t)));
    EXPECT_EQ(dump(u), dump(t));
}

