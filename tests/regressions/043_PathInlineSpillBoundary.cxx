// 043_PathInlineSpillBoundary: a path longer than the inline
// capacity must resolve, compare, and copy exactly like a
// short one, and a segment's precomputed key hash must agree
// with the hash path resolution probes with.
//
// Bug guarded against: the small-buffer path (four segments
// inline, heap beyond) losing or reordering segments at the
// spill boundary — a path that resolves to the wrong node
// only once it grows past four segments — and a stale
// key_hash (a segment whose hash was not recomputed when its
// key was set) making resolution miss an entry that exists.
// Either failure is silent: get/put report not_found for a
// node that is there.
//
// Fix: path spills by moving the inline segments to the heap
// in order, and every segment construction path (string
// constructors, key_of) computes key_hash from the final key.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <functional>
#include <string>

namespace {

std::string dump_of(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

}  // namespace

TEST(Regression043, DeepPathResolvesAcrossSpillBoundary) {
    crdt::doc d(1);
    const char* names[] = {"a", "b", "c", "d", "e", "f", "g"};
    crdt::path cur;
    for (const char* n : names) {
        ASSERT_FALSE(d.make_map(cur, n));
        cur.push_back(crdt::path_segment::key_of(n));
    }
    ASSERT_EQ(cur.size(), 7u);  // past the inline capacity of 4
    ASSERT_FALSE(d.put(cur, "leaf", crdt::value{std::int64_t{7}}));

    crdt::path leaf = cur;
    leaf.push_back(crdt::path_segment::key_of("leaf"));
    crdt::value out;
    ASSERT_FALSE(d.get(leaf, out));
    EXPECT_EQ(out, crdt::value{std::int64_t{7}});

    // The same address written as literals resolves identically.
    crdt::value out2;
    ASSERT_FALSE(d.get({"a", "b", "c", "d", "e", "f", "g", "leaf"}, out2));
    EXPECT_EQ(out2, out);

    // Copy and move across the boundary keep every segment.
    crdt::path copied = leaf;
    EXPECT_EQ(copied, leaf);
    crdt::path moved = std::move(copied);
    EXPECT_EQ(moved, leaf);
    EXPECT_EQ(moved.size(), 8u);
    EXPECT_EQ(moved.back().key, "leaf");

    // pop_back across the boundary, then reuse.
    moved.pop_back();
    moved.pop_back();
    EXPECT_EQ(moved.size(), 6u);
    EXPECT_EQ(moved.back().key, "f");
    moved.push_back(crdt::path_segment::key_of("g"));
    moved.push_back(crdt::path_segment::key_of("leaf"));
    EXPECT_EQ(moved, leaf);
}

TEST(Regression043, SegmentHashMatchesProbeHash) {
    // Every construction path leaves key_hash equal to the hash
    // resolution probes with; a stale hash would make find miss.
    const auto h = [](const std::string& s) {
        return crdt::detail::path_key_hash(s);
    };
    EXPECT_EQ(crdt::path_segment::key_of("alpha").key_hash, h("alpha"));
    EXPECT_EQ(crdt::path_segment{"beta"}.key_hash, h("beta"));
    EXPECT_EQ(crdt::path_segment{std::string("gamma")}.key_hash, h("gamma"));
    EXPECT_EQ(crdt::path_segment{}.key_hash, h(""));

    // rehash() repairs a hand-mutated key.
    crdt::path_segment seg = crdt::path_segment::key_of("old");
    seg.key = "new";
    seg.rehash();
    EXPECT_EQ(seg.key_hash, h("new"));

    // A repaired segment resolves like a fresh one.
    crdt::doc d(1);
    ASSERT_FALSE(d.put({}, "new", crdt::value{std::int64_t{1}}));
    crdt::value out;
    ASSERT_FALSE(d.get(crdt::path{seg}, out));
    EXPECT_EQ(out, crdt::value{std::int64_t{1}});
    EXPECT_EQ(dump_of(d), R"({"new":1})");
}

TEST(Regression043, RangeConstructionAndAssign) {
    crdt::path full{"a", "b", "c", "d", "e"};
    crdt::path parent(full.begin(), full.end() - 1);
    EXPECT_EQ(parent.size(), 4u);
    EXPECT_EQ(parent.back().key, "d");
    crdt::path reversed;
    reversed.assign(full.rbegin(), full.rend());
    EXPECT_EQ(reversed.front().key, "e");
    EXPECT_EQ(reversed.back().key, "a");
    crdt::path empty;
    EXPECT_TRUE(empty.empty());
    EXPECT_EQ(empty, crdt::path{});
}
