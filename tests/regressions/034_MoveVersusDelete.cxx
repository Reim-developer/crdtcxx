// 034_MoveVersusDelete: delete wins over a concurrent move,
// and a move of a tombstoned element still updates its claim
// (so a later restore shows it at the moved position).
//
// Bug guarded against: a move implementation that skips
// tombstoned elements (or lets the move resurrect them)
// either loses the move (a restore then shows the element
// at its pre-move position on some replicas) or un-deletes
// it, and replicas that applied the ops in different orders
// diverge.
//
// Fix: the claim and the tombstone are independent LWW
// states. A winning move updates the claim regardless of
// the tombstone; visibility follows the tombstone alone.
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

// [a, b, c, d] with every element anchored at the head (built
// by head inserts), so no element is another's descendant and
// moves stay acyclic.
crdt::doc base_doc(std::uint64_t actor) {
    crdt::doc d(actor);
    EXPECT_FALSE(d.make_list({}, "items"));
    for (const char* s : {"d", "c", "b", "a"})
        EXPECT_FALSE(d.insert({"items"}, 0, crdt::value{s}));
    return d;
}

}  // namespace

TEST(Regression034, DeleteWinsAndRestoreShowsMovedPosition) {
    crdt::doc a = base_doc(1);
    ASSERT_EQ(dump_of(a), R"({"items":["a","b","c","d"]})");
    crdt::doc b(2);
    ASSERT_FALSE(b.load(save_of(a)));

    // Concurrent: A moves b to the end, B deletes b.
    ASSERT_FALSE(a.move({"items"}, 1, 3));
    ASSERT_FALSE(b.remove({"items", 1}));
    ASSERT_FALSE(a.load(save_of(b)));
    ASSERT_FALSE(b.load(save_of(a)));
    EXPECT_EQ(dump_of(a), R"({"items":["a","c","d"]})");
    EXPECT_EQ(dump_of(b), dump_of(a));

    // B restores b (undo of the remove): it returns at the
    // position A's move gave it, not its original slot.
    ASSERT_FALSE(b.undo());
    ASSERT_FALSE(a.load(save_of(b)));
    EXPECT_EQ(dump_of(a), R"({"items":["a","c","d","b"]})");
    EXPECT_EQ(dump_of(b), dump_of(a));

    // A moves b to the head. B deletes it after seeing the
    // move; C, not yet aware of the delete, moves the
    // (to B, deleted) b to index 2. The move still lands in
    // b's claim on every replica.
    ASSERT_FALSE(a.move({"items"}, 3, 0));
    crdt::doc c(3);
    ASSERT_FALSE(c.load(save_of(a)));
    ASSERT_FALSE(b.load(save_of(a)));
    ASSERT_FALSE(b.remove({"items", 0}));
    ASSERT_FALSE(c.move({"items"}, 0, 2));
    ASSERT_FALSE(c.load(save_of(b)));
    ASSERT_FALSE(b.load(save_of(c)));
    ASSERT_FALSE(a.load(save_of(c)));
    EXPECT_EQ(dump_of(a), R"({"items":["a","c","d"]})");
    EXPECT_EQ(dump_of(b), dump_of(a));
    EXPECT_EQ(dump_of(c), dump_of(a));
    // Restore: b appears where C's move put it (index 2).
    ASSERT_FALSE(b.undo());
    ASSERT_FALSE(a.load(save_of(b)));
    EXPECT_EQ(dump_of(a), R"({"items":["a","c","b","d"]})");
}
