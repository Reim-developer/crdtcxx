// 002_CounterZeroValueUndoable: undoing a put_counter must succeed
// when the counter's value is back to zero.
//
// Bug: the undo guard for a container-creating op skipped the inverse
// while the created node "has visible content", and a counter counted
// as content whenever it had any slot — even a slot whose total is 0.
// Undoing an increment back to its pre-image leaves exactly such a
// slot, so the next undo (of the put_counter) returned
// nothing_to_undo and the counter stayed, although its value was 0
// and removing it hid nothing.
//
// Fix commit: 796ff24 (a counter counts as content only when its
// value is non-zero: a zero-valued counter is indistinguishable from
// a fresh one).
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>

namespace {

crdt::path k(const char* a) { return {crdt::path_segment::key_of(a)}; }

std::string dump(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

TEST(Regression002, CounterZeroValueUndoable) {
    crdt::doc d(1);
    EXPECT_FALSE(d.put_counter({}, "c"));
    EXPECT_FALSE(d.increment(k("c"), 5));
    EXPECT_FALSE(d.undo());  // the increment: value back to 0
    EXPECT_EQ(dump(d), "{\"c\":counter(0)}");
    EXPECT_FALSE(d.undo());  // the put_counter: must succeed
    EXPECT_EQ(dump(d), "{}");
}

}  // namespace
