// 010_SmuggledOpPrunedId: a below-frontier op that would recreate
// a pruned node id must be rejected.
//
// Bug: a below-frontier map_put smuggled in through the
// pruned-frontier "needed by pending" exception could recreate a
// node compact() dropped. create_node replaced the pruned husk,
// but the table still treats the id as pruned, so the recreated
// node was invisible to later ops (a put into it silently did
// nothing) and missing from snapshots — the doc's own snapshot
// stopped loading with bad_data.
//
// Fix commit: 7934eef (validate_op now rejects a map_put or
// list_insert whose container id is pruned).
// The smuggled log bytes live in
// fuzz/corpus/smuggled_map_put_pruned_id.hex and are also covered
// by the corpus replay test.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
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

std::string dump(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

// Two ops: a list_remove whose parent (9,9) does not exist (it
// pends, naming (1,1) as its target), then a map_put with id
// (1,1) — a below-frontier id the pending op smuggles past the
// duplicate filter.
std::vector<std::uint8_t> smuggled_log() {
    std::vector<std::uint8_t> b{'C', 'R', 'D', 'T'};
    u16(b, 1);
    u32(b, 2);
    op_id(b, 5, 1);
    b.push_back(3);  // list_remove
    op_id(b, 9, 9);  // parent: nonexistent
    op_id(b, 1, 1);  // target: the pruned node
    op_id(b, 1, 1);
    b.push_back(0);  // map_put
    op_id(b, 0, 0);  // parent root
    key(b, "m");
    b.push_back(5);  // payload tag: map
    return b;
}

TEST(Regression010, SmuggledOpRecreatingPrunedNodeIsDropped) {
    // Node (1,1) is created, then removed and compacted away.
    crdt::doc d(1);
    ASSERT_FALSE(d.make_map({}, "a"));
    ASSERT_FALSE(d.put({crdt::path_segment::key_of("a")}, "x",
                       crdt::value(1)));
    ASSERT_FALSE(d.remove({crdt::path_segment::key_of("a")}));
    ASSERT_FALSE(d.compact(crdt::state_vector{{1, {3, 0}}}));
    EXPECT_EQ(d.op_count(), 0u);
    EXPECT_EQ(dump(d), "{}");

    // The smuggled map_put would recreate the pruned node. On the
    // unfixed code it applies, the node renders, but a put into it
    // silently no-ops and the doc's own snapshot stops loading.
    // The stream is malformed (the smuggled op forks the chain),
    // so load reports bad_data and the state is untouched.
    EXPECT_EQ(d.load(smuggled_log()),
              crdt::make_error_code(crdt::errc::bad_data));
    EXPECT_EQ(d.op_count(), 0u);
    EXPECT_EQ(dump(d), "{}");
    std::vector<std::uint8_t> snap;
    ASSERT_FALSE(d.snapshot(snap));
    crdt::doc e(2);
    ASSERT_FALSE(e.load_snapshot(snap));
    EXPECT_EQ(dump(e), "{}");
}

}  // namespace
