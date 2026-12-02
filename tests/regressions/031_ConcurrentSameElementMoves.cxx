// 031_ConcurrentSameElementMoves: concurrent moves of one
// element must converge to the same winner on every replica,
// whatever order the moves arrive in.
//
// Bug guarded against: a move that simply re-anchors the
// element on arrival (no claim stamp) makes the last-arriving
// move win, so two replicas that receive the same two moves
// in opposite orders keep different orders forever — equal
// state vectors, different visible state.
//
// Fix: each element carries a position claim (stamp, anchor);
// a list_move wins only when its op id exceeds the claim
// stamp (last-writer-wins on the op id, like removed_by), so
// the winner depends on the op set, not the arrival order.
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

// [a, b, c, d], all head-anchored, so the moves below stay
// acyclic and the test isolates the LWW rule.
crdt::doc base_doc(std::uint64_t actor) {
    crdt::doc d(actor);
    EXPECT_FALSE(d.make_list({}, "items"));
    for (const char* s : {"d", "c", "b", "a"})
        EXPECT_FALSE(d.insert({"items"}, 0, crdt::value{s}));
    return d;
}

}  // namespace

TEST(Regression031, ConcurrentMovesConvergeToLwwWinner) {
    crdt::doc a = base_doc(1);
    crdt::doc b(2);
    ASSERT_FALSE(b.load(save_of(a)));
    crdt::state_vector base;
    ASSERT_FALSE(a.state_vector(base));

    // A moves "b" to the head; B moves "b" to the end, at the
    // same lamport. B's actor id is higher, so B's move is
    // the winner everywhere.
    ASSERT_FALSE(a.move({"items"}, 1, 0));
    ASSERT_FALSE(b.move({"items"}, 1, 3));
    std::vector<std::uint8_t> move_a, move_b;
    ASSERT_FALSE(a.save_incremental(base, move_a));
    ASSERT_FALSE(b.save_incremental(base, move_b));

    // Two fresh replicas receive the moves in opposite orders.
    crdt::doc x(3), y(4);
    ASSERT_FALSE(x.load(save_of(a)));  // includes A's move
    ASSERT_FALSE(y.load(save_of(b)));  // includes B's move
    ASSERT_FALSE(x.load(move_b));
    ASSERT_FALSE(y.load(move_a));
    EXPECT_EQ(dump_of(x), R"({"items":["a","c","d","b"]})");
    EXPECT_EQ(dump_of(y), dump_of(x));

    // The originators converge to the same winner too.
    ASSERT_FALSE(a.load(move_b));
    ASSERT_FALSE(b.load(move_a));
    EXPECT_EQ(dump_of(a), dump_of(x));
    EXPECT_EQ(dump_of(b), dump_of(x));

    // A third, later move beats both.
    ASSERT_FALSE(a.move({"items"}, 3, 0));
    ASSERT_FALSE(b.load(save_of(a)));
    EXPECT_EQ(dump_of(b), R"({"items":["b","a","c","d"]})");
}
