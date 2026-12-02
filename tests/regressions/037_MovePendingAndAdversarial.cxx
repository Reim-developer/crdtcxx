// 037_MovePendingAndAdversarial: a move whose target or
// anchor has not arrived pends and applies when they do; a
// move naming another list's element (or a nonexistent one)
// pends without corrupting the doc; a self-anchored move
// resolves deterministically; a grouped move applies only
// with its whole group.
//
// Bug guarded against: validating a move against the
// global element set instead of the parent list (applying
// it to the wrong list), dropping a move whose anchor is
// still in flight (divergence once the anchor lands), or
// looping forever on a self-anchor cycle.
//
// Fix: move validation mirrors list_remove — target and
// anchor must be elements of the parent list, else
// not_found and the op buffers like any other pending op.
// A self-anchor is a 1-cycle and breaks at its only member
// (the element becomes a root child).
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

namespace {

std::string dump_of(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

std::vector<std::uint8_t> save_of(crdt::doc& d) {
    std::vector<std::uint8_t> out;
    EXPECT_FALSE(d.save(out));
    return out;
}

// Re-seal a single-record stream after patching bytes in the
// record (FNV-1a 64 over the record before its trailing
// hash). The record starts right after the 10-byte header.
void reseal(std::vector<std::uint8_t>& bytes) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (std::size_t i = 10; i < bytes.size() - 8; ++i) {
        hash ^= bytes[i];
        hash *= 1099511628211ULL;
    }
    for (int i = 0; i < 8; ++i)
        bytes[bytes.size() - 8 + i] =
            static_cast<std::uint8_t>(hash >> (8 * i));
}

void put_u64(std::vector<std::uint8_t>& bytes, std::size_t at,
             std::uint64_t v) {
    for (int i = 0; i < 8; ++i)
        bytes[at + i] = static_cast<std::uint8_t>(v >> (8 * i));
}

// A one-op stream carrying just `d`'s last op (a move).
// Record layout: header 10, lamport 10, actor 18, prev
// lamport 26, prev hash 34, kind 42, parent 43, target 59,
// after 75, hash 91 (16 bytes per id).
std::vector<std::uint8_t> last_op_stream(crdt::doc& d,
                                         const crdt::state_vector& base) {
    std::vector<std::uint8_t> out;
    EXPECT_FALSE(d.save_incremental(base, out));
    EXPECT_EQ(out.size(), 99u);
    EXPECT_EQ(out[42], 10);  // list_move wire kind
    return out;
}

}  // namespace

TEST(Regression037, MovePendsUntilAnchorArrives) {
    crdt::doc a(1);
    ASSERT_FALSE(a.make_list({}, "items"));
    ASSERT_FALSE(a.insert({"items"}, 0, crdt::value{"a"}));
    crdt::state_vector base;
    ASSERT_FALSE(a.state_vector(base));
    std::vector<std::uint8_t> first = save_of(a);
    ASSERT_FALSE(a.insert({"items"}, 1, crdt::value{"b"}));
    ASSERT_FALSE(a.move({"items"}, 0, 1));  // a behind b
    std::vector<std::uint8_t> rest;
    ASSERT_FALSE(a.save_incremental(base, rest));

    crdt::doc b(2);
    ASSERT_FALSE(b.load(rest));  // insert b + move, both pending
    EXPECT_GT(b.pending_count(), 0u);
    EXPECT_EQ(dump_of(b), R"({})");
    ASSERT_FALSE(b.load(first));
    EXPECT_EQ(b.pending_count(), 0u);
    EXPECT_EQ(dump_of(b), R"({"items":["b","a"]})");
}

TEST(Regression037, CrossListAndGhostMovesPendSafely) {
    crdt::doc a(1);
    ASSERT_FALSE(a.make_list({}, "one"));
    ASSERT_FALSE(a.make_list({}, "two"));
    ASSERT_FALSE(a.insert({"one"}, 0, crdt::value{"a"}));
    ASSERT_FALSE(a.insert({"two"}, 0, crdt::value{"x"}));
    ASSERT_FALSE(a.insert({"one"}, 1, crdt::value{"b"}));
    crdt::state_vector base;
    ASSERT_FALSE(a.state_vector(base));
    const std::vector<std::uint8_t> base_bytes = save_of(a);
    ASSERT_FALSE(a.move({"one"}, 0, 1));
    std::vector<std::uint8_t> forged = last_op_stream(a, base);

    // Cross-list: retarget the move at list "two"'s element
    // x (insert op 4) while the parent stays list "one".
    // The element is not in the parent list, so the op pends
    // exactly like a remove naming it would.
    std::vector<std::uint8_t> cross = forged;
    put_u64(cross, 59, 4);  // target lamport: x's insert
    reseal(cross);
    crdt::doc b(2);
    ASSERT_FALSE(b.load(base_bytes));
    const std::string before = dump_of(b);
    EXPECT_FALSE(b.load(cross));
    EXPECT_EQ(dump_of(b), before);
    EXPECT_EQ(b.pending_count(), 1u);

    // Ghost: target an element that does not exist anywhere.
    std::vector<std::uint8_t> ghost = forged;
    put_u64(ghost, 59, 999);
    put_u64(ghost, 67, 7);
    reseal(ghost);
    crdt::doc b2(3);
    ASSERT_FALSE(b2.load(base_bytes));
    EXPECT_FALSE(b2.load(ghost));
    EXPECT_EQ(dump_of(b2), before);
    EXPECT_EQ(b2.pending_count(), 1u);

    // The honest move carries the same op id as the forged
    // ones: delivering it to a doc holding a forged variant
    // is an identity conflict (bad_data), and a snapshot
    // transfer repairs the doc — the forged op sits at or
    // below the snapshot frontier and is absorbed.
    EXPECT_EQ(b2.load(save_of(a)),
              crdt::make_error_code(crdt::errc::bad_data));
    EXPECT_EQ(dump_of(b2), before);
    ASSERT_FALSE(a.insert({"one"}, 2, crdt::value{"c"}));
    std::vector<std::uint8_t> snap;
    ASSERT_FALSE(a.snapshot(snap));
    ASSERT_FALSE(b.load_snapshot(snap));
    EXPECT_EQ(dump_of(b), dump_of(a));
    EXPECT_EQ(b.pending_count(), 0u);
    ASSERT_FALSE(b2.load_snapshot(snap));
    EXPECT_EQ(dump_of(b2), dump_of(a));
    EXPECT_EQ(b2.pending_count(), 0u);
}

TEST(Regression037, SelfAnchoredMoveResolvesToHead) {
    crdt::doc a(1);
    ASSERT_FALSE(a.make_list({}, "items"));
    for (const char* s : {"c", "b", "a"})
        ASSERT_FALSE(a.insert({"items"}, 0, crdt::value{s}));
    crdt::state_vector base;
    ASSERT_FALSE(a.state_vector(base));
    ASSERT_FALSE(a.move({"items"}, 2, 0));  // c to head, honestly
    std::vector<std::uint8_t> forged = last_op_stream(a, base);
    // Rewrite the anchor to the target itself (c, insert op 2):
    // a 1-cycle, which breaks at c, making it a root child
    // with the move's stamp — the head either way.
    put_u64(forged, 75, 2);   // anchor lamport: c's insert
    put_u64(forged, 83, 1);   // anchor actor
    reseal(forged);
    // Deliver the forged variant to a fresh replica: same
    // base, forged move.
    crdt::doc c(3);
    crdt::doc base_doc(1);
    ASSERT_FALSE(base_doc.make_list({}, "items"));
    for (const char* s : {"c", "b", "a"})
        ASSERT_FALSE(base_doc.insert({"items"}, 0, crdt::value{s}));
    ASSERT_FALSE(c.load(save_of(base_doc)));
    ASSERT_FALSE(c.load(forged));
    EXPECT_EQ(dump_of(c), R"({"items":["c","a","b"]})");
    EXPECT_EQ(c.pending_count(), 0u);
}

TEST(Regression037, GroupedMoveAppliesAtomically) {
    crdt::doc a(1);
    ASSERT_FALSE(a.make_list({}, "items"));
    ASSERT_FALSE(a.insert({"items"}, 0, crdt::value{"a"}));
    ASSERT_FALSE(a.insert({"items"}, 1, crdt::value{"b"}));
    crdt::state_vector base;
    ASSERT_FALSE(a.state_vector(base));
    auto tx = a.begin_transaction();
    ASSERT_FALSE(tx.insert({"items"}, 2, crdt::value{"c"}));
    ASSERT_FALSE(tx.move({"items"}, 0, 2));  // a behind c (same group)
    ASSERT_FALSE(tx.commit());
    // Deliver only the move member: the group is incomplete,
    // so nothing applies.
    std::vector<std::uint8_t> move_only;
    ASSERT_FALSE(a.save_incremental({{1, {4, 0}}}, move_only));
    crdt::doc b(2);
    crdt::doc base_doc(1);
    ASSERT_FALSE(base_doc.make_list({}, "items"));
    ASSERT_FALSE(base_doc.insert({"items"}, 0, crdt::value{"a"}));
    ASSERT_FALSE(base_doc.insert({"items"}, 1, crdt::value{"b"}));
    ASSERT_FALSE(b.load(save_of(base_doc)));
    ASSERT_FALSE(b.load(move_only));
    EXPECT_EQ(dump_of(b), R"({"items":["a","b"]})");
    EXPECT_GT(b.pending_count(), 0u);
    // The missing member completes the group; both apply.
    std::vector<std::uint8_t> rest;
    ASSERT_FALSE(a.save_incremental(base, rest));
    ASSERT_FALSE(b.load(rest));
    EXPECT_EQ(b.pending_count(), 0u);
    EXPECT_EQ(dump_of(b), dump_of(a));
}
