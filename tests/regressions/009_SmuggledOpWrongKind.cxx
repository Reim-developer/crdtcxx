// 009_SmuggledOpWrongKind: a below-frontier op that would reuse a
// snapshot node's id as another kind must be rejected.
//
// Bug: apply_op's create_node returned the existing node when the
// op id was already a node id, without checking its kind. A
// below-frontier map_put smuggled in through the pruned-frontier
// "needed by pending" exception could then reuse a snapshot's list
// node as a map: the snapshot-loaded doc rendered the key as a
// list while a peer without the snapshot rendered it as a map —
// the two docs diverged on the key's type.
//
// Fix commit: fbcb054 (validate_op now rejects a map_put or
// list_insert whose id names a node of another kind).
// The smuggled log bytes live in
// fuzz/corpus/smuggled_map_put_wrong_kind.hex and are also covered
// by the corpus replay test.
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
    op_id(b, 1, 1);  // target: the snapshot node
    op_id(b, 1, 1);
    b.push_back(0);  // map_put
    op_id(b, 0, 0);  // parent root
    key(b, "m");
    b.push_back(5);  // payload tag: map
    return b;
}

TEST(Regression009, SmuggledOpReusingNodeAsWrongKindIsDropped) {
    // The snapshot holds node (1,1) as a list under "a".
    crdt::doc d(1);
    ASSERT_FALSE(d.make_list({}, "a"));
    std::vector<std::uint8_t> snap;
    ASSERT_FALSE(d.snapshot(snap));
    crdt::doc e(2);
    ASSERT_FALSE(e.load_snapshot(snap));
    EXPECT_EQ(dump(e), "{\"a\":[]}");

    // The smuggled map_put would reuse that list node as a map.
    // On the unfixed code it applies and "m" renders as a list.
    // The smuggled op is dropped and the load reports it.
    EXPECT_EQ(e.load(smuggled_log()),
              crdt::make_error_code(crdt::errc::bad_data));
    EXPECT_EQ(e.op_count(), 0u);
    EXPECT_EQ(dump(e), "{\"a\":[]}");

    // A peer with no snapshot applies the same log legitimately:
    // the map_put creates a fresh map node there.
    crdt::doc f(3);
    ASSERT_FALSE(f.load(smuggled_log()));
    EXPECT_EQ(f.op_count(), 1u);
    EXPECT_EQ(dump(f), "{\"m\":{}}");
}

}  // namespace
