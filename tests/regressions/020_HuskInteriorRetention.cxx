// 020_HuskInteriorRetention: a restore after compact brought
// back an empty container on the compacted replica and the
// full contents on a replica that never compacted.
//
// Bug: compact() dropped a husk-marked subtree's contents
// (counter slots, list elements, map entries) and kept only
// the holder's husk mark. A later restore materialized an
// empty node. The ops that built the contents sit below the
// pruned frontier, so no sync ever re-sent them: the
// compacted replica diverged permanently (counter(0) against
// counter(5)), and a snapshot of the compacted doc carried
// the same loss to every doc that loaded it.
//
// Fix: husk-marked subtrees are retained with their contents
// (the root is flagged absent until materialized), and
// snapshots carry the interiors (format version 4), so a
// restore brings back the same state everywhere. A subtree
// becomes droppable when its holder's husk proof is
// overwritten.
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
    EXPECT_FALSE(from.save_incremental(vec(to), bytes));
    EXPECT_FALSE(to.load(bytes));
}

}  // namespace

TEST(HuskInteriorRetention, CounterSurvivesCompactAndRestore) {
    doc a(1), b(2);
    EXPECT_FALSE(a.put_counter({}, "n"));
    EXPECT_FALSE(a.increment({"n"}, 5));
    sync(a, b);
    EXPECT_FALSE(a.remove({"n"}));
    sync(a, b);
    EXPECT_FALSE(b.compact(vec(b)));
    EXPECT_FALSE(a.undo());
    sync(a, b);
    EXPECT_EQ(dump_of(b), "{\"n\":counter(5)}");
    EXPECT_EQ(dump_of(b), dump_of(a));
}

TEST(HuskInteriorRetention, MapContentsSurviveCompactAndRestore) {
    doc a(1), b(2);
    EXPECT_FALSE(a.make_map({}, "m"));
    EXPECT_FALSE(a.put({"m"}, "x", value{std::int64_t{1}}));
    EXPECT_FALSE(a.put({"m"}, "y", value{std::int64_t{2}}));
    sync(a, b);
    EXPECT_FALSE(a.remove({"m"}));
    sync(a, b);
    EXPECT_FALSE(b.compact(vec(b)));
    EXPECT_FALSE(a.undo());
    sync(a, b);
    EXPECT_EQ(dump_of(b), "{\"m\":{\"x\":1,\"y\":2}}");
    EXPECT_EQ(dump_of(b), dump_of(a));
}

TEST(HuskInteriorRetention, ListContentsSurviveCompactAndRestore) {
    doc a(1), b(2);
    EXPECT_FALSE(a.make_list({}, "l"));
    EXPECT_FALSE(a.insert({"l"}, 0, value{std::int64_t{1}}));
    EXPECT_FALSE(a.insert({"l"}, 1, value{std::int64_t{2}}));
    sync(a, b);
    EXPECT_FALSE(a.remove({"l"}));
    sync(a, b);
    EXPECT_FALSE(b.compact(vec(b)));
    EXPECT_FALSE(a.undo());
    sync(a, b);
    EXPECT_EQ(dump_of(b), "{\"l\":[1,2]}");
    EXPECT_EQ(dump_of(b), dump_of(a));
}

TEST(HuskInteriorRetention, SnapshotCarriesHuskInterior) {
    doc a(1), b(2), c(3);
    EXPECT_FALSE(a.put_counter({}, "n"));
    EXPECT_FALSE(a.increment({"n"}, 7));
    sync(a, b);
    EXPECT_FALSE(a.remove({"n"}));
    sync(a, b);
    EXPECT_FALSE(b.compact(vec(b)));
    std::vector<std::uint8_t> snap;
    EXPECT_FALSE(b.snapshot(snap));
    EXPECT_FALSE(c.load_snapshot(snap));
    EXPECT_FALSE(a.undo());
    sync(a, c);
    EXPECT_EQ(dump_of(c), "{\"n\":counter(7)}");
    EXPECT_EQ(dump_of(c), dump_of(a));
}
