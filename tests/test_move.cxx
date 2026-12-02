// List move: local semantics, concurrent-move convergence,
// cycle breaking, delete interaction, undo/redo, transactions,
// patches, snapshots, and pending delivery.
#include <crdtcxx/crdtcxx.hxx>

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

std::string dump_of(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

void sync_pair(crdt::doc& from, crdt::doc& to) {
    std::vector<std::uint8_t> bytes;
    ASSERT_FALSE(from.save(bytes));
    ASSERT_FALSE(to.load(bytes));
}

void sync_both(crdt::doc& a, crdt::doc& b) {
    sync_pair(a, b);
    sync_pair(b, a);
}

// A doc with {"items": ["a", "b", "c", ...]} built by appends.
crdt::doc make_doc(std::uint64_t actor, int n = 3) {
    crdt::doc d(actor);
    EXPECT_FALSE(d.make_list({}, "items"));
    for (int i = 0; i < n; ++i)
        EXPECT_FALSE(d.insert({"items"}, static_cast<std::size_t>(i),
                              crdt::value{std::string(1, static_cast<char>('a' + i))}));
    return d;
}

}  // namespace

TEST(Move, BasicReorder) {
    crdt::doc d = make_doc(1, 4);
    ASSERT_EQ(dump_of(d), "{\"items\":[\"a\",\"b\",\"c\",\"d\"]}");
    ASSERT_FALSE(d.move({"items"}, 0, 2));
    EXPECT_EQ(dump_of(d), "{\"items\":[\"b\",\"c\",\"a\",\"d\"]}");
    ASSERT_FALSE(d.move({"items"}, 3, 0));
    EXPECT_EQ(dump_of(d), "{\"items\":[\"d\",\"b\",\"c\",\"a\"]}");
    ASSERT_FALSE(d.move({"items"}, 1, 3));
    EXPECT_EQ(dump_of(d), "{\"items\":[\"d\",\"c\",\"a\",\"b\"]}");
}

TEST(Move, SameIndexCreatesNoOp) {
    crdt::doc d = make_doc(1);
    const std::size_t before = d.op_count();
    ASSERT_FALSE(d.move({"items"}, 1, 1));
    EXPECT_EQ(d.op_count(), before);
    EXPECT_EQ(dump_of(d), "{\"items\":[\"a\",\"b\",\"c\"]}");
    EXPECT_FALSE(d.can_undo() && d.op_count() != before);
}

TEST(Move, Errors) {
    crdt::doc d = make_doc(1);
    EXPECT_EQ(d.move({"items"}, 3, 0),
              crdt::make_error_code(crdt::errc::invalid_argument));
    EXPECT_EQ(d.move({"items"}, 0, 3),
              crdt::make_error_code(crdt::errc::invalid_argument));
    EXPECT_EQ(d.move({"missing"}, 0, 0),
              crdt::make_error_code(crdt::errc::not_found));
    EXPECT_EQ(d.move({}, 0, 0),
              crdt::make_error_code(crdt::errc::type_mismatch));
    ASSERT_FALSE(d.make_text({}, "t"));
    ASSERT_FALSE(d.insert_text({"t"}, 0, "hi"));
    EXPECT_EQ(d.move({"t"}, 0, 1),
              crdt::make_error_code(crdt::errc::type_mismatch));
    ASSERT_FALSE(d.put({}, "s", crdt::value{1}));
    EXPECT_EQ(d.move({"s"}, 0, 0),
              crdt::make_error_code(crdt::errc::type_mismatch));
}

TEST(Move, SubtreeTravelsWithElement) {
    // Appends chain: b hangs behind a, c behind b. Moving c to
    // the head lifts it out; moving a then carries b with it.
    crdt::doc d = make_doc(1);
    ASSERT_FALSE(d.move({"items"}, 2, 0));
    EXPECT_EQ(dump_of(d), "{\"items\":[\"c\",\"a\",\"b\"]}");
    ASSERT_FALSE(d.move({"items"}, 1, 0));
    EXPECT_EQ(dump_of(d), "{\"items\":[\"a\",\"b\",\"c\"]}");
}

TEST(Move, AfterOwnDescendantBreaksCycle) {
    // Moving a behind its own descendant c closes a claim cycle
    // (a -> c -> b -> a). The smallest-stamp member (b) becomes
    // the root child and the chain hangs off it: [b, c, a].
    crdt::doc d = make_doc(1);
    ASSERT_FALSE(d.move({"items"}, 0, 2));
    EXPECT_EQ(dump_of(d), "{\"items\":[\"b\",\"c\",\"a\"]}");
    // A fresh replica loading the same ops agrees.
    crdt::doc e(2);
    sync_pair(d, e);
    EXPECT_EQ(dump_of(e), dump_of(d));
}

TEST(Move, ConcurrentSameElementLastWriterWins) {
    crdt::doc a = make_doc(1);
    crdt::doc b(2);
    sync_pair(a, b);
    // Both move "a" concurrently: A to the end, B to index 1.
    // Same lamport; B's actor id is higher, so B's move wins.
    ASSERT_FALSE(a.move({"items"}, 0, 2));
    ASSERT_FALSE(b.move({"items"}, 0, 1));
    sync_both(a, b);
    EXPECT_EQ(dump_of(a), "{\"items\":[\"b\",\"a\",\"c\"]}");
    EXPECT_EQ(dump_of(b), dump_of(a));
}

TEST(Move, ConcurrentMovesFormingCycleConverge) {
    crdt::doc a = make_doc(1, 2);
    crdt::doc b(2);
    sync_pair(a, b);
    // A moves a behind b (closing a 2-cycle); B concurrently
    // moves b to the head. The merged claims have no cycle
    // (b at the head, a behind it) and both peers agree.
    ASSERT_FALSE(a.move({"items"}, 0, 1));
    ASSERT_FALSE(b.move({"items"}, 1, 0));
    sync_both(a, b);
    EXPECT_EQ(dump_of(a), "{\"items\":[\"b\",\"a\"]}");
    EXPECT_EQ(dump_of(b), dump_of(a));
}

TEST(Move, MoveVersusDelete) {
    crdt::doc a = make_doc(1);
    crdt::doc b(2);
    sync_pair(a, b);
    ASSERT_FALSE(a.move({"items"}, 0, 2));
    ASSERT_FALSE(b.remove({"items", 0}));
    sync_both(a, b);
    // Delete wins: a is gone, survivors keep their order.
    EXPECT_EQ(dump_of(a), "{\"items\":[\"b\",\"c\"]}");
    EXPECT_EQ(dump_of(b), dump_of(a));
    // B undoes the remove: a returns at its moved position.
    ASSERT_FALSE(b.undo());
    sync_pair(b, a);
    EXPECT_EQ(dump_of(a), "{\"items\":[\"b\",\"c\",\"a\"]}");
}

TEST(Move, UndoRedoRoundTrip) {
    crdt::doc d = make_doc(1);
    ASSERT_FALSE(d.move({"items"}, 0, 2));
    EXPECT_EQ(dump_of(d), "{\"items\":[\"b\",\"c\",\"a\"]}");
    ASSERT_FALSE(d.undo());
    EXPECT_EQ(dump_of(d), "{\"items\":[\"a\",\"b\",\"c\"]}");
    ASSERT_FALSE(d.redo());
    EXPECT_EQ(dump_of(d), "{\"items\":[\"b\",\"c\",\"a\"]}");
    ASSERT_FALSE(d.undo());
    EXPECT_EQ(dump_of(d), "{\"items\":[\"a\",\"b\",\"c\"]}");
}

TEST(Move, UndoSkippedWhenPeerMoveSupersedes) {
    crdt::doc a = make_doc(1);
    crdt::doc b(2);
    sync_pair(a, b);
    ASSERT_FALSE(a.move({"items"}, 0, 2));
    sync_pair(a, b);
    ASSERT_FALSE(b.move({"items"}, 2, 0));
    sync_pair(b, a);
    EXPECT_EQ(dump_of(a), "{\"items\":[\"a\",\"b\",\"c\"]}");
    // A's move no longer holds the claim: undoing it would
    // clobber B's move, so the step is skipped.
    const std::size_t before = a.op_count();
    EXPECT_EQ(a.undo(),
              crdt::make_error_code(crdt::errc::nothing_to_undo));
    EXPECT_EQ(a.op_count(), before);
    EXPECT_EQ(dump_of(a), "{\"items\":[\"a\",\"b\",\"c\"]}");
}

TEST(Move, UndoAfterPeerDeleteStillRecords) {
    crdt::doc a = make_doc(1);
    crdt::doc b(2);
    sync_pair(a, b);
    ASSERT_FALSE(a.move({"items"}, 0, 2));
    sync_pair(a, b);
    ASSERT_FALSE(b.remove({"items", 2}));
    sync_pair(b, a);
    EXPECT_EQ(dump_of(a), "{\"items\":[\"b\",\"c\"]}");
    // The inverse move records even though the element is
    // deleted: the claim returns, the element stays deleted.
    const std::size_t before = a.op_count();
    ASSERT_FALSE(a.undo());
    EXPECT_GT(a.op_count(), before);
    EXPECT_EQ(dump_of(a), "{\"items\":[\"b\",\"c\"]}");
    sync_pair(a, b);
    ASSERT_FALSE(b.undo());  // restore a
    sync_pair(b, a);
    EXPECT_EQ(dump_of(a), "{\"items\":[\"a\",\"b\",\"c\"]}");
}

TEST(Move, InTransaction) {
    crdt::doc d = make_doc(1);
    auto tx = d.begin_transaction();
    ASSERT_FALSE(tx.insert({"items"}, 3, crdt::value{"d"}));
    ASSERT_FALSE(tx.move({"items"}, 0, 3));
    ASSERT_FALSE(tx.commit());
    EXPECT_EQ(dump_of(d), "{\"items\":[\"b\",\"c\",\"d\",\"a\"]}");
    // The group undoes as one step, moves inverted in reverse.
    ASSERT_FALSE(d.undo());
    EXPECT_EQ(dump_of(d), "{\"items\":[\"a\",\"b\",\"c\"]}");
}

TEST(Move, PatchReportsIndices) {
    crdt::doc d = make_doc(1);
    std::vector<crdt::patch> patches;
    ASSERT_FALSE(d.take_patches(patches));
    patches.clear();
    ASSERT_FALSE(d.move({"items"}, 0, 2));
    ASSERT_FALSE(d.take_patches(patches));
    ASSERT_FALSE(patches.empty());
    for (const crdt::patch& p : patches) {
        EXPECT_EQ(p.kind, crdt::patch_kind::move);
        EXPECT_EQ(p.target, crdt::path{"items"});
    }
    // Applying the patches in order reproduces the sequence.
    std::vector<std::string> mirror = {"a", "b", "c"};
    for (const crdt::patch& p : patches) {
        std::string moved = mirror[p.from_index];
        mirror.erase(mirror.begin() +
                     static_cast<std::ptrdiff_t>(p.from_index));
        mirror.insert(mirror.begin() +
                          static_cast<std::ptrdiff_t>(p.to_index),
                      moved);
    }
    EXPECT_EQ(mirror, (std::vector<std::string>{"b", "c", "a"}));
}

TEST(Move, LosingMoveEmitsNoPatch) {
    crdt::doc a = make_doc(1);
    crdt::doc b(2);
    sync_pair(a, b);
    ASSERT_FALSE(a.move({"items"}, 0, 2));
    ASSERT_FALSE(b.move({"items"}, 0, 1));
    sync_pair(b, a);  // B's move (higher actor) wins on A
    std::vector<crdt::patch> patches;
    ASSERT_FALSE(a.take_patches(patches));
    ASSERT_FALSE(b.take_patches(patches));
    patches.clear();
    // A's own (losing) move arriving at B changes nothing there.
    sync_pair(a, b);
    ASSERT_FALSE(b.take_patches(patches));
    for (const crdt::patch& p : patches)
        EXPECT_NE(p.kind, crdt::patch_kind::move);
    EXPECT_EQ(dump_of(b), "{\"items\":[\"b\",\"a\",\"c\"]}");
}

TEST(Move, SnapshotAndCompactPreserveOrder) {
    crdt::doc d = make_doc(1, 4);
    ASSERT_FALSE(d.move({"items"}, 0, 3));
    ASSERT_FALSE(d.move({"items"}, 3, 1));
    const std::string want = dump_of(d);
    std::vector<std::uint8_t> snap;
    ASSERT_FALSE(d.snapshot(snap));
    crdt::doc fresh(2);
    ASSERT_FALSE(fresh.load_snapshot(snap));
    EXPECT_EQ(dump_of(fresh), want);
    // Compact past the moves, then snapshot again.
    crdt::state_vector frontier;
    ASSERT_FALSE(d.state_vector(frontier));
    ASSERT_FALSE(d.compact(frontier));
    EXPECT_EQ(dump_of(d), want);
    ASSERT_FALSE(d.snapshot(snap));
    crdt::doc fresh2(3);
    ASSERT_FALSE(fresh2.load_snapshot(snap));
    EXPECT_EQ(dump_of(fresh2), want);
}

TEST(Move, PeerBehindCompactionConvergesViaSnapshot) {
    crdt::doc a = make_doc(1);
    crdt::doc b(2);
    sync_pair(a, b);
    ASSERT_FALSE(a.move({"items"}, 0, 2));
    ASSERT_FALSE(a.insert({"items"}, 3, crdt::value{"d"}));
    crdt::state_vector frontier;
    ASSERT_FALSE(a.state_vector(frontier));
    ASSERT_FALSE(a.compact(frontier));
    // B is behind the pruned frontier: incremental sync refuses,
    // the snapshot fallback converges, moves included.
    crdt::state_vector bvec;
    ASSERT_FALSE(b.state_vector(bvec));
    std::vector<std::uint8_t> bytes;
    EXPECT_EQ(a.save_incremental(bvec, bytes),
              crdt::make_error_code(crdt::errc::needs_snapshot));
    ASSERT_FALSE(a.snapshot(bytes));
    ASSERT_FALSE(b.load_snapshot(bytes));
    EXPECT_EQ(dump_of(b), dump_of(a));
    // And B's in-flight move still lands after the transfer.
    ASSERT_FALSE(b.move({"items"}, 3, 0));
    sync_pair(b, a);
    EXPECT_EQ(dump_of(a), dump_of(b));
}

TEST(Move, PendsUntilAnchorArrives) {
    crdt::doc a(1);
    ASSERT_FALSE(a.make_list({}, "items"));
    ASSERT_FALSE(a.insert({"items"}, 0, crdt::value{"a"}));
    std::vector<std::uint8_t> first;
    ASSERT_FALSE(a.save(first));
    crdt::state_vector vec;
    ASSERT_FALSE(a.state_vector(vec));
    ASSERT_FALSE(a.insert({"items"}, 1, crdt::value{"b"}));
    ASSERT_FALSE(a.move({"items"}, 0, 1));
    std::vector<std::uint8_t> rest;
    ASSERT_FALSE(a.save_incremental(vec, rest));
    // Deliver the tail first: the insert and the move pend.
    crdt::doc b(2);
    ASSERT_FALSE(b.load(rest));
    EXPECT_GT(b.pending_count(), 0u);
    ASSERT_FALSE(b.load(first));
    EXPECT_EQ(b.pending_count(), 0u);
    EXPECT_EQ(dump_of(b), "{\"items\":[\"b\",\"a\"]}");
}

TEST(Move, CheckedAndSyncDoc) {
    crdt::checked_doc d(1);
    d.make_list({}, "items");
    d.insert({"items"}, 0, crdt::value{"a"});
    d.insert({"items"}, 1, crdt::value{"b"});
    d.move({"items"}, 0, 1);
    EXPECT_EQ(d.dump(), "{\"items\":[\"b\",\"a\"]}");
    EXPECT_THROW(d.move({"items"}, 0, 5), std::system_error);

    crdt::sync_doc s(2);
    ASSERT_FALSE(s.make_list({}, "items"));
    ASSERT_FALSE(s.insert({"items"}, 0, crdt::value{"a"}));
    ASSERT_FALSE(s.insert({"items"}, 1, crdt::value{"b"}));
    ASSERT_FALSE(s.move({"items"}, 1, 0));
    std::string out;
    ASSERT_FALSE(s.dump(out));
    EXPECT_EQ(out, "{\"items\":[\"b\",\"a\"]}");
    auto tx = s.begin_transaction();
    ASSERT_FALSE(tx.move({"items"}, 0, 1));
    ASSERT_FALSE(tx.commit());
    ASSERT_FALSE(s.dump(out));
    EXPECT_EQ(out, "{\"items\":[\"a\",\"b\"]}");
}
