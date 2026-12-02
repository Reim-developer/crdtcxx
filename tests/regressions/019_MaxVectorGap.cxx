// 019_MaxVectorGap: incremental sync stranded ops behind a
// per-actor lamport gap, so replicas diverged permanently.
//
// Bug: the state vector reported each actor's highest applied
// lamport, and save_incremental trusted it as coverage. Ops
// arrive out of order — a transaction group held back while a
// later ungrouped op from the same actor applies — so a
// replica could hold lamport 4 while 2 and 3 were still
// missing, yet its vector claimed 4. The sender then never
// re-sent the missing group: pending stayed 0, dumps
// diverged, and only a full save or a snapshot healed it. A
// snapshot taken by a replica with a gap stranded the same
// ops through its frontier.
//
// Fix: ops chain per actor. Each op names its actor's
// previous op (prev_lamport, wire version 2), and an op
// applies only once its predecessor has — out-of-order ops
// wait in pending instead of applying early. The applied set
// per actor is therefore always a chain prefix, the
// per-actor maximum is a sound coverage claim, and
// incremental sync re-sends exactly the ops a peer is missing
// because the peer's vector cannot skip past them.
// Fix commit: beaaf2d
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

// x: a counter, a grouped increment + put, then an ungrouped
// put. z is offered only the last op.
void build_gap(doc& x, doc& z) {
    EXPECT_FALSE(x.put_counter({}, "n"));
    auto tx = x.begin_transaction();
    EXPECT_FALSE(tx.increment({"n"}, 3));
    EXPECT_FALSE(tx.put({}, "a", value{std::int64_t{1}}));
    EXPECT_FALSE(tx.commit());
    EXPECT_FALSE(x.put({}, "b", value{std::int64_t{2}}));

    std::map<std::uint64_t, std::uint64_t> almost = vec(x);
    almost[1] -= 1;  // claim all but the last op
    std::vector<std::uint8_t> tail;
    EXPECT_FALSE(x.save_incremental(almost, tail));
    EXPECT_FALSE(z.load(tail));
}

}  // namespace

TEST(MaxVectorGap, OutOfOrderOpWaitsForPredecessor) {
    doc x(1), z(3);
    build_gap(x, z);
    // The last op's predecessor (the group) has not arrived:
    // the op waits instead of applying past the gap.
    EXPECT_EQ(z.pending_count(), 1u);
    EXPECT_EQ(dump_of(z), "{}");
    EXPECT_EQ(vec(z)[1], 0u);
}

TEST(MaxVectorGap, IncrementalSyncConverges) {
    doc x(1), y(2), z(3);
    build_gap(x, z);
    sync(z, y);
    // y holds only the waiting op; syncing from x delivers the
    // chain and everything applies in order.
    sync(x, y);
    EXPECT_EQ(y.pending_count(), 0u);
    EXPECT_EQ(dump_of(y), dump_of(x));
    EXPECT_EQ(dump_of(y), "{\"a\":1,\"b\":2,\"n\":counter(3)}");
    sync(x, z);
    EXPECT_EQ(z.pending_count(), 0u);
    EXPECT_EQ(dump_of(z), dump_of(x));
}

TEST(MaxVectorGap, SnapshotDoesNotStrandGapOps) {
    doc x(1), y(2), z(3);
    build_gap(x, z);
    // z's snapshot carries only applied state (the waiting op
    // is not in it) and a frontier that does not claim the
    // missing ops.
    std::vector<std::uint8_t> snap;
    EXPECT_FALSE(z.snapshot(snap));
    EXPECT_FALSE(y.load_snapshot(snap));
    sync(x, y);
    EXPECT_EQ(y.pending_count(), 0u);
    EXPECT_EQ(dump_of(y), dump_of(x));
}
