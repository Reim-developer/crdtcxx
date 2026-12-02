// 024_StaleSnapshotRejected: loading a snapshot behind the
// doc's absorbed frontier silently lost absorbed ops.
//
// Bug: ops absorbed from an earlier snapshot (or compact)
// live only in the materialized state, not in the op log.
// load_snapshot replays log ops above the new snapshot's
// frontier, but a snapshot taken before those absorbed ops
// neither contains them in its state nor leaves them in the
// log to replay: they vanished, the doc's state vector kept
// claiming their coverage, and replicas diverged. A group
// absorbed this way lost its members the same way, so a
// later op chaining from a group member buffered forever.
//
// Fix: load_snapshot rejects a snapshot whose frontier is
// behind the doc's absorbed (pruned) frontier for any actor
// with invalid_argument, changing nothing. A fresh doc has
// no absorbed frontier and accepts any snapshot.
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

TEST(StaleSnapshotRejected, BehindAbsorbedFrontier) {
    doc a(1), b(2);
    EXPECT_FALSE(a.put({}, "x", value{std::int64_t{1}}));
    sync(a, b);
    std::vector<std::uint8_t> stale;
    EXPECT_FALSE(b.snapshot(stale));
    EXPECT_FALSE(a.put({}, "y", value{std::int64_t{2}}));
    sync(a, b);
    std::vector<std::uint8_t> fresh;
    EXPECT_FALSE(b.snapshot(fresh));
    doc t(3);
    EXPECT_FALSE(t.load_snapshot(fresh));
    EXPECT_EQ(dump_of(t), "{\"x\":1,\"y\":2}");
    // The stale snapshot predates y's absorption: loading it
    // would lose y while the vector kept claiming it.
    EXPECT_EQ(t.load_snapshot(stale),
              make_error_code(errc::invalid_argument));
    EXPECT_EQ(dump_of(t), "{\"x\":1,\"y\":2}");
    // A fresh doc accepts the stale snapshot.
    doc u(4);
    EXPECT_FALSE(u.load_snapshot(stale));
    EXPECT_EQ(dump_of(u), "{\"x\":1}");
    // And t still converges with a incrementally.
    EXPECT_FALSE(a.put({}, "z", value{std::int64_t{3}}));
    sync(a, t);
    EXPECT_EQ(dump_of(t), dump_of(a));
    EXPECT_EQ(vec(t), vec(a));
}

TEST(StaleSnapshotRejected, CompactedDocRejectsOlderSnapshot) {
    doc a(1), b(2);
    EXPECT_FALSE(a.put({}, "x", value{std::int64_t{1}}));
    sync(a, b);
    std::vector<std::uint8_t> stale;
    EXPECT_FALSE(b.snapshot(stale));
    EXPECT_FALSE(a.put({}, "y", value{std::int64_t{2}}));
    sync(a, b);
    EXPECT_FALSE(b.compact(vec(b)));
    EXPECT_EQ(b.load_snapshot(stale),
              make_error_code(errc::invalid_argument));
    EXPECT_EQ(dump_of(b), "{\"x\":1,\"y\":2}");
}
