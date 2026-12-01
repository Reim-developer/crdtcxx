// 008_SnapshotIdBeyondFrontier: a snapshot whose ids sit above its
// own frontier must be rejected.
//
// Bug: decode_snapshot never checked its ids against its frontier.
// A map entry last_op, a list element removed_by, or a counter slot
// lamport above the frontier contradicts the snapshot's own state
// vector — and freezes that key or element forever, since no later
// op's id can pass it (the clock only advances from the frontier).
// A forged snapshot could plant last_op (2^64-1, 1) on a key and
// every later put to that key would silently lose LWW.
//
// Fix commit: fca85d6 (every op id in the snapshot — node and
// element ids, holder links, entry last_ops, tombstone winners, and
// counter slot lamports — must sit at or below the frontier for its
// actor).
// The last_op bytes live in
// fuzz/corpus/snapshot_last_op_beyond_frontier.hex and are also
// covered by the corpus replay test.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

void u16(std::vector<std::uint8_t>& b, std::uint16_t v) {
    b.push_back(static_cast<std::uint8_t>(v & 0xFF));
    b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
}

void u32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        b.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
}

void u64(std::vector<std::uint8_t>& b, std::uint64_t v) {
    for (int i = 0; i < 8; ++i)
        b.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
}

void i64(std::vector<std::uint8_t>& b, std::int64_t v) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &v, 8);
    u64(b, bits);
}

void op_id(std::vector<std::uint8_t>& b, std::uint64_t lamport,
           std::uint64_t actor) {
    u64(b, lamport);
    u64(b, actor);
}

void key(std::vector<std::uint8_t>& b, const char* s) {
    std::size_t len = 0;
    while (s[len] != '\0') ++len;
    u32(b, static_cast<std::uint32_t>(len));
    for (std::size_t i = 0; i < len; ++i)
        b.push_back(static_cast<std::uint8_t>(s[i]));
}

std::string dump(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

// Snapshot with frontier {1: 1} and a root map whose entry "a" has
// last_op (2^64-1, 1): an id its own frontier does not cover.
std::vector<std::uint8_t> huge_last_op_snapshot() {
    std::vector<std::uint8_t> s{'C', 'R', 'D', 'S'};
    u16(s, 2);
    u32(s, 1);
    u64(s, 1);
    u64(s, 1);
    u32(s, 1);  // root only
    op_id(s, 0, 0);
    s.push_back(0);  // map
    op_id(s, 0, 0);
    key(s, "");
    op_id(s, 0, 0);
    u32(s, 1);
    key(s, "a");
    op_id(s, 0xFFFFFFFFFFFFFFFFULL, 1);
    s.push_back(0);  // not removed
    s.push_back(0);  // scalar
    s.push_back(2);  // int tag
    i64(s, 1);
    return s;
}

// Snapshot with frontier {1: 1} and a counter node (1,1) whose only
// slot is (actor 1, lamport 999, total 5): a slot lamport its own
// frontier does not cover.
std::vector<std::uint8_t> huge_slot_snapshot() {
    std::vector<std::uint8_t> s{'C', 'R', 'D', 'S'};
    u16(s, 2);
    u32(s, 1);
    u64(s, 1);
    u64(s, 1);
    u32(s, 2);  // root + counter
    op_id(s, 0, 0);
    s.push_back(0);  // map
    op_id(s, 0, 0);
    key(s, "");
    op_id(s, 0, 0);
    u32(s, 1);
    key(s, "c");
    op_id(s, 1, 1);
    s.push_back(0);
    s.push_back(1);  // has child
    op_id(s, 1, 1);
    op_id(s, 1, 1);
    s.push_back(2);  // counter (map 0, list 1, counter 2, text 3)
    op_id(s, 0, 0);
    key(s, "c");
    op_id(s, 0, 0);
    u32(s, 1);
    u64(s, 1);   // slot actor
    u64(s, 999); // slot lamport
    i64(s, 5);   // slot total
    return s;
}

TEST(Regression008, SnapshotWithHugeLastOpIsRejected) {
    crdt::doc d(1);
    EXPECT_TRUE(d.load_snapshot(huge_last_op_snapshot()));
    EXPECT_EQ(dump(d), "{}");
}

TEST(Regression008, SnapshotWithHugeCounterSlotIsRejected) {
    crdt::doc d(1);
    EXPECT_TRUE(d.load_snapshot(huge_slot_snapshot()));
    EXPECT_EQ(dump(d), "{}");
}

}  // namespace
