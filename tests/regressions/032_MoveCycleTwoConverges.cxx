// 032_MoveCycleTwoConverges: two elements moved behind each
// other form a claim cycle; every replica must break it the
// same way.
//
// Bug guarded against: claimed parents can cycle (A behind B,
// B behind A). A traversal that follows claimed parents
// without a break rule loops forever or orders by arrival,
// so replicas diverge (or hang) on the same op set.
//
// Fix: within a cycle, the member with the smallest claim
// stamp has effective parent = root; the rest keep their
// claimed parents. The rule reads only the claim set, so
// every replica computes the same order. (Teeth: breaking at
// the LARGEST stamp instead flips the expected order below.)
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

}  // namespace

TEST(Regression032, TwoElementCycleBreaksAtSmallestStamp) {
    // [a, b]: b's initial claim anchors it behind a.
    crdt::doc a(1);
    ASSERT_FALSE(a.make_list({}, "items"));
    ASSERT_FALSE(a.insert({"items"}, 0, crdt::value{"a"}));
    ASSERT_FALSE(a.insert({"items"}, 1, crdt::value{"b"}));
    crdt::doc b(2);
    ASSERT_FALSE(b.load(save_of(a)));

    // A moves a behind b: claims become a->b, b->a, a 2-cycle.
    // b's stamp (its insert id) is the smaller, so b is the
    // root child and a hangs behind it: [b, a].
    ASSERT_FALSE(a.move({"items"}, 0, 1));
    EXPECT_EQ(dump_of(a), R"({"items":["b","a"]})");
    ASSERT_FALSE(b.load(save_of(a)));
    EXPECT_EQ(dump_of(b), dump_of(a));

    // The cycle survives a snapshot round-trip (claims are
    // persisted, the break is recomputed identically).
    std::vector<std::uint8_t> snap;
    ASSERT_FALSE(a.snapshot(snap));
    crdt::doc fresh(3);
    ASSERT_FALSE(fresh.load_snapshot(snap));
    EXPECT_EQ(dump_of(fresh), dump_of(a));

    // B moves b behind a: the cycle remains, but b's stamp is
    // now the larger, so the break flips to a — a leads.
    ASSERT_FALSE(b.move({"items"}, 0, 1));
    ASSERT_FALSE(a.load(save_of(b)));
    EXPECT_EQ(dump_of(a), R"({"items":["a","b"]})");
    EXPECT_EQ(dump_of(b), dump_of(a));

    // A moves b to the head: b claims the root, the cycle is
    // gone, and a (still claiming b) hangs behind it.
    ASSERT_FALSE(a.move({"items"}, 1, 0));
    ASSERT_FALSE(b.load(save_of(a)));
    EXPECT_EQ(dump_of(a), R"({"items":["b","a"]})");
    EXPECT_EQ(dump_of(b), dump_of(a));

    // B moves a to the head: both claim the root now, and the
    // newer stamp (a's) sorts first.
    ASSERT_FALSE(b.move({"items"}, 1, 0));
    ASSERT_FALSE(a.load(save_of(b)));
    EXPECT_EQ(dump_of(a), R"({"items":["a","b"]})");
    EXPECT_EQ(dump_of(b), dump_of(a));
}
