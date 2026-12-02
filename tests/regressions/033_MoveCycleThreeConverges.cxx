// 033_MoveCycleThreeConverges: a 3-element claim cycle
// breaks at its smallest stamp on every replica, and a
// later move that reshapes the cycle re-breaks it
// deterministically.
//
// Bug guarded against: cycle handling that only copes with
// 2-cycles (or breaks by arrival order) diverges on longer
// rings: a -> c -> b -> a has three candidate breaks, and
// replicas that pick differently keep different orders with
// equal state vectors.
//
// Fix: the victim is the cycle's smallest claim stamp,
// computed from the claim set alone (see 032). The whole
// list order is rebuilt from the claims whenever a move
// forms, breaks, or reshapes a cycle, so the reshaped break
// is the same everywhere.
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

TEST(Regression033, ThreeElementCycleBreaksAtSmallestStamp) {
    // [a, b, c] by appends: claims b->a, c->b, a->root.
    crdt::doc a(1);
    ASSERT_FALSE(a.make_list({}, "items"));
    ASSERT_FALSE(a.insert({"items"}, 0, crdt::value{"a"}));
    ASSERT_FALSE(a.insert({"items"}, 1, crdt::value{"b"}));
    ASSERT_FALSE(a.insert({"items"}, 2, crdt::value{"c"}));
    crdt::doc b(2);
    ASSERT_FALSE(b.load(save_of(a)));
    crdt::state_vector base;
    ASSERT_FALSE(a.state_vector(base));

    // Concurrently: A moves a behind c (closing the ring
    // a->c->b->a), B moves c behind a (c->a directly). The
    // merged claims: a->c (A's move), c->a (B's move, same
    // lamport, higher actor — but c's claim is its own
    // element's, so both moves stand), b->a. The ring is
    // a->c->a with b feeding a. Stamps: a and c carry the
    // two move ids (lamport 5, actors 1 and 2); the smaller
    // is a's, so a breaks to the root: order a, then a's
    // children by stamp descending (c's move outranks b's
    // insert), then b: [a, c, b].
    ASSERT_FALSE(a.move({"items"}, 0, 2));
    ASSERT_FALSE(b.move({"items"}, 2, 1));
    std::vector<std::uint8_t> move_a, move_b;
    ASSERT_FALSE(a.save_incremental(base, move_a));
    ASSERT_FALSE(b.save_incremental(base, move_b));
    ASSERT_FALSE(a.load(move_b));
    ASSERT_FALSE(b.load(move_a));
    EXPECT_EQ(dump_of(a), R"({"items":["a","c","b"]})");
    EXPECT_EQ(dump_of(b), dump_of(a));

    // Opposite delivery order, same result.
    crdt::doc x(3);
    ASSERT_FALSE(x.load(save_of(b)));
    EXPECT_EQ(dump_of(x), dump_of(a));

    // A snapshot of the cycled state restores the same order.
    std::vector<std::uint8_t> snap;
    ASSERT_FALSE(a.snapshot(snap));
    crdt::doc fresh(4);
    ASSERT_FALSE(fresh.load_snapshot(snap));
    EXPECT_EQ(dump_of(fresh), dump_of(a));

    // Reshape: move c behind b. The claims become a->c, c->b,
    // b->a — a 3-ring whose smallest stamp is b's insert, so
    // b leads, then c, then a: [b, c, a].
    ASSERT_FALSE(a.move({"items"}, 1, 2));
    EXPECT_EQ(dump_of(a), R"({"items":["b","c","a"]})");
    // Move a behind b: the ring shrinks to a<->b (c still
    // claims b), b's insert stamp still breaks it, and b's
    // children order a (newest stamp) before c: [b, a, c].
    ASSERT_FALSE(a.move({"items"}, 2, 1));
    EXPECT_EQ(dump_of(a), R"({"items":["b","a","c"]})");
    ASSERT_FALSE(b.load(save_of(a)));
    EXPECT_EQ(dump_of(b), dump_of(a));
}
