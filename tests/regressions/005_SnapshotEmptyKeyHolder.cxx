// 005_SnapshotEmptyKeyHolder: a container held by a map under the
// empty key must survive a snapshot round-trip.
//
// Bug: decode_snapshot's check_holder_links read key emptiness as
// "held by element": a map-held node whose key is "" had both by_key
// and by_element false, so its own snapshot failed to load with
// bad_data. A doc with make_map({}, "") could snapshot but never
// load that snapshot back.
//
// Fix commit: 443a070 (the holder's kind now decides which link
// holds the node, so a map-held node's key may be empty).
// The snapshot bytes live in fuzz/corpus/snapshot_empty_key.hex
// and are also covered by the corpus replay test.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

std::string dump(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

TEST(Regression005, EmptyKeyContainerSurvivesSnapshot) {
    crdt::doc d(1);
    ASSERT_FALSE(d.make_map({}, ""));
    ASSERT_FALSE(d.put({crdt::path_segment::key_of("")}, "x",
                       crdt::value(1)));
    EXPECT_EQ(dump(d), "{\"\":{\"x\":1}}");
    std::vector<std::uint8_t> snap;
    ASSERT_FALSE(d.snapshot(snap));

    crdt::doc e(2);
    ASSERT_FALSE(e.load_snapshot(snap));
    EXPECT_EQ(dump(e), "{\"\":{\"x\":1}}");
    EXPECT_EQ(e.op_count(), 0u);

    // A list under the empty key, and a snapshot of the snapshot:
    // the holder link stays a map link after a reload.
    crdt::doc f(1);
    ASSERT_FALSE(f.make_list({}, ""));
    ASSERT_FALSE(f.insert({crdt::path_segment::key_of("")}, 0,
                          crdt::value(7)));
    EXPECT_EQ(dump(f), "{\"\":[7]}");
    std::vector<std::uint8_t> snap2;
    ASSERT_FALSE(f.snapshot(snap2));
    crdt::doc g(2);
    ASSERT_FALSE(g.load_snapshot(snap2));
    EXPECT_EQ(dump(g), "{\"\":[7]}");
    std::vector<std::uint8_t> snap3;
    ASSERT_FALSE(g.snapshot(snap3));
    crdt::doc h(3);
    ASSERT_FALSE(h.load_snapshot(snap3));
    EXPECT_EQ(dump(h), "{\"\":[7]}");
}

}  // namespace
