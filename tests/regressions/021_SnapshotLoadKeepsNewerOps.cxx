// 021_SnapshotLoadKeepsNewerOps: loading a snapshot silently
// dropped the loading doc's ops above the snapshot frontier
// and forked its op chain, so replicas diverged with equal
// state vectors.
//
// Bug: load_snapshot reset the doc to the snapshot state and
// restarted the actor's chain from the snapshot frontier.
// Ops the doc had issued (or applied) above that frontier
// vanished from its log while peers kept them; the next op
// issued here chained from the frontier instead of from the
// dropped tip. The state vector is a per-actor maximum, sound
// only while each actor's applied set is a chain prefix —
// after the fork it claimed coverage the state did not have,
// incremental sync never re-sent the dropped ops, and dumps
// diverged permanently (counter(0) against counter(-3) with
// identical vectors).
//
// Fix: load_snapshot replays the ops the snapshot does not
// cover (log ops above its frontier, plus pending ops) on
// top of the snapshot state, in op-id order, so chains stay
// whole and local work newer than the snapshot survives.
// Fix commit: 2c99964
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace {

using namespace crdt;

std::string dump_of(doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

std::map<std::uint64_t, std::uint64_t> vec(doc& d) {
    std::map<std::uint64_t, std::uint64_t> v;
    EXPECT_FALSE(d.state_vector(v));
    return v;
}

void sync(doc& from, doc& to) {
    std::vector<std::uint8_t> bytes;
    EXPECT_FALSE(from.save_incremental(vec(to), bytes));
    EXPECT_FALSE(to.load(bytes));
}

}  // namespace

TEST(SnapshotLoadKeepsNewerOps, OwnOpsAboveFrontierSurvive) {
    doc a(1), b(2);
    EXPECT_FALSE(a.put({}, "x", value{std::int64_t{1}}));
    sync(a, b);
    std::vector<std::uint8_t> snap;
    EXPECT_FALSE(b.snapshot(snap));
    // a moves on; b never sees this op before the load.
    EXPECT_FALSE(a.put({}, "y", value{std::int64_t{2}}));
    EXPECT_FALSE(a.load_snapshot(snap));
    EXPECT_EQ(dump_of(a), "{\"x\":1,\"y\":2}");
    // The chain is whole: b converges incrementally.
    sync(a, b);
    EXPECT_EQ(dump_of(b), dump_of(a));
    EXPECT_EQ(vec(a), vec(b));
}

TEST(SnapshotLoadKeepsNewerOps, CounterChainDoesNotFork) {
    doc a(1), b(2), c(3);
    EXPECT_FALSE(a.put_counter({}, "n"));
    sync(a, b);
    sync(a, c);
    std::vector<std::uint8_t> snap;
    EXPECT_FALSE(c.snapshot(snap));
    // a increments and syncs to b only; then a loads c's older
    // snapshot. The increment is above the frontier and must
    // survive; a's next op must chain from it, not from the
    // frontier, or b's vector claim forks from its state.
    EXPECT_FALSE(a.increment({"n"}, 5));
    sync(a, b);
    EXPECT_FALSE(a.load_snapshot(snap));
    EXPECT_EQ(dump_of(a), "{\"n\":counter(5)}");
    EXPECT_FALSE(a.increment({"n"}, 1));
    sync(a, b);
    sync(b, a);
    EXPECT_EQ(dump_of(a), "{\"n\":counter(6)}");
    EXPECT_EQ(dump_of(b), dump_of(a));
    EXPECT_EQ(vec(a), vec(b));
}

TEST(SnapshotLoadKeepsNewerOps, PendingOpsSurvive) {
    doc a(1), b(2), c(3);
    EXPECT_FALSE(a.make_map({}, "m"));
    sync(a, c);
    std::vector<std::uint8_t> snap;
    EXPECT_FALSE(c.snapshot(snap));
    // b receives a write into m without m's creation op: it
    // pends. Loading c's snapshot (which carries m) must
    // retry it, not drop it.
    EXPECT_FALSE(a.put({"m"}, "x", value{std::int64_t{1}}));
    std::vector<std::uint8_t> inc;
    // Claim the creation op (a's first, lamport 1) already
    // covered, so only the put is sent.
    EXPECT_FALSE(a.save_incremental({{1, 1}}, inc));
    EXPECT_FALSE(b.load(inc));
    EXPECT_EQ(b.pending_count(), 1u);
    EXPECT_FALSE(b.load_snapshot(snap));
    EXPECT_EQ(b.pending_count(), 0u);
    EXPECT_EQ(dump_of(b), "{\"m\":{\"x\":1}}");
}
