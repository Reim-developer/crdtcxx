// 022_HuskedNodeOpsApply: an op into a husked node buffered
// forever on the compacted replica, stalling its actor's
// whole chain, while uncompacted replicas applied it at once.
//
// Bug: ops acting on a husked (removed + compacted) node
// pended until a restore materialized the husk. With per-
// actor op chaining, every later op from that actor names
// the buffered op as its predecessor, so one write into a
// husked list froze the actor's entire stream on the
// compacted replica: its state vector stuck, later ops
// (including the entry winner for another key) never
// applied, and dumps diverged from replicas that had
// applied everything to the orphan node.
//
// Fix: a retained husk subtree counts as present for op
// application (find_node_any in validate_op's acted-node
// resolution). Ops apply to its contents exactly as they
// would to the orphan node on a doc that never compacted,
// staying invisible until a restore materializes the husk.
// Fix commit: 374f3aa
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
    if (from.save_incremental(vec(to), bytes)) {
        EXPECT_FALSE(from.snapshot(bytes));
        EXPECT_FALSE(to.load_snapshot(bytes));
        return;
    }
    EXPECT_FALSE(to.load(bytes));
}

}  // namespace

TEST(HuskedNodeOpsApply, ChainDoesNotStallBehindHuskedList) {
    doc a(1), b(2), c(3);
    EXPECT_FALSE(a.make_list({}, "l"));
    sync(a, b);
    sync(a, c);
    // c writes into the list and moves on to another key; a
    // removes the list concurrently. b compacts the removal
    // into a husk before c's writes arrive.
    EXPECT_FALSE(c.insert({"l"}, 0, value{std::int64_t{7}}));
    EXPECT_FALSE(c.put({}, "x", value{std::int64_t{1}}));
    EXPECT_FALSE(a.remove({"l"}));
    sync(a, b);
    EXPECT_FALSE(b.compact(vec(b)));
    sync(c, b);
    EXPECT_EQ(b.pending_count(), 0u);
    EXPECT_EQ(dump_of(b), "{\"x\":1}");
    sync(b, c);
    EXPECT_EQ(vec(b), vec(c));
    // a's undo restores the list; the insert is inside it on
    // every replica.
    EXPECT_FALSE(a.undo());
    sync(a, b);
    sync(a, c);
    sync(c, b);
    EXPECT_EQ(dump_of(b), "{\"l\":[7],\"x\":1}");
    EXPECT_EQ(dump_of(b), dump_of(c));
}

TEST(HuskedNodeOpsApply, IncrementIntoHuskedCounterApplies) {
    doc a(1), b(2), c(3);
    EXPECT_FALSE(a.put_counter({}, "n"));
    EXPECT_FALSE(a.increment({"n"}, 5));
    sync(a, b);
    sync(a, c);
    EXPECT_FALSE(c.increment({"n"}, 2));
    EXPECT_FALSE(a.remove({"n"}));
    sync(a, b);
    EXPECT_FALSE(b.compact(vec(b)));
    sync(c, b);
    EXPECT_EQ(b.pending_count(), 0u);
    sync(b, c);
    EXPECT_EQ(vec(b), vec(c));
    EXPECT_FALSE(a.undo());
    sync(a, b);
    sync(a, c);
    EXPECT_EQ(dump_of(b), "{\"n\":counter(7)}");
    EXPECT_EQ(dump_of(b), dump_of(c));
}
