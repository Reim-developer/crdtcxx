// Text type tests: per-character collaborative text — API, UTF-8
// code-point indices, kind transitions, patches, and wire
// compatibility with v0.4.0.
#include "crdtcxx/crdtcxx.hxx"
#include "utf8.hxx"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace {

crdt::path k(const char* key) { return {crdt::path_segment::key_of(key)}; }

std::string dump(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

std::string get_str(crdt::doc& d, const crdt::path& p) {
    crdt::value v;
    EXPECT_FALSE(d.get(p, v));
    EXPECT_EQ(v.type(), crdt::value::kind::string);
    return std::get<std::string>(v.data);
}

std::vector<crdt::patch> drain(crdt::doc& d) {
    std::vector<crdt::patch> patches;
    EXPECT_FALSE(d.take_patches(patches));
    return patches;
}

bool is_err(const std::error_code& ec, crdt::errc e) {
    return ec == crdt::make_error_code(e);
}

std::vector<std::uint8_t> save(crdt::doc& d) {
    std::vector<std::uint8_t> out;
    EXPECT_FALSE(d.save(out));
    return out;
}

}  // namespace

TEST(Text, BasicInsertDelete) {
    crdt::doc d(1);
    ASSERT_FALSE(d.make_text({}, "body"));
    EXPECT_EQ(get_str(d, k("body")), "");
    ASSERT_FALSE(d.insert_text(k("body"), 0, "hello"));
    ASSERT_FALSE(d.insert_text(k("body"), 5, " world"));
    ASSERT_FALSE(d.insert_text(k("body"), 5, ","));
    EXPECT_EQ(get_str(d, k("body")), "hello, world");
    EXPECT_EQ(dump(d), "{\"body\":\"hello, world\"}");
    ASSERT_FALSE(d.delete_text(k("body"), 5, 2));
    EXPECT_EQ(get_str(d, k("body")), "helloworld");
    // One op per call, not per character.
    EXPECT_EQ(d.op_count(), 5u);  // make + 3 inserts + 1 delete
}

TEST(Text, IndicesHeadMiddleTail) {
    crdt::doc d(1);
    ASSERT_FALSE(d.make_text({}, "t"));
    ASSERT_FALSE(d.insert_text(k("t"), 0, "b"));
    ASSERT_FALSE(d.insert_text(k("t"), 0, "a"));  // head
    ASSERT_FALSE(d.insert_text(k("t"), 2, "c"));  // tail
    ASSERT_FALSE(d.insert_text(k("t"), 2, "X"));  // middle
    EXPECT_EQ(get_str(d, k("t")), "abXc");
    ASSERT_FALSE(d.delete_text(k("t"), 1, 2));  // "bX" gone
    EXPECT_EQ(get_str(d, k("t")), "ac");
    ASSERT_FALSE(d.delete_text(k("t"), 0, 2));  // whole text
    EXPECT_EQ(get_str(d, k("t")), "");
    // Empty insert / empty delete: success, no op.
    const std::size_t ops = d.op_count();
    ASSERT_FALSE(d.insert_text(k("t"), 0, ""));
    ASSERT_FALSE(d.delete_text(k("t"), 0, 0));
    EXPECT_EQ(d.op_count(), ops);
}

TEST(Text, IndexErrors) {
    crdt::doc d(1);
    ASSERT_FALSE(d.make_text({}, "t"));
    ASSERT_FALSE(d.insert_text(k("t"), 0, "abc"));
    // Past the end.
    EXPECT_TRUE(is_err(d.insert_text(k("t"), 4, "x"),
                       crdt::errc::invalid_argument));
    EXPECT_TRUE(is_err(d.delete_text(k("t"), 4, 1),
                       crdt::errc::invalid_argument));
    // A delete running past the end is clamped, not an error.
    ASSERT_FALSE(d.delete_text(k("t"), 1, 99));
    EXPECT_EQ(get_str(d, k("t")), "a");
    // Not a text node: a plain string scalar, a map, a list.
    ASSERT_FALSE(d.put({}, "s", crdt::value{"scalar"}));
    EXPECT_TRUE(is_err(d.insert_text(k("s"), 0, "x"),
                       crdt::errc::type_mismatch));
    EXPECT_TRUE(is_err(d.delete_text(k("s"), 0, 1),
                       crdt::errc::type_mismatch));
    ASSERT_FALSE(d.make_map({}, "m"));
    EXPECT_TRUE(is_err(d.insert_text(k("m"), 0, "x"),
                       crdt::errc::type_mismatch));
    ASSERT_FALSE(d.make_list({}, "l"));
    EXPECT_TRUE(is_err(d.insert_text(k("l"), 0, "x"),
                       crdt::errc::type_mismatch));
    // Missing path.
    EXPECT_TRUE(
        is_err(d.insert_text(k("nope"), 0, "x"), crdt::errc::not_found));
    // Inserting a list element / map value into a text node is a
    // type error (text holds characters only).
    EXPECT_TRUE(is_err(d.insert(k("t"), 0, crdt::value{1}),
                       crdt::errc::type_mismatch));
    EXPECT_TRUE(is_err(d.put(k("t"), "k", crdt::value{1}),
                       crdt::errc::type_mismatch));
}

TEST(Text, InvalidUtf8IsRejected) {
    crdt::doc d(1);
    ASSERT_FALSE(d.make_text({}, "t"));
    ASSERT_FALSE(d.insert_text(k("t"), 0, "ok"));
    const std::size_t ops = d.op_count();
    // Overlong encoding of '/'.
    EXPECT_TRUE(is_err(d.insert_text(k("t"), 0, std::string("\xC0\xAF", 2)),
                       crdt::errc::invalid_argument));
    // Surrogate U+D800.
    EXPECT_TRUE(is_err(d.insert_text(k("t"), 0, std::string("\xED\xA0\x80", 3)),
                       crdt::errc::invalid_argument));
    // Truncated 3-byte sequence.
    EXPECT_TRUE(is_err(d.insert_text(k("t"), 0, std::string("\xE1\xBB", 2)),
                       crdt::errc::invalid_argument));
    // Stray continuation byte.
    EXPECT_TRUE(is_err(d.insert_text(k("t"), 0, std::string("\x80", 1)),
                       crdt::errc::invalid_argument));
    // Above U+10FFFF (U+110000).
    EXPECT_TRUE(is_err(d.insert_text(k("t"), 0,
                                     std::string("\xF4\x90\x80\x80", 4)),
                       crdt::errc::invalid_argument));
    // Invalid bytes mixed into a valid run: the whole insert fails.
    EXPECT_TRUE(is_err(d.insert_text(k("t"), 0, std::string("ab\xFF""cd", 5)),
                       crdt::errc::invalid_argument));
    EXPECT_EQ(d.op_count(), ops);  // nothing applied
    EXPECT_EQ(get_str(d, k("t")), "ok");
}

TEST(Text, MultiByteIndicesAreCodePoints) {
    crdt::doc d(1);
    ASSERT_FALSE(d.make_text({}, "t"));
    // "a" + U+1F600 (4 bytes) + "b": 3 code points, 6 bytes.
    ASSERT_FALSE(d.insert_text(k("t"), 0, "a\xF0\x9F\x98\x80" "b"));
    EXPECT_EQ(crdt_test::utf8_count(get_str(d, k("t"))), 3u);
    // Index 1 is between 'a' and the emoji; index 2 is between the
    // emoji and 'b'. Neither can land inside the emoji's bytes.
    ASSERT_FALSE(d.insert_text(k("t"), 1, "X"));
    ASSERT_FALSE(d.insert_text(k("t"), 3, "Y"));
    EXPECT_EQ(get_str(d, k("t")), "aX\xF0\x9F\x98\x80" "Yb");
    // Delete exactly the emoji (1 code point, 4 bytes).
    ASSERT_FALSE(d.delete_text(k("t"), 2, 1));
    EXPECT_EQ(get_str(d, k("t")), "aXYb");
    // Vietnamese diacritics: each accented letter is 1 code point.
    ASSERT_FALSE(d.make_text({}, "vn"));
    ASSERT_FALSE(d.insert_text(k("vn"), 0, "Tiếng Việt"));
    EXPECT_EQ(crdt_test::utf8_count(get_str(d, k("vn"))), 10u);
    ASSERT_FALSE(d.insert_text(k("vn"), 6, "!"));
    EXPECT_EQ(get_str(d, k("vn")), "Tiếng !Việt");
    ASSERT_FALSE(d.delete_text(k("vn"), 0, 6));  // "Tiếng " gone
    EXPECT_EQ(get_str(d, k("vn")), "!Việt");
}

TEST(Text, KindTransitions) {
    crdt::doc d(1);
    // Scalar -> text -> scalar on the same key (LWW replace).
    ASSERT_FALSE(d.put({}, "x", crdt::value{"scalar"}));
    ASSERT_FALSE(d.make_text({}, "x"));
    EXPECT_EQ(get_str(d, k("x")), "");
    ASSERT_FALSE(d.insert_text(k("x"), 0, "hi"));
    ASSERT_FALSE(d.put({}, "x", crdt::value{"back"}));
    EXPECT_EQ(get_str(d, k("x")), "back");
    // Text ops on the replaced node now fail: it is a scalar.
    EXPECT_TRUE(is_err(d.insert_text(k("x"), 0, "z"),
                       crdt::errc::type_mismatch));
    // Remove the whole text node, then recreate it.
    ASSERT_FALSE(d.make_text({}, "y"));
    ASSERT_FALSE(d.insert_text(k("y"), 0, "gone"));
    ASSERT_FALSE(d.remove(k("y")));
    EXPECT_TRUE(is_err(d.insert_text(k("y"), 0, "z"),
                       crdt::errc::not_found));
    ASSERT_FALSE(d.make_text({}, "y"));
    EXPECT_EQ(get_str(d, k("y")), "");
    // Text inside a list, and nested in a map.
    ASSERT_FALSE(d.make_list({}, "items"));
    ASSERT_FALSE(d.make_text_at(k("items"), 0));
    const crdt::path item0 = {crdt::path_segment::key_of("items"),
                              crdt::path_segment::index_of(0)};
    ASSERT_FALSE(d.insert_text(item0, 0, "in-list"));
    EXPECT_EQ(get_str(d, item0), "in-list");
    ASSERT_FALSE(d.make_map({}, "doc"));
    ASSERT_FALSE(d.make_text(k("doc"), "body"));
    ASSERT_FALSE(d.insert_text(
        (crdt::path{crdt::path_segment::key_of("doc"),
                    crdt::path_segment::key_of("body")}),
        0, "nested"));
    EXPECT_EQ(dump(d),
              "{\"doc\":{\"body\":\"nested\"},\"items\":[\"in-list\"],"
              "\"x\":\"back\",\"y\":\"\"}");
}

TEST(Text, Patches) {
    crdt::doc d(1);
    ASSERT_FALSE(d.make_text({}, "t"));
    std::vector<crdt::patch> patches = drain(d);
    ASSERT_EQ(patches.size(), 1u);
    EXPECT_EQ(patches[0].kind, crdt::patch_kind::make_text);
    EXPECT_EQ(patches[0].target, k("t"));
    EXPECT_EQ(patches[0].new_value, crdt::value{""});
    // One insert op -> one patch carrying the whole run.
    ASSERT_FALSE(d.insert_text(k("t"), 0, "hello"));
    patches = drain(d);
    ASSERT_EQ(patches.size(), 1u);
    EXPECT_EQ(patches[0].kind, crdt::patch_kind::text_insert);
    EXPECT_EQ(patches[0].target,
              (crdt::path{crdt::path_segment::key_of("t"),
                          crdt::path_segment::index_of(0)}));
    EXPECT_EQ(patches[0].new_value, crdt::value{"hello"});
    // One delete op -> one patch with the code-point length.
    ASSERT_FALSE(d.delete_text(k("t"), 1, 3));
    patches = drain(d);
    ASSERT_EQ(patches.size(), 1u);
    EXPECT_EQ(patches[0].kind, crdt::patch_kind::text_delete);
    EXPECT_EQ(patches[0].target,
              (crdt::path{crdt::path_segment::key_of("t"),
                          crdt::path_segment::index_of(1)}));
    EXPECT_EQ(patches[0].length, 3u);
    EXPECT_EQ(get_str(d, k("t")), "ho");
    // Empty insert/delete produce no patches.
    ASSERT_FALSE(d.insert_text(k("t"), 0, ""));
    ASSERT_FALSE(d.delete_text(k("t"), 0, 0));
    EXPECT_TRUE(drain(d).empty());
}

TEST(Text, ConcurrentInsertInsideDeletedRangeSplitsPatches) {
    // The delete's targets are split by a concurrent insert that
    // landed inside the range: one delete op must produce TWO
    // patches, or the mirror would delete the survivor.
    crdt::doc a(1), b(2);
    ASSERT_FALSE(a.make_text({}, "t"));
    ASSERT_FALSE(a.insert_text(k("t"), 0, "abcde"));
    std::vector<std::uint8_t> bytes = save(a);
    ASSERT_FALSE(b.load(bytes));
    (void)drain(a);
    (void)drain(b);
    // b inserts "X" between 'b' and 'c' (index 2).
    ASSERT_FALSE(b.insert_text(k("t"), 2, "X"));
    EXPECT_EQ(get_str(b, k("t")), "abXcde");
    (void)drain(b);  // b's own insert patch, drained before the delete
    // a deletes [b, c, d] (indices 1..4) without having seen X.
    ASSERT_FALSE(a.delete_text(k("t"), 1, 3));
    EXPECT_EQ(get_str(a, k("t")), "ae");
    // a's own drain is a single run (X was not there yet).
    std::vector<crdt::patch> pa = drain(a);
    ASSERT_EQ(pa.size(), 1u);
    EXPECT_EQ(pa[0].kind, crdt::patch_kind::text_delete);
    EXPECT_EQ(pa[0].length, 3u);
    // b receives the delete: its live targets are b@1, c@3, d@4 —
    // X sits between them, so the delete splits into two patches.
    bytes = save(a);
    ASSERT_FALSE(b.load(bytes));
    std::vector<crdt::patch> pb = drain(b);
    ASSERT_EQ(pb.size(), 2u);
    EXPECT_EQ(pb[0].kind, crdt::patch_kind::text_delete);
    EXPECT_EQ(pb[0].target,
              (crdt::path{crdt::path_segment::key_of("t"),
                          crdt::path_segment::index_of(1)}));
    EXPECT_EQ(pb[0].length, 1u);
    EXPECT_EQ(pb[1].kind, crdt::patch_kind::text_delete);
    EXPECT_EQ(pb[1].target,
              (crdt::path{crdt::path_segment::key_of("t"),
                          crdt::path_segment::index_of(2)}));
    EXPECT_EQ(pb[1].length, 2u);
    EXPECT_EQ(get_str(b, k("t")), "aXe");
    // Full sync converges.
    bytes = save(b);
    ASSERT_FALSE(a.load(bytes));
    EXPECT_EQ(dump(a), dump(b));
    EXPECT_EQ(dump(a), "{\"t\":\"aXe\"}");
}

TEST(Text, OrphanTextInsertIsSilent) {
    // Like Patches.OrphanInsertIsSilent, for text: a builds text
    // and types into it; b replaces the key with a winning scalar.
    // d loads b first, then a's ops: the text insert lands in an
    // orphaned subtree and must produce no patch.
    crdt::doc a(1), b(2), d(9);
    ASSERT_FALSE(a.make_text({}, "t"));
    ASSERT_FALSE(a.insert_text(k("t"), 0, "from-a"));
    ASSERT_FALSE(b.put({}, "t", crdt::value{"scalar"}));
    std::vector<std::uint8_t> b_bytes = save(b);
    std::vector<std::uint8_t> a_bytes = save(a);
    ASSERT_FALSE(d.load(b_bytes));
    EXPECT_EQ(drain(d).size(), 1u);  // b's put
    ASSERT_FALSE(d.load(a_bytes));
    EXPECT_TRUE(drain(d).empty());  // orphaned make_text + insert
    EXPECT_EQ(get_str(d, k("t")), "scalar");
}

TEST(Text, ConcurrentTypingConverges) {
    crdt::doc a(1), b(2);
    ASSERT_FALSE(a.make_text({}, "t"));
    ASSERT_FALSE(a.insert_text(k("t"), 0, "abc"));
    std::vector<std::uint8_t> bytes = save(a);
    ASSERT_FALSE(b.load(bytes));
    // Both type at index 1 concurrently, then a deletes a char.
    ASSERT_FALSE(a.insert_text(k("t"), 1, "X"));
    ASSERT_FALSE(b.insert_text(k("t"), 1, "Y"));
    ASSERT_FALSE(a.delete_text(k("t"), 0, 1));  // delete 'a'
    std::vector<std::uint8_t> a_bytes = save(a);
    std::vector<std::uint8_t> b_bytes = save(b);
    ASSERT_FALSE(a.load(b_bytes));
    ASSERT_FALSE(b.load(a_bytes));
    EXPECT_EQ(dump(a), dump(b));
    EXPECT_EQ(get_str(a, k("t")), "YXbc");
    // And again after a second round trip (idempotent).
    ASSERT_FALSE(a.load(b_bytes));
    ASSERT_FALSE(b.load(a_bytes));
    EXPECT_EQ(dump(a), dump(b));
}

TEST(Text, SaveRoundTrip) {
    crdt::doc a(1);
    ASSERT_FALSE(a.make_text({}, "body"));
    ASSERT_FALSE(a.insert_text(k("body"), 0, "hello world"));
    ASSERT_FALSE(a.insert_text(k("body"), 5, ","));
    ASSERT_FALSE(a.delete_text(k("body"), 0, 2));
    ASSERT_FALSE(a.make_text({}, "vn"));
    ASSERT_FALSE(a.insert_text(k("vn"), 0, "Tiếng 😀"));
    const std::vector<std::uint8_t> bytes = save(a);
    crdt::doc b(2);
    ASSERT_FALSE(b.load(bytes));
    EXPECT_EQ(dump(b), dump(a));
    EXPECT_EQ(b.op_count(), a.op_count());
    EXPECT_EQ(save(b), bytes);  // byte-identical save
    // Loading the same bytes twice changes nothing.
    ASSERT_FALSE(b.load(bytes));
    EXPECT_EQ(b.op_count(), a.op_count());
    EXPECT_EQ(dump(b), dump(a));
}

// v0.4.0 save, no text ops: must load cleanly, and a re-save must
// be byte-identical (saves without text are the same bytes v0.4.0
// would have written). The bytes are the deterministic 17-op doc
// from the crosscheck driver (maps, lists, counters, nesting,
// removals, two actors), sha256
// 8ef6c4743521cf6906c399170b25768f04a5d8424d019e44ce5bf7d683e29ee5.
TEST(Text, V040SaveLoadsCleanly) {
    const char* hex =
    "43524454010011000000010000000000000001000000000000000000000000000000000000000000"
    "000000050000007469746c65040500000068656c6c6f020000000000000001000000000000000000"
    "000000000000000000000000000000010000006e022a000000000000000300000000000000010000"
    "00000000000000000000000000000000000000000000020000007069030000000000000a40040000"
    "00000000000100000000000000000000000000000000000000000000000004000000666c61670101"
    "05000000000000000100000000000000000000000000000000000000000000000005000000697465"
    "6d730606000000000000000100000000000000020500000000000000010000000000000000000000"
    "00000000000000000000000004030000006f6e650700000000000000010000000000000002050000"
    "00000000000100000000000000060000000000000001000000000000000202000000000000000800"
    "00000000000001000000000000000205000000000000000100000000000000000000000000000000"
    "0000000000000004040000007a65726f090000000000000001000000000000000000000000000000"
    "000000000000000000050000007669657773070a0000000000000001000000000000000409000000"
    "000000000100000000000000050000000000000005000000000000000b0000000000000001000000"
    "000000000409000000000000000100000000000000feffffffffffffff03000000000000000c0000"
    "00000000000100000000000000020500000000000000010000000000000008000000000000000100"
    "000000000000050d000000000000000100000000000000000c000000000000000100000000000000"
    "05000000696e6e65720404000000646565700e000000000000000100000000000000010000000000"
    "0000000000000000000000050000007469746c650f00000000000000020000000000000000000000"
    "00000000000000000000000000010000006e022b0000000000000010000000000000000200000000"
    "00000004090000000000000001000000000000000a000000000000000a0000000000000011000000"
    "00000000020000000000000003050000000000000001000000000000000800000000000000010000"
    "0000000000";
    std::vector<std::uint8_t> bytes;
    for (const char* p = hex; *p != '\0'; p += 2) {
        const auto nibble = [](char c) {
            if (c >= '0' && c <= '9') return c - '0';
            return c - 'a' + 10;
        };
        bytes.push_back(static_cast<std::uint8_t>((nibble(p[0]) << 4) |
                                                  nibble(p[1])));
    }
    ASSERT_EQ(bytes.size(), 845u);
    crdt::doc d(1);
    ASSERT_FALSE(d.load(bytes));
    EXPECT_EQ(d.op_count(), 17u);
    EXPECT_EQ(dump(d),
              "{\"flag\":true,\"items\":[{\"inner\":\"deep\"},\"one\",2],"
              "\"n\":43,\"pi\":3.25,\"views\":counter(13)}");
    // The fixture is a version 1 save; re-saving writes version
    // 2, so the round trip is semantic, not byte-identical.
    crdt::doc d2(2);
    ASSERT_FALSE(d2.load(save(d)));
    EXPECT_EQ(d2.op_count(), 17u);
    EXPECT_EQ(dump(d2), dump(d));
}

// Regression: deleting a range deep in a long text was O(N^2).
// The old code re-derived each target's visible index by walking
// its ancestor chain (O(depth), and a text is a chain, so depth ==
// position): 100 deletes of 100 chars from a 10,000-char text
// took 472 ms, the last delete alone 10.5 ms. The fix groups the
// targets in one scan of the visible sequence: 5.5 ms total.
// The 100 ms bound sits 18x above the fixed time and 4.7x below
// the broken time on the reference machine; if it ever flakes on
// a slow runner, re-baseline from those two numbers, do not just
// raise the bound.
TEST(Text, RangeDeleteIsNotQuadratic) {
    crdt::doc d(1);
    ASSERT_FALSE(d.make_text({}, "t"));
    ASSERT_FALSE(d.insert_text(k("t"), 0, std::string(10'000, 'z')));
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 100; ++i) {
        ASSERT_FALSE(d.delete_text(k("t"), 0, 100));
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_EQ(get_str(d, k("t")), "");
#ifdef CRDTCXX_UNDER_SANITIZERS
    // Sanitizer builds run an order of magnitude slower;
    // the scaled bound still sits far below the quadratic
    // time under the same build.
    constexpr auto kBound = std::chrono::milliseconds(2000);
#else
    constexpr auto kBound = std::chrono::milliseconds(100);
#endif
    EXPECT_LT(elapsed, kBound)
        << "range delete regressed to quadratic";
}

// Regression: a forged text_delete op repeating a target id.
// The old code derived each target's index by walking its ancestor
// chain, so the duplicate was processed twice: the second removal
// re-derived the (now tombstoned) element's index and erased the
// visible element sitting there instead — the character AFTER the
// target. Deleting [b, b, d] from "abcdef" must delete exactly b
// and d ("acef"); the old code also deleted c ("aef") and emitted
// a patch deleting index 0. Forged by patching the save bytes:
// the target ids are 16-byte little-endian (lamport, actor)
// pairs, and (4,1) occurs exactly once in the save.
TEST(Text, DuplicateDeleteTargetIsHarmless) {
    crdt::doc d(1);
    ASSERT_FALSE(d.make_text({}, "t"));
    ASSERT_FALSE(d.insert_text(k("t"), 0, "abcdef"));
    ASSERT_FALSE(d.delete_text(k("t"), 1, 3));  // targets b, c, d
    std::vector<std::uint8_t> bytes = save(d);
    const auto id_bytes = [](std::uint64_t lamport) {
        std::vector<std::uint8_t> out(16, 0);
        for (int i = 0; i < 8; ++i)
            out[i] = static_cast<std::uint8_t>(lamport >> (8 * i));
        out[8] = 1;  // actor 1
        return out;
    };
    const std::vector<std::uint8_t> target_b = id_bytes(3);
    const std::vector<std::uint8_t> target_c = id_bytes(4);
    const std::vector<std::uint8_t> target_d = id_bytes(5);
    const auto count_occurrences = [&](const std::vector<std::uint8_t>& pat) {
        std::size_t n = 0;
        for (std::size_t i = 0; i + pat.size() <= bytes.size(); ++i)
            if (std::equal(pat.begin(), pat.end(), bytes.begin() +
                                                      static_cast<std::ptrdiff_t>(i)))
                ++n;
        return n;
    };
    // Self-check the forgery: each target id occurs exactly once,
    // so the overwrite below hits targets[1] and nothing else.
    ASSERT_EQ(count_occurrences(target_b), 1u);
    ASSERT_EQ(count_occurrences(target_c), 1u);
    ASSERT_EQ(count_occurrences(target_d), 1u);
    auto at = std::search(bytes.begin(), bytes.end(), target_c.begin(),
                          target_c.end());
    ASSERT_NE(at, bytes.end());
    std::copy(target_b.begin(), target_b.end(), at);  // targets: b, b, d
    // Re-seal the delete record's hash (FNV-1a 64 over the record
    // bytes before it) so the forgery reaches the apply layer:
    // the duplicate target, not byte corruption, is under test.
    // The delete op's id (8, 1) occurs once, at its record start.
    const std::vector<std::uint8_t> delete_id = id_bytes(8);
    ASSERT_EQ(count_occurrences(delete_id), 1u);
    const auto rec = std::search(bytes.begin(), bytes.end(),
                                 delete_id.begin(), delete_id.end());
    ASSERT_NE(rec, bytes.end());
    std::uint64_t hash = 14695981039346656037ULL;
    for (auto it = rec; it != bytes.end() - 8; ++it) {
        hash ^= *it;
        hash *= 1099511628211ULL;
    }
    for (int i = 0; i < 8; ++i)
        bytes[bytes.size() - 8 + i] =
            static_cast<std::uint8_t>(hash >> (8 * i));
    crdt::doc e(2);
    ASSERT_FALSE(e.load(bytes));
    EXPECT_EQ(get_str(e, k("t")), "acef");
    // The duplicate contributes no patch of its own: after the
    // make_text and insert patches, one run for b and one for d,
    // at the indices the mirror is in when it applies each patch.
    std::vector<crdt::patch> patches = drain(e);
    ASSERT_EQ(patches.size(), 4u);
    EXPECT_EQ(patches[0].kind, crdt::patch_kind::make_text);
    EXPECT_EQ(patches[1].kind, crdt::patch_kind::text_insert);
    EXPECT_EQ(patches[2].kind, crdt::patch_kind::text_delete);
    EXPECT_EQ(patches[2].target,
              (crdt::path{crdt::path_segment::key_of("t"),
                          crdt::path_segment::index_of(1)}));
    EXPECT_EQ(patches[2].length, 1u);
    EXPECT_EQ(patches[3].kind, crdt::patch_kind::text_delete);
    EXPECT_EQ(patches[3].target,
              (crdt::path{crdt::path_segment::key_of("t"),
                          crdt::path_segment::index_of(2)}));
    EXPECT_EQ(patches[3].length, 1u);
}
