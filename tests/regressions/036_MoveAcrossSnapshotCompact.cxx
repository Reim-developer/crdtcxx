// 036_MoveAcrossSnapshotCompact: moves survive compaction
// and snapshot transfer; a retained move above a snapshot's
// frontier replays on load, and a peer behind the compaction
// converges through the snapshot fallback with moves in
// flight.
//
// Bug guarded against: a snapshot that does not persist
// position claims (or a compaction that drops the elements
// claims anchor to) silently reorders moved elements on
// the receiving replica — the snapshot loads cleanly, the
// state vectors agree, and the visible order differs.
//
// Fix: snapshot v7 persists each element's claim (stamp and
// anchor); compaction keeps element records as husks, so
// anchors stay resolvable; load_snapshot replays retained
// ops above the frontier, moves included.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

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

crdt::doc base_doc(std::uint64_t actor) {
    crdt::doc d(actor);
    EXPECT_FALSE(d.make_list({}, "items"));
    for (const char* s : {"d", "c", "b", "a"})
        EXPECT_FALSE(d.insert({"items"}, 0, crdt::value{s}));
    return d;
}

}  // namespace

TEST(Regression036, MoveCompactSnapshotLoad) {
    crdt::doc d = base_doc(1);
    ASSERT_FALSE(d.move({"items"}, 0, 3));
    ASSERT_FALSE(d.move({"items"}, 0, 2));
    const std::string want = dump_of(d);
    ASSERT_EQ(want, R"({"items":["c","d","b","a"]})");

    // Compact past the moves, snapshot, load fresh.
    crdt::state_vector frontier;
    ASSERT_FALSE(d.state_vector(frontier));
    ASSERT_FALSE(d.compact(frontier));
    EXPECT_EQ(dump_of(d), want);
    std::vector<std::uint8_t> snap;
    ASSERT_FALSE(d.snapshot(snap));
    crdt::doc fresh(2);
    ASSERT_FALSE(fresh.load_snapshot(snap));
    EXPECT_EQ(dump_of(fresh), want);

    // The compacted doc still accepts moves anchored at
    // elements whose insert ops were pruned.
    ASSERT_FALSE(d.move({"items"}, 3, 0));
    EXPECT_EQ(dump_of(d), R"({"items":["a","c","d","b"]})");
    ASSERT_FALSE(fresh.load(save_of(d)));
    EXPECT_EQ(dump_of(fresh), dump_of(d));
}

TEST(Regression036, RetainedMoveReplaysOverSnapshot) {
    crdt::doc a = base_doc(1);
    std::vector<std::uint8_t> snap_before;
    ASSERT_FALSE(a.snapshot(snap_before));
    ASSERT_FALSE(a.move({"items"}, 0, 3));
    // B holds the move; loading the older snapshot replays
    // it on top (it sits above the snapshot's frontier).
    crdt::doc b(2);
    ASSERT_FALSE(b.load(save_of(a)));
    ASSERT_FALSE(b.load_snapshot(snap_before));
    EXPECT_EQ(dump_of(b), R"({"items":["b","c","d","a"]})");
    EXPECT_EQ(b.pending_count(), 0u);
}

TEST(Regression036, PeerBehindCompactionConverges) {
    crdt::doc a = base_doc(1);
    crdt::doc b(2);
    ASSERT_FALSE(b.load(save_of(a)));
    // B makes an in-flight move while A moves and compacts.
    ASSERT_FALSE(b.move({"items"}, 3, 0));
    ASSERT_FALSE(a.move({"items"}, 0, 2));
    ASSERT_FALSE(a.insert({"items"}, 4, crdt::value{"e"}));
    crdt::state_vector frontier;
    ASSERT_FALSE(a.state_vector(frontier));
    ASSERT_FALSE(a.compact(frontier));
    // Incremental sync from A to B is refused (B is behind
    // the pruned frontier); the snapshot fallback converges,
    // and B's in-flight move replays over it.
    crdt::state_vector bvec;
    ASSERT_FALSE(b.state_vector(bvec));
    std::vector<std::uint8_t> bytes;
    EXPECT_EQ(a.save_incremental(bvec, bytes),
              crdt::make_error_code(crdt::errc::needs_snapshot));
    ASSERT_FALSE(a.snapshot(bytes));
    ASSERT_FALSE(b.load_snapshot(bytes));
    ASSERT_FALSE(a.load(save_of(b)));
    EXPECT_EQ(dump_of(a), dump_of(b));
    // Both moves stand: d leads (B's move), e follows it (A
    // inserted e behind d), then b, c, and a behind c.
    EXPECT_EQ(dump_of(a), R"({"items":["d","e","b","c","a"]})");
}
