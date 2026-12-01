#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <limits>

namespace {

crdt::path k(const char* a) { return {crdt::path_segment::key_of(a)}; }
crdt::path at(const char* a, std::size_t i) {
    return {crdt::path_segment::key_of(a), crdt::path_segment::index_of(i)};
}

std::string dump(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

std::vector<std::uint8_t> save(crdt::doc& d) {
    std::vector<std::uint8_t> out;
    EXPECT_FALSE(d.save(out));
    return out;
}

std::vector<std::uint8_t> snapshot(crdt::doc& d) {
    std::vector<std::uint8_t> out;
    EXPECT_FALSE(d.snapshot(out));
    return out;
}

std::map<std::uint64_t, std::uint64_t> vec(crdt::doc& d) {
    std::map<std::uint64_t, std::uint64_t> out;
    EXPECT_FALSE(d.state_vector(out));
    return out;
}

void sync_all(crdt::doc& a, crdt::doc& b) { EXPECT_FALSE(b.load(save(a))); }
void sync2(crdt::doc& a, crdt::doc& b) {
    sync_all(a, b);
    sync_all(b, a);
}

const std::error_code kNothingToUndo =
    crdt::make_error_code(crdt::errc::nothing_to_undo);
const std::error_code kNothingToRedo =
    crdt::make_error_code(crdt::errc::nothing_to_redo);
const std::error_code kTxOpen =
    crdt::make_error_code(crdt::errc::transaction_open);

std::vector<crdt::patch> patches(crdt::doc& d) {
    std::vector<crdt::patch> out;
    EXPECT_FALSE(d.take_patches(out));
    return out;
}

TEST(Undo, Put) {
    crdt::doc d(1);
    EXPECT_FALSE(d.put({}, "x", crdt::value{std::int64_t{1}}));
    EXPECT_EQ(dump(d), "{\"x\":1}");
    EXPECT_TRUE(d.can_undo());
    EXPECT_FALSE(d.can_redo());
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{}");
    EXPECT_FALSE(d.can_undo());
    EXPECT_TRUE(d.can_redo());
    EXPECT_FALSE(d.redo());
    EXPECT_EQ(dump(d), "{\"x\":1}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{}");
}

TEST(Undo, PutCounterIncrement) {
    crdt::doc d(1);
    EXPECT_FALSE(d.put_counter({}, "c"));
    EXPECT_FALSE(d.increment(k("c"), 5));
    EXPECT_EQ(dump(d), "{\"c\":counter(5)}");
    EXPECT_FALSE(d.undo());  // the increment
    EXPECT_EQ(dump(d), "{\"c\":counter(0)}");
    EXPECT_FALSE(d.redo());
    EXPECT_EQ(dump(d), "{\"c\":counter(5)}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{\"c\":counter(0)}");
    EXPECT_FALSE(d.undo());  // the put_counter
    EXPECT_EQ(dump(d), "{}");
    EXPECT_FALSE(d.redo());
    EXPECT_EQ(dump(d), "{\"c\":counter(0)}");
}

TEST(Undo, Insert) {
    crdt::doc d(1);
    EXPECT_FALSE(d.make_list({}, "l"));
    EXPECT_FALSE(d.insert(k("l"), 0, crdt::value{std::int64_t{7}}));
    EXPECT_EQ(dump(d), "{\"l\":[7]}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{\"l\":[]}");
    EXPECT_FALSE(d.redo());
    EXPECT_EQ(dump(d), "{\"l\":[7]}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{\"l\":[]}");
}

TEST(Undo, RemoveMap) {
    crdt::doc d(1);
    EXPECT_FALSE(d.put({}, "x", crdt::value{std::int64_t{1}}));
    EXPECT_FALSE(d.remove(k("x")));
    EXPECT_EQ(dump(d), "{}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{\"x\":1}");
    EXPECT_FALSE(d.redo());
    EXPECT_EQ(dump(d), "{}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{\"x\":1}");
}

TEST(Undo, RemoveList) {
    crdt::doc d(1);
    EXPECT_FALSE(d.make_list({}, "l"));
    EXPECT_FALSE(d.insert(k("l"), 0, crdt::value{std::int64_t{7}}));
    EXPECT_FALSE(d.remove(at("l", 0)));
    EXPECT_EQ(dump(d), "{\"l\":[]}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{\"l\":[7]}");
    EXPECT_FALSE(d.redo());
    EXPECT_EQ(dump(d), "{\"l\":[]}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{\"l\":[7]}");
}

TEST(Undo, MakeMap) {
    crdt::doc d(1);
    EXPECT_FALSE(d.make_map({}, "m"));
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{}");
    EXPECT_FALSE(d.redo());
    EXPECT_EQ(dump(d), "{\"m\":{}}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{}");
}

TEST(Undo, MakeList) {
    crdt::doc d(1);
    EXPECT_FALSE(d.make_list({}, "l"));
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{}");
    EXPECT_FALSE(d.redo());
    EXPECT_EQ(dump(d), "{\"l\":[]}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{}");
}

TEST(Undo, MakeText) {
    crdt::doc d(1);
    EXPECT_FALSE(d.make_text({}, "t"));
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{}");
    EXPECT_FALSE(d.redo());
    EXPECT_EQ(dump(d), "{\"t\":\"\"}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{}");
}

TEST(Undo, InsertText) {
    crdt::doc d(1);
    EXPECT_FALSE(d.make_text({}, "t"));
    EXPECT_FALSE(d.insert_text(k("t"), 0, "hello"));
    EXPECT_EQ(dump(d), "{\"t\":\"hello\"}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{\"t\":\"\"}");
    EXPECT_FALSE(d.redo());
    EXPECT_EQ(dump(d), "{\"t\":\"hello\"}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{\"t\":\"\"}");
}

TEST(Undo, DeleteText) {
    crdt::doc d(1);
    EXPECT_FALSE(d.make_text({}, "t"));
    EXPECT_FALSE(d.insert_text(k("t"), 0, "hello"));
    EXPECT_FALSE(d.delete_text(k("t"), 1, 3));
    EXPECT_EQ(dump(d), "{\"t\":\"ho\"}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{\"t\":\"hello\"}");
    EXPECT_FALSE(d.redo());
    EXPECT_EQ(dump(d), "{\"t\":\"ho\"}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{\"t\":\"hello\"}");
}

// A committed transaction group undoes as ONE step, and redoes as one.
TEST(Undo, TransactionGroupIsOneStep) {
    crdt::doc d(1);
    crdt::transaction tx = d.begin_transaction();
    EXPECT_FALSE(tx.put({}, "a", crdt::value{std::int64_t{1}}));
    EXPECT_FALSE(tx.put({}, "b", crdt::value{std::int64_t{2}}));
    EXPECT_FALSE(tx.make_list({}, "l"));
    EXPECT_FALSE(tx.commit());
    EXPECT_EQ(dump(d), "{\"a\":1,\"b\":2,\"l\":[]}");
    EXPECT_TRUE(d.can_undo());
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{}");
    EXPECT_FALSE(d.can_undo());
    EXPECT_TRUE(d.can_redo());
    EXPECT_FALSE(d.redo());
    EXPECT_EQ(dump(d), "{\"a\":1,\"b\":2,\"l\":[]}");
}

// A peer's concurrent put wins the LWW race, so my undo of my own
// put is skipped: the peer's value survives, and both docs converge.
TEST(Undo, GuardPeerPutWins) {
    crdt::doc a(1);
    crdt::doc b(2);
    EXPECT_FALSE(a.put({}, "x", crdt::value{std::int64_t{1}}));
    EXPECT_FALSE(b.put({}, "x", crdt::value{std::int64_t{2}}));
    sync2(a, b);
    EXPECT_EQ(dump(a), "{\"x\":2}");
    EXPECT_EQ(dump(b), "{\"x\":2}");
    EXPECT_EQ(a.undo(), kNothingToUndo);
    EXPECT_EQ(dump(a), "{\"x\":2}");
    sync2(a, b);
    EXPECT_EQ(dump(a), "{\"x\":2}");
    EXPECT_EQ(dump(b), "{\"x\":2}");
}

// A peer's concurrent edit inside a removed list element reappears
// when the remove is undone: the element comes back with its
// original identity.
TEST(Undo, IdentityPeerEditInsideRemovedElement) {
    crdt::doc a(1);
    crdt::doc b(2);
    EXPECT_FALSE(a.make_list({}, "items"));
    EXPECT_FALSE(a.make_map_at(k("items"), 0));
    sync_all(a, b);
    EXPECT_FALSE(a.remove(at("items", 0)));
    EXPECT_FALSE(
        b.put(at("items", 0), "name", crdt::value{std::string{"x"}}));
    EXPECT_FALSE(a.undo());
    EXPECT_EQ(dump(a), "{\"items\":[{}]}");
    sync2(a, b);
    EXPECT_EQ(dump(a), "{\"items\":[{\"name\":\"x\"}]}");
    EXPECT_EQ(dump(b), "{\"items\":[{\"name\":\"x\"}]}");
}

// An increment that saturates cannot be inverted by negating the
// delta: the undo restores the exact pre-image value.
TEST(Undo, CounterClamp) {
    crdt::doc d(1);
    EXPECT_FALSE(d.put_counter({}, "c"));
    EXPECT_FALSE(d.increment(k("c"), 5));
    EXPECT_FALSE(
        d.increment(k("c"), (std::numeric_limits<std::int64_t>::max)()));
    EXPECT_EQ(dump(d), "{\"c\":counter(9223372036854775807)}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{\"c\":counter(5)}");
    EXPECT_FALSE(d.redo());
    EXPECT_EQ(dump(d), "{\"c\":counter(9223372036854775807)}");
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{\"c\":counter(5)}");
}

// Undoing a counter increment a peer has since changed is skipped:
// the peer's value survives.
TEST(Undo, GuardPeerCounterChange) {
    crdt::doc a(1);
    crdt::doc b(2);
    EXPECT_FALSE(a.put_counter({}, "c"));
    EXPECT_FALSE(a.increment(k("c"), 5));
    sync_all(a, b);
    EXPECT_FALSE(b.increment(k("c"), 3));
    sync_all(b, a);
    EXPECT_EQ(dump(a), "{\"c\":counter(8)}");
    EXPECT_EQ(a.undo(), kNothingToUndo);
    EXPECT_EQ(dump(a), "{\"c\":counter(8)}");
}

// Undoing a text insert deletes only my run's characters: a
// concurrent insert inside the run survives.
TEST(Undo, TextInsertConcurrentInsertSurvives) {
    crdt::doc a(1);
    crdt::doc b(2);
    EXPECT_FALSE(a.make_text({}, "t"));
    EXPECT_FALSE(a.insert_text(k("t"), 0, "hello"));
    sync_all(a, b);
    EXPECT_FALSE(b.insert_text(k("t"), 2, "XY"));
    EXPECT_FALSE(a.undo());
    EXPECT_EQ(dump(a), "{\"t\":\"\"}");
    sync2(a, b);
    EXPECT_EQ(dump(a), "{\"t\":\"XY\"}");
    EXPECT_EQ(dump(b), "{\"t\":\"XY\"}");
}

// Undoing a make_map is skipped while the container holds visible
// content (here, a peer's put that has already arrived).
TEST(Undo, GuardMakeMapWithChildren) {
    crdt::doc a(1);
    crdt::doc b(2);
    EXPECT_FALSE(a.make_map({}, "m"));
    sync_all(a, b);
    EXPECT_FALSE(b.put(k("m"), "k", crdt::value{std::int64_t{1}}));
    sync_all(b, a);
    EXPECT_EQ(dump(a), "{\"m\":{\"k\":1}}");
    EXPECT_EQ(a.undo(), kNothingToUndo);
    EXPECT_EQ(dump(a), "{\"m\":{\"k\":1}}");
    sync2(a, b);
    EXPECT_EQ(dump(a), "{\"m\":{\"k\":1}}");
    EXPECT_EQ(dump(b), "{\"m\":{\"k\":1}}");
}

TEST(Undo, EmptyStacks) {
    crdt::doc d(1);
    EXPECT_FALSE(d.can_undo());
    EXPECT_FALSE(d.can_redo());
    EXPECT_EQ(d.undo(), kNothingToUndo);
    EXPECT_EQ(d.redo(), kNothingToRedo);
    EXPECT_FALSE(d.put({}, "x", crdt::value{std::int64_t{1}}));
    EXPECT_TRUE(d.can_undo());
    EXPECT_FALSE(d.can_redo());
    EXPECT_FALSE(d.undo());
    EXPECT_FALSE(d.can_undo());
    EXPECT_TRUE(d.can_redo());
    EXPECT_EQ(d.undo(), kNothingToUndo);
    EXPECT_FALSE(d.redo());
    EXPECT_TRUE(d.can_undo());
    EXPECT_FALSE(d.can_redo());
    EXPECT_EQ(d.redo(), kNothingToRedo);
}

TEST(Undo, TransactionOpen) {
    crdt::doc d(1);
    EXPECT_FALSE(d.put({}, "x", crdt::value{std::int64_t{1}}));
    {
        crdt::transaction tx = d.begin_transaction();
        EXPECT_EQ(d.undo(), kTxOpen);
        EXPECT_EQ(d.redo(), kTxOpen);
    }
    EXPECT_FALSE(d.undo());
    EXPECT_EQ(dump(d), "{}");
}

TEST(Undo, SnapshotClearsStacks) {
    crdt::doc d(1);
    EXPECT_FALSE(d.put({}, "x", crdt::value{std::int64_t{1}}));
    EXPECT_FALSE(d.undo());
    EXPECT_TRUE(d.can_redo());
    EXPECT_FALSE(d.load_snapshot(snapshot(d)));
    EXPECT_FALSE(d.can_undo());
    EXPECT_FALSE(d.can_redo());
    EXPECT_EQ(d.undo(), kNothingToUndo);
    EXPECT_EQ(d.redo(), kNothingToRedo);
    EXPECT_EQ(dump(d), "{}");
}

TEST(Undo, CompactClearsStacks) {
    crdt::doc d(1);
    EXPECT_FALSE(d.put({}, "x", crdt::value{std::int64_t{1}}));
    EXPECT_FALSE(d.undo());
    EXPECT_TRUE(d.can_redo());
    EXPECT_FALSE(d.compact(vec(d)));
    EXPECT_FALSE(d.can_undo());
    EXPECT_FALSE(d.can_redo());
    EXPECT_EQ(d.undo(), kNothingToUndo);
    EXPECT_EQ(d.redo(), kNothingToRedo);
    EXPECT_EQ(dump(d), "{}");
}

// A new local mutation clears the redo stack; a remote load does not.
TEST(Undo, RedoClearedByLocalMutationNotRemoteLoad) {
    crdt::doc a(1);
    crdt::doc b(2);
    EXPECT_FALSE(a.put({}, "x", crdt::value{std::int64_t{1}}));
    EXPECT_FALSE(a.undo());
    EXPECT_TRUE(a.can_redo());
    EXPECT_FALSE(b.put({}, "z", crdt::value{std::int64_t{3}}));
    EXPECT_FALSE(a.load(save(b)));
    EXPECT_TRUE(a.can_redo());
    EXPECT_FALSE(a.redo());
    EXPECT_EQ(dump(a), "{\"x\":1,\"z\":3}");
    EXPECT_FALSE(a.put({}, "y", crdt::value{std::int64_t{2}}));
    EXPECT_FALSE(a.undo());
    EXPECT_TRUE(a.can_redo());
    EXPECT_FALSE(a.put({}, "w", crdt::value{std::int64_t{4}}));
    EXPECT_FALSE(a.can_redo());
    EXPECT_EQ(a.redo(), kNothingToRedo);
}

// Undo/redo effects drain through take_patches() like any other op,
// and sync to a peer as ordinary ops.
TEST(Undo, PatchesAndSync) {
    crdt::doc a(1);
    crdt::doc b(2);
    EXPECT_FALSE(a.make_list({}, "l"));
    EXPECT_FALSE(a.insert(k("l"), 0, crdt::value{std::int64_t{7}}));
    EXPECT_FALSE(a.remove(at("l", 0)));
    (void)patches(a);
    EXPECT_FALSE(a.undo());
    std::vector<crdt::patch> ps = patches(a);
    ASSERT_EQ(ps.size(), 1u);
    EXPECT_EQ(ps[0].kind, crdt::patch_kind::insert);
    EXPECT_EQ(ps[0].new_value, crdt::value{std::int64_t{7}});
    sync_all(a, b);
    EXPECT_EQ(dump(b), "{\"l\":[7]}");
    EXPECT_FALSE(a.redo());
    ps = patches(a);
    ASSERT_EQ(ps.size(), 1u);
    EXPECT_EQ(ps[0].kind, crdt::patch_kind::remove);
    sync_all(a, b);
    EXPECT_EQ(dump(b), "{\"l\":[]}");
}

// A doc that never undoes anything produces the same save as before:
// undo is append-only, and no undo means no new op kinds.
TEST(Undo, UndoFreeSaveUnchanged) {
    crdt::doc a(1);
    crdt::doc b(1);
    EXPECT_FALSE(a.put({}, "x", crdt::value{std::int64_t{1}}));
    EXPECT_FALSE(a.make_list({}, "l"));
    EXPECT_FALSE(a.insert(k("l"), 0, crdt::value{std::int64_t{7}}));
    EXPECT_FALSE(b.put({}, "x", crdt::value{std::int64_t{1}}));
    EXPECT_FALSE(b.make_list({}, "l"));
    EXPECT_FALSE(b.insert(k("l"), 0, crdt::value{std::int64_t{7}}));
    EXPECT_EQ(save(a), save(b));
    EXPECT_FALSE(b.undo());
    EXPECT_NE(save(a), save(b));
    EXPECT_FALSE(b.redo());
    EXPECT_NE(save(a), save(b));  // the undo/redo ops stay in the log
}

}  // namespace
