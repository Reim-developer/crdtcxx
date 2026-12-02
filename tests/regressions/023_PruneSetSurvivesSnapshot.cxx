// 023_PruneSetSurvivesSnapshot: a snapshot did not carry
// the pruned node set, so a loaded doc could misclassify a
// pruned node and buffer ops into it forever.
//
// Bug: compact() records dropped nodes in a pruned set; ops
// acting on them no-op. Snapshots did not carry the set, so
// a loaded doc inferred pruned-ness from the frontier
// alone. That inference cannot tell a pruned node from a
// live scalar element sharing its id (element ids and node
// ids share one space), nor from a node a husk proof still
// names: such ops pended forever on the loaded doc while
// the doc that dropped the node no-oped them, stalling the
// actor's chain and diverging the replicas.
//
// Fix: snapshot format version 5 carries the pruned node
// ids; load_snapshot restores the set, so pruned
// classification after a load matches the doc that took
// the snapshot.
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
    if (from.save_incremental(vec(to), bytes)) {
        EXPECT_FALSE(from.snapshot(bytes));
        EXPECT_FALSE(to.load_snapshot(bytes));
        return;
    }
    EXPECT_FALSE(to.load(bytes));
}

}  // namespace

TEST(PruneSetSurvivesSnapshot, PrunedClassificationSurvivesAbsorb) {
    doc a(1), b(2), c(3);
    EXPECT_FALSE(a.make_map({}, "m"));
    EXPECT_FALSE(a.put({"m"}, "x", value{std::int64_t{1}}));
    sync(a, b);
    sync(a, c);
    std::vector<std::uint8_t> stale;
    EXPECT_FALSE(b.snapshot(stale));
    // c writes into m concurrently; a overwrites m with a
    // scalar, orphaning the map node; b compacts: the
    // orphan is dropped for good.
    EXPECT_FALSE(c.put({"m"}, "y", value{std::int64_t{2}}));
    EXPECT_FALSE(a.put({}, "m", value{std::int64_t{9}}));
    sync(a, b);
    EXPECT_FALSE(b.compact(vec(b)));
    std::vector<std::uint8_t> fresh;
    EXPECT_FALSE(b.snapshot(fresh));
    doc t(4);
    EXPECT_FALSE(t.load_snapshot(fresh));
    EXPECT_EQ(dump_of(t), "{\"m\":9}");
    // The pruned set round-trips byte-identically.
    std::vector<std::uint8_t> round_trip;
    EXPECT_FALSE(t.snapshot(round_trip));
    EXPECT_EQ(round_trip, fresh);
    // A stale snapshot (taken while m was still a live map)
    // must not resurrect the pruned node or lose the
    // absorbed overwrite.
    EXPECT_EQ(t.load_snapshot(stale),
              make_error_code(errc::invalid_argument));
    EXPECT_EQ(dump_of(t), "{\"m\":9}");
    // c's write into the pruned map no-ops on t exactly as
    // on b: recorded, nothing pending, vectors converge.
    sync(c, t);
    EXPECT_EQ(t.pending_count(), 0u);
    EXPECT_EQ(dump_of(t), "{\"m\":9}");
    sync(c, b);
    EXPECT_EQ(b.pending_count(), 0u);
    EXPECT_EQ(vec(t), vec(b));
}
