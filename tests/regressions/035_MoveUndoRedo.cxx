// 035_MoveUndoRedo: undoing a move moves the element back
// behind its previous anchor; redo re-applies it. Group
// undo inverts member moves in reverse order, and an undo
// whose move was superseded by a peer's move is skipped.
//
// Bug guarded against: an inverse built from visible
// indices (move back to index N) instead of the captured
// previous anchor lands the element somewhere else whenever
// a peer's concurrent edit shifted the indices — and an
// inverse that ignores supersession clobbers the peer's
// later move.
//
// Fix: the undo member captures the element's claim anchor
// before the move; the inverse is a list_move behind that
// anchor, guarded on the claim stamp still being the
// original move's id.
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

// [a, b, c, d], all head-anchored (acyclic moves).
crdt::doc base_doc(std::uint64_t actor) {
    crdt::doc d(actor);
    EXPECT_FALSE(d.make_list({}, "items"));
    for (const char* s : {"d", "c", "b", "a"})
        EXPECT_FALSE(d.insert({"items"}, 0, crdt::value{s}));
    return d;
}

}  // namespace

TEST(Regression035, UndoRedoAndGroupUndo) {
    crdt::doc d = base_doc(1);
    ASSERT_FALSE(d.move({"items"}, 0, 2));
    EXPECT_EQ(dump_of(d), R"({"items":["b","c","a","d"]})");
    ASSERT_FALSE(d.undo());
    EXPECT_EQ(dump_of(d), R"({"items":["a","b","c","d"]})");
    ASSERT_FALSE(d.redo());
    EXPECT_EQ(dump_of(d), R"({"items":["b","c","a","d"]})");

    // Two moves in one transaction undo as one step, in
    // reverse member order.
    auto tx = d.begin_transaction();
    ASSERT_FALSE(tx.move({"items"}, 3, 0));  // d to head
    ASSERT_FALSE(tx.move({"items"}, 3, 1));  // a behind d
    ASSERT_FALSE(tx.commit());
    EXPECT_EQ(dump_of(d), R"({"items":["d","a","b","c"]})");
    // Undo inverts in reverse order: a back behind c (its
    // anchor before the group), then d back to the head
    // anchor. An inverse move carries a fresh stamp, so d
    // sorts first among the head's children — undo restores
    // anchors, and sibling rank follows the newest stamp.
    ASSERT_FALSE(d.undo());
    EXPECT_EQ(dump_of(d), R"({"items":["d","b","c","a"]})");
    ASSERT_FALSE(d.redo());
    EXPECT_EQ(dump_of(d), R"({"items":["d","a","b","c"]})");
}

TEST(Regression035, UndoAfterConcurrentShiftUsesAnchor) {
    // A moves a behind c. Concurrently B inserts x at the
    // head, shifting every index. A's undo must still put a
    // back at the head (its previous anchor), ahead of x —
    // an index-based inverse would misplace it.
    crdt::doc a = base_doc(1);
    crdt::doc b(2);
    ASSERT_FALSE(b.load(save_of(a)));
    ASSERT_FALSE(a.move({"items"}, 0, 2));
    ASSERT_FALSE(b.insert({"items"}, 0, crdt::value{"x"}));
    ASSERT_FALSE(a.load(save_of(b)));
    EXPECT_EQ(dump_of(a), R"({"items":["x","b","c","a","d"]})");
    ASSERT_FALSE(a.undo());
    // a's claim returns to the head anchor with a fresh
    // stamp, so a sorts ahead of x among root children.
    EXPECT_EQ(dump_of(a), R"({"items":["a","x","b","c","d"]})");
    ASSERT_FALSE(b.load(save_of(a)));
    EXPECT_EQ(dump_of(b), dump_of(a));
}

TEST(Regression035, SupersededMoveUndoIsSkipped) {
    crdt::doc a = base_doc(1);
    crdt::doc b(2);
    ASSERT_FALSE(b.load(save_of(a)));
    ASSERT_FALSE(a.move({"items"}, 0, 3));
    ASSERT_FALSE(b.load(save_of(a)));
    ASSERT_FALSE(b.move({"items"}, 3, 1));
    ASSERT_FALSE(a.load(save_of(b)));
    EXPECT_EQ(dump_of(a), R"({"items":["b","a","c","d"]})");
    // B's move holds a's claim now: A's undo of its own move
    // must not clobber it.
    EXPECT_EQ(a.undo(),
              crdt::make_error_code(crdt::errc::nothing_to_undo));
    EXPECT_EQ(dump_of(a), R"({"items":["b","a","c","d"]})");
}
