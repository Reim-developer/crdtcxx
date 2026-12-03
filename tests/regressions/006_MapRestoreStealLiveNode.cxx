// 006_MapRestoreStealLiveNode: a map_restore naming a node another
// holder still points at must be rejected.
//
// Bug: validate_op's map_restore case only checked the target
// against the acted node's ancestors (the holder-cycle fix). A
// restore could name a live node held elsewhere — a map entry under
// another key, or a list element — and apply_op re-homed it without
// clearing the old holder's link, so the node rendered under both
// holders: a put through one alias showed under the other, and the
// two holders' subtrees were the same node.
//
// Fix commit: 8615ad3 (validate_op now rejects a restore whose
// target's current holder-side link is not the restore's own
// (parent, key); a removed entry or tombstoned element still counts,
// since it may be restored later).
// The restore bytes live in fuzz/corpus/map_restore_steal_live_node.hex
// and are also covered by the corpus replay test.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <cstdint>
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

std::vector<std::uint8_t> header(std::uint32_t count) {
    std::vector<std::uint8_t> b{'C', 'R', 'D', 'T'};
    u16(b, 1);
    u32(b, count);
    return b;
}

// One map_restore op: id (op_lamport, 1), acted node (parent), key,
// target, payload tag. Wire byte 9 is map_restore.
std::vector<std::uint8_t> restore_log(std::uint64_t op_lamport,
                                      std::uint64_t parent_lamport,
                                      std::uint64_t parent_actor,
                                      std::uint64_t target_lamport,
                                      std::uint64_t target_actor,
                                      const char* k, std::uint8_t tag) {
    std::vector<std::uint8_t> b = header(1);
    op_id(b, op_lamport, 1);
    b.push_back(9);  // map_restore
    op_id(b, parent_lamport, parent_actor);
    key(b, k);
    op_id(b, target_lamport, target_actor);
    b.push_back(tag);
    return b;
}

std::string dump(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

TEST(Regression006, RestoreStealingLiveNodeNeverApplies) {
    // Node B (2,1) lives under a.b; restoring it under root "c"
    // would alias it. On the unfixed code the op applies and the
    // node renders twice.
    crdt::doc d(1);
    ASSERT_FALSE(d.make_map({}, "a"));
    ASSERT_FALSE(
        d.make_map({crdt::path_segment::key_of("a")}, "b"));
    ASSERT_FALSE(d.put({crdt::path_segment::key_of("a"),
                        crdt::path_segment::key_of("b")},
                       "v", crdt::value(42)));
    EXPECT_EQ(d.op_count(), 3u);
    // The stealing restore never applies while the node is
    // held elsewhere. It buffers rather than dropping (see
    // 041: whether a displacing op has applied yet is
    // delivery order, and the verdict must not depend on
    // it); the load succeeds and the state is untouched.
    ASSERT_FALSE(d.load(restore_log(4, 0, 0, 2, 1, "c", 5)));
    EXPECT_EQ(d.pending_count(), 1u);
    EXPECT_EQ(d.op_count(), 3u);
    EXPECT_EQ(dump(d), "{\"a\":{\"b\":{\"v\":42}}}");
    // The doc stays usable, through the one true holder only.
    ASSERT_FALSE(d.put({crdt::path_segment::key_of("a"),
                        crdt::path_segment::key_of("b")},
                       "w", crdt::value(7)));
    EXPECT_EQ(dump(d), "{\"a\":{\"b\":{\"v\":42,\"w\":7}}}");
}

TEST(Regression006, RestoreStealingTombstonedListNodeNeverApplies) {
    // The same steal from a tombstoned list element: the node is
    // invisible now, but restoring the element later would expose
    // the alias. On the unfixed code the restore applies.
    crdt::doc d(1);
    ASSERT_FALSE(d.make_list({}, "l"));
    ASSERT_FALSE(d.make_map_at({crdt::path_segment::key_of("l")}, 0));
    ASSERT_FALSE(d.put({crdt::path_segment::key_of("l"),
                        crdt::path_segment::index_of(0)},
                       "v", crdt::value(1)));
    EXPECT_EQ(dump(d), "{\"l\":[{\"v\":1}]}");
    ASSERT_FALSE(d.remove({crdt::path_segment::key_of("l"),
                           crdt::path_segment::index_of(0)}));
    EXPECT_EQ(dump(d), "{\"l\":[]}");
    // The element's node is (2,1): restore it under root "m".
    // It buffers (see 041) and never applies while the
    // element holds the node.
    ASSERT_FALSE(d.load(restore_log(5, 0, 0, 2, 1, "m", 5)));
    EXPECT_EQ(d.pending_count(), 1u);
    EXPECT_EQ(dump(d), "{\"l\":[]}");
    // Undo the remove: the node comes back under the list only.
    ASSERT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{\"l\":[{\"v\":1}]}");
}

}  // namespace
