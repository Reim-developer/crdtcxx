// 007_SnapshotDuplicateChild: a snapshot whose child links disagree
// with the child's holder link must be rejected.
//
// Bug: decode_snapshot's check_child_links only verified that a
// child id exists and was created after its holder. Two entries
// could point at one child node, so the node rendered under both
// holders (a put through one alias showed under the other) — the
// snapshot form of the map_restore steal. A single entry pointing
// at a child whose holder link names a different entry was equally
// accepted.
//
// Fix commit: e932666 (a child link must now name exactly the
// holder the child's own holder link names: the entry key, or the
// list element id. A losing put's orphan is unaffected: no entry
// points at it, so nothing is checked for it).
// The duplicate-child bytes live in
// fuzz/corpus/snapshot_duplicate_child.hex and are also covered by
// the corpus replay test.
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

// Snapshot header: magic, version 2, frontier {1: 3}, 2 nodes.
std::vector<std::uint8_t> snapshot_head() {
    std::vector<std::uint8_t> b{'C', 'R', 'D', 'S'};
    u16(b, 2);
    u32(b, 1);
    u64(b, 1);
    u64(b, 3);
    u32(b, 2);
    return b;
}

void root_with_entries(std::vector<std::uint8_t>& b, bool two_entries) {
    op_id(b, 0, 0);
    b.push_back(0);  // map
    op_id(b, 0, 0);
    key(b, "");
    op_id(b, 0, 0);
    u32(b, two_entries ? 2 : 1);
    key(b, "a");
    op_id(b, 1, 1);
    b.push_back(0);  // not removed
    b.push_back(1);  // has child
    op_id(b, 1, 1);
    if (!two_entries) return;
    key(b, "c");
    op_id(b, 2, 1);
    b.push_back(0);
    b.push_back(1);
    op_id(b, 1, 1);
}

void child_node(std::vector<std::uint8_t>& b, const char* holder_key) {
    op_id(b, 1, 1);
    b.push_back(0);  // map
    op_id(b, 0, 0);
    key(b, holder_key);
    op_id(b, 0, 0);
    u32(b, 1);
    key(b, "v");
    op_id(b, 3, 1);
    b.push_back(0);
    b.push_back(0);  // scalar
    b.push_back(2);  // int tag
    i64(b, 42);
}

std::string dump(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

TEST(Regression007, SnapshotWithDuplicateChildIsRejected) {
    // Root entries "a" and "c" both point at child (1,1), whose
    // holder link names "a". On the unfixed code this loads and
    // the node renders twice.
    std::vector<std::uint8_t> s = snapshot_head();
    root_with_entries(s, true);
    child_node(s, "a");
    crdt::doc d(1);
    EXPECT_TRUE(d.load_snapshot(s));
    EXPECT_EQ(dump(d), "{}");
}

TEST(Regression007, SnapshotWithMismatchedHolderIsRejected) {
    // One entry ("a") points at child (1,1), but the child's
    // holder link names key "b", which no entry holds. On the
    // unfixed code this loads.
    std::vector<std::uint8_t> s = snapshot_head();
    root_with_entries(s, false);
    child_node(s, "b");
    crdt::doc d(1);
    EXPECT_TRUE(d.load_snapshot(s));
    EXPECT_EQ(dump(d), "{}");
}

}  // namespace
