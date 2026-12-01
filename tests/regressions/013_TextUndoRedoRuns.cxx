// 013_TextUndoRedoRuns: text undo/redo treated a run as an
// indivisible whole identified by its original character ids,
// which broke three ways.
//
// (a) Undoing a delete re-inserts the run as new characters
// (copies), and undoing the insert then deleted only the
// originals: insert "hello", delete "ell", undo (restores
// "hello"), undo again left "ell" instead of "".
// (b) Redoing an insert re-inserted the full original run: after
// a peer deleted "ell" (visible "ho"), undo then redo gave
// "hello" instead of "ho"; after a peer inserted "X" ("hXo"),
// undo then redo gave "helloX" instead of "hXo".
// (c) A transaction that inserted and deleted the same run
// neither undid nor redid cleanly: [insert "hello", delete
// "ell"] undid to "ell" (copies left behind) and redid to
// "hello" instead of "ho"; with a peer deleting the surviving
// "ho" first, the undo left "ell" instead of "".
//
// Fix commit: 8d032bc (Track text runs by character, not by whole
// run, in undo/redo).
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

namespace {

using namespace crdt;

path text_path() { return {path_segment::key_of("t")}; }

std::string text_of(doc& d) {
    value v;
    EXPECT_FALSE(d.get(text_path(), v));
    return std::get<std::string>(v.data);
}

void sync_to(doc& from, doc& to) {
    std::vector<std::uint8_t> buf;
    ASSERT_FALSE(from.save(buf));
    ASSERT_FALSE(to.load(buf));
}

TEST(TextUndoRedoRuns, UndoDeleteThenUndoInsertRemovesCopies) {
    doc a(1);
    ASSERT_FALSE(a.make_text({}, "t"));
    ASSERT_FALSE(a.insert_text(text_path(), 0, "hello"));
    ASSERT_FALSE(a.delete_text(text_path(), 1, 3));
    ASSERT_EQ(text_of(a), "ho");
    ASSERT_FALSE(a.undo());
    ASSERT_EQ(text_of(a), "hello");
    ASSERT_FALSE(a.undo());
    EXPECT_EQ(text_of(a), "");
    ASSERT_FALSE(a.redo());
    EXPECT_EQ(text_of(a), "hello");
    ASSERT_FALSE(a.redo());
    EXPECT_EQ(text_of(a), "ho");
}

TEST(TextUndoRedoRuns, RedoDoesNotResurrectPeerDelete) {
    doc a(1);
    ASSERT_FALSE(a.make_text({}, "t"));
    ASSERT_FALSE(a.insert_text(text_path(), 0, "hello"));
    doc b(2);
    sync_to(a, b);
    ASSERT_FALSE(b.delete_text(text_path(), 1, 3));
    sync_to(b, a);
    ASSERT_EQ(text_of(a), "ho");
    ASSERT_FALSE(a.undo());
    ASSERT_EQ(text_of(a), "");
    ASSERT_FALSE(a.redo());
    EXPECT_EQ(text_of(a), "ho");
}

TEST(TextUndoRedoRuns, RedoKeepsPeerInsertInPlace) {
    doc a(1);
    ASSERT_FALSE(a.make_text({}, "t"));
    ASSERT_FALSE(a.insert_text(text_path(), 0, "hello"));
    doc b(2);
    sync_to(a, b);
    ASSERT_FALSE(b.delete_text(text_path(), 1, 3));
    ASSERT_FALSE(b.insert_text(text_path(), 1, "X"));
    sync_to(b, a);
    ASSERT_EQ(text_of(a), "hXo");
    ASSERT_FALSE(a.undo());
    ASSERT_EQ(text_of(a), "X");
    ASSERT_FALSE(a.redo());
    EXPECT_EQ(text_of(a), "hXo");
}

TEST(TextUndoRedoRuns, TransactionInsertDeleteRoundTrips) {
    doc a(1);
    ASSERT_FALSE(a.make_text({}, "t"));
    auto tx = a.begin_transaction();
    ASSERT_FALSE(tx.insert_text(text_path(), 0, "hello"));
    ASSERT_FALSE(tx.delete_text(text_path(), 1, 3));
    ASSERT_FALSE(tx.commit());
    ASSERT_EQ(text_of(a), "ho");
    ASSERT_FALSE(a.undo());
    ASSERT_EQ(text_of(a), "");
    ASSERT_FALSE(a.redo());
    EXPECT_EQ(text_of(a), "ho");
    ASSERT_FALSE(a.undo());
    EXPECT_EQ(text_of(a), "");
}

TEST(TextUndoRedoRuns, TransactionUndoAfterPeerDelete) {
    doc a(1);
    ASSERT_FALSE(a.make_text({}, "t"));
    auto tx = a.begin_transaction();
    ASSERT_FALSE(tx.insert_text(text_path(), 0, "hello"));
    ASSERT_FALSE(tx.delete_text(text_path(), 1, 3));
    ASSERT_FALSE(tx.commit());
    doc b(2);
    sync_to(a, b);
    ASSERT_FALSE(b.delete_text(text_path(), 0, 2));
    sync_to(b, a);
    ASSERT_EQ(text_of(a), "");
    ASSERT_FALSE(a.undo());
    ASSERT_EQ(text_of(a), "");
    ASSERT_FALSE(a.redo());
    EXPECT_EQ(text_of(a), "");
}

}  // namespace
