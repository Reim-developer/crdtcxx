// Malformed input: truncated or corrupt op-log bytes must produce a
// clean error, never a crash, and must leave the doc unchanged.
#include "crdtcxx/crdtcxx.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

namespace {

std::vector<std::uint8_t> save(crdt::doc& d) {
    std::vector<std::uint8_t> out;
    EXPECT_FALSE(d.save(out));
    return out;
}

std::string dump(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

bool is_bad_data(const std::error_code& ec) {
    return ec == crdt::make_error_code(crdt::errc::bad_data);
}

// Op-log header: magic "CRDT" (4) + version u16 LE (2) + count u32 LE (4).
std::vector<std::uint8_t> header_with_count(std::uint32_t count) {
    return {'C', 'R', 'D', 'T', 1, 0,
            static_cast<std::uint8_t>(count & 0xFF),
            static_cast<std::uint8_t>((count >> 8) & 0xFF),
            static_cast<std::uint8_t>((count >> 16) & 0xFF),
            static_cast<std::uint8_t>((count >> 24) & 0xFF)};
}

TEST(Malformed, EveryTruncationIsAnError) {
    crdt::doc d(1);
    EXPECT_FALSE(d.put({}, "a", crdt::value{1}));
    EXPECT_FALSE(d.make_list({}, "l"));
    EXPECT_FALSE(d.insert({crdt::path_segment::key_of("l")}, 0,
                          crdt::value{"x"}));
    const std::vector<std::uint8_t> good = save(d);
    ASSERT_GT(good.size(), 10u);
    for (std::size_t cut = 0; cut < good.size(); ++cut) {
        crdt::doc fresh(9);
        const std::vector<std::uint8_t> prefix(good.begin(),
                                               good.begin() + static_cast<std::ptrdiff_t>(cut));
        const std::error_code ec = fresh.load(prefix);
        EXPECT_TRUE(ec) << "prefix of " << cut << " bytes loaded cleanly";
        EXPECT_EQ(fresh.op_count(), 0u);
        EXPECT_EQ(dump(fresh), "{}");
    }
}

TEST(Malformed, EmptyInputIsAnError) {
    crdt::doc d(1);
    EXPECT_TRUE(d.load(std::vector<std::uint8_t>{}));
    EXPECT_EQ(d.op_count(), 0u);
}

TEST(Malformed, BadMagicVersionAndTrailingBytes) {
    crdt::doc d(1);
    EXPECT_FALSE(d.put({}, "a", crdt::value{1}));
    const std::vector<std::uint8_t> good = save(d);

    std::vector<std::uint8_t> bad_magic = good;
    bad_magic[0] = 'X';
    crdt::doc d1(2);
    EXPECT_TRUE(is_bad_data(d1.load(bad_magic)));
    EXPECT_EQ(d1.op_count(), 0u);

    std::vector<std::uint8_t> bad_version = good;
    bad_version[4] = 2;  // version u16 LE low byte
    crdt::doc d2(3);
    EXPECT_TRUE(is_bad_data(d2.load(bad_version)));
    EXPECT_EQ(d2.op_count(), 0u);

    std::vector<std::uint8_t> trailing = good;
    trailing.push_back(0);
    crdt::doc d3(4);
    EXPECT_TRUE(is_bad_data(d3.load(trailing)));
    EXPECT_EQ(d3.op_count(), 0u);
}

TEST(Malformed, FailedLoadLeavesExistingStateUntouched) {
    crdt::doc d(1);
    EXPECT_FALSE(d.put({}, "a", crdt::value{1}));
    const std::string before = dump(d);
    const std::size_t ops_before = d.op_count();
    const std::vector<std::uint8_t> garbage = {'C', 'R', 'D', 'T', 1, 0, 9, 0, 0, 0};
    EXPECT_TRUE(d.load(garbage));
    EXPECT_EQ(dump(d), before);
    EXPECT_EQ(d.op_count(), ops_before);
}

// Regression: a payload that repeats an op id is corrupt. Op ids are
// unique by construction, and load()'s duplicate/pending bookkeeping
// assumes it; without the check, two different ops sharing an id made
// the same bytes apply a different number of ops on a second load
// (found by libFuzzer: a map_put and a counter_inc sharing id (3,4)).
// The duplicate is built by byte-patching valid saves, no internals.
TEST(Malformed, DuplicateOpIdIsRejected) {
    // One-op doc A: a map_put. Its record is everything after the
    // 10-byte header.
    crdt::doc a(1);
    EXPECT_FALSE(a.put({}, "x", crdt::value{1}));
    const std::vector<std::uint8_t> save_a = save(a);
    ASSERT_GT(save_a.size(), 10u);
    const std::vector<std::uint8_t> record_a(save_a.begin() + 10, save_a.end());

    // Same op twice (identical id, identical content).
    std::vector<std::uint8_t> twice = header_with_count(2);
    twice.insert(twice.end(), record_a.begin(), record_a.end());
    twice.insert(twice.end(), record_a.begin(), record_a.end());
    crdt::doc d1(11);
    EXPECT_TRUE(is_bad_data(d1.load(twice)));
    EXPECT_EQ(d1.op_count(), 0u);
    EXPECT_TRUE(is_bad_data(d1.load(twice)));  // still rejected, still empty
    EXPECT_EQ(d1.op_count(), 0u);

    // Two different ops sharing one id: B's record is a map_put for a
    // different key; patch its first 16 bytes (the op id) to A's id.
    crdt::doc b(2);
    EXPECT_FALSE(b.put({}, "y", crdt::value{2}));
    const std::vector<std::uint8_t> save_b = save(b);
    ASSERT_GT(save_b.size(), 10u);
    std::vector<std::uint8_t> record_b(save_b.begin() + 10, save_b.end());
    for (int i = 0; i < 16; ++i) record_b[static_cast<std::size_t>(i)] = record_a[static_cast<std::size_t>(i)];
    std::vector<std::uint8_t> mixed = header_with_count(2);
    mixed.insert(mixed.end(), record_a.begin(), record_a.end());
    mixed.insert(mixed.end(), record_b.begin(), record_b.end());
    crdt::doc d2(12);
    EXPECT_TRUE(is_bad_data(d2.load(mixed)));
    EXPECT_EQ(d2.op_count(), 0u);
    EXPECT_TRUE(is_bad_data(d2.load(mixed)));
    EXPECT_EQ(d2.op_count(), 0u);
}

}  // namespace
