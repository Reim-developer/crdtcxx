#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

namespace {

crdt::path k(const char* a) { return {crdt::path_segment::key_of(a)}; }
crdt::path k(const char* a, const char* b) {
    return {crdt::path_segment::key_of(a), crdt::path_segment::key_of(b)};
}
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

std::map<std::uint64_t, std::uint64_t> vec(crdt::doc& d) {
    std::map<std::uint64_t, std::uint64_t> out;
    EXPECT_FALSE(d.state_vector(out));
    return out;
}

// Sync b <- a (full log) and expect both to agree afterwards.
void sync_all(crdt::doc& a, crdt::doc& b) {
    EXPECT_FALSE(b.load(save(a)));
}

// Sync both ways.
void sync2(crdt::doc& a, crdt::doc& b) {
    sync_all(a, b);
    sync_all(b, a);
}

}  // namespace

TEST(Sync, RoundTrip) {
    crdt::doc a(1);
    EXPECT_FALSE(a.put({}, "title", crdt::value{"Shopping"}));
    EXPECT_FALSE(a.make_list({}, "items"));
    EXPECT_FALSE(a.insert(k("items"), 0, crdt::value{"milk"}));
    EXPECT_FALSE(a.insert(k("items"), 1, crdt::value{"bread"}));
    EXPECT_FALSE(a.put_counter({}, "likes"));
    EXPECT_FALSE(a.increment(k("likes"), 4));
    EXPECT_TRUE(a.make_map(k("items"), "x"));  // parent is a list: error
    crdt::doc b(2);
    EXPECT_FALSE(b.load(save(a)));
    EXPECT_EQ(dump(b), dump(a));
    EXPECT_EQ(b.op_count(), a.op_count());
    EXPECT_EQ(save(b), save(a));  // same op set -> same bytes
    EXPECT_EQ(vec(b), vec(a));
}

TEST(Sync, Incremental) {
    crdt::doc a(1), b(2);
    EXPECT_FALSE(a.put({}, "x", crdt::value{1}));
    sync_all(a, b);
    EXPECT_FALSE(a.put({}, "y", crdt::value{2}));
    EXPECT_FALSE(a.put({}, "z", crdt::value{3}));
    // B only needs the ops it does not have yet.
    std::vector<std::uint8_t> inc;
    EXPECT_FALSE(a.save_incremental(vec(b), inc));
    EXPECT_FALSE(b.load(inc));
    EXPECT_EQ(dump(b), dump(a));
    // Nothing new: the incremental payload carries zero ops.
    std::vector<std::uint8_t> empty;
    EXPECT_FALSE(a.save_incremental(vec(b), empty));
    const std::size_t before = b.op_count();
    EXPECT_FALSE(b.load(empty));
    EXPECT_EQ(b.op_count(), before);
}

TEST(Sync, DuplicateLoadIsNoop) {
    crdt::doc a(1), b(2);
    EXPECT_FALSE(a.put({}, "x", crdt::value{1}));
    EXPECT_FALSE(a.make_list({}, "l"));
    EXPECT_FALSE(a.insert(k("l"), 0, crdt::value{"s"}));
    const std::vector<std::uint8_t> bytes = save(a);
    EXPECT_FALSE(b.load(bytes));
    const std::size_t ops = b.op_count();
    EXPECT_FALSE(b.load(bytes));
    EXPECT_FALSE(b.load(bytes));
    EXPECT_EQ(b.op_count(), ops);
    EXPECT_EQ(dump(b), dump(a));
}

TEST(Sync, OutOfOrderDeliveryBuffers) {
    crdt::doc a(1), b(2), c(3);
    EXPECT_FALSE(a.make_list({}, "l"));
    EXPECT_FALSE(a.insert(k("l"), 0, crdt::value{"x"}));
    sync_all(a, b);  // b now shares a's list
    EXPECT_FALSE(b.insert(k("l"), 1, crdt::value{"y"}));
    // C receives ONLY b's own op (pretend it already has a's ops).
    std::vector<std::uint8_t> only_b;
    EXPECT_FALSE(b.save_incremental({{1, 2}}, only_b));
    EXPECT_FALSE(c.load(only_b));
    EXPECT_EQ(c.pending_count(), 1u);  // insert waits for the list
    EXPECT_EQ(c.op_count(), 0u);
    // Now a's ops arrive and the buffered insert applies.
    EXPECT_FALSE(c.load(save(a)));
    EXPECT_EQ(c.pending_count(), 0u);
    EXPECT_EQ(dump(c), dump(b));
}

// Regression (v0.3.0 arena): a list_remove whose target element has
// not arrived yet must buffer in pending, not crash. The elements
// table changed from unordered_map (find returns an iterator, checked
// against end()) to flat_map (find returns a pointer, nullptr when
// absent); the first version dereferenced the pointer before the
// null check and segfaulted on this exact shape (also covered by
// fuzz/corpus/shuffled.hex in corpus_replay).
TEST(Sync, RemoveForMissingElementBuffers) {
    crdt::doc a(1), b(2), c(3);
    EXPECT_FALSE(a.make_list({}, "l"));
    sync_all(a, c);  // c has the list node, no elements yet
    EXPECT_FALSE(a.insert(k("l"), 0, crdt::value{"x"}));
    sync_all(a, b);  // b has the list and the element
    EXPECT_FALSE(b.remove(at("l", 0)));
    // c receives ONLY b's remove (actor 2's op): the list node is
    // there, but the element it targets has never arrived.
    std::vector<std::uint8_t> only_remove;
    EXPECT_FALSE(b.save_incremental({{1, 2}, {2, 0}}, only_remove));
    EXPECT_FALSE(c.load(only_remove));
    EXPECT_EQ(c.pending_count(), 1u);  // remove waits for the element
    EXPECT_EQ(c.op_count(), 1u);       // only the make_list applied
    // The insert arrives; the buffered remove applies after it.
    EXPECT_FALSE(c.load(save(a)));
    EXPECT_EQ(c.pending_count(), 0u);
    EXPECT_EQ(dump(c), dump(b));
}

TEST(Sync, ConcurrentMapPutLww) {
    crdt::doc a(1), b(2);
    EXPECT_FALSE(a.put({}, "k", crdt::value{"a"}));
    EXPECT_FALSE(b.put({}, "k", crdt::value{"b"}));
    // Same lamport (1), actor 2 wins the tie.
    sync_all(a, b);
    sync_all(b, a);
    EXPECT_EQ(dump(a), "{\"k\":\"b\"}");
    EXPECT_EQ(dump(b), "{\"k\":\"b\"}");
}

TEST(Sync, ConcurrentPutVsRemove) {
    // Remove wins: same lamport, higher actor.
    {
        crdt::doc a(1), b(2);
        EXPECT_FALSE(a.put({}, "k", crdt::value{1}));
        sync_all(a, b);
        EXPECT_FALSE(b.remove(k("k")));       // (lamport 2, actor 2)
        EXPECT_FALSE(a.put({}, "k", crdt::value{2}));  // (lamport 2, actor 1)
        sync_all(a, b);
        sync_all(b, a);
        EXPECT_EQ(dump(a), "{}");
        EXPECT_EQ(dump(b), "{}");
    }
    // Put wins: its lamport is higher (a bumps its clock first).
    {
        crdt::doc a(1), b(2);
        EXPECT_FALSE(a.put({}, "k", crdt::value{1}));  // (1, actor 1)
        sync_all(a, b);
        EXPECT_FALSE(b.remove(k("k")));  // (2, actor 2)
        EXPECT_FALSE(a.put({}, "dummy", crdt::value{0}));  // (2, actor 1)
        EXPECT_FALSE(a.put({}, "k", crdt::value{2}));      // (3, actor 1)
        sync2(a, b);
        EXPECT_EQ(dump(a), "{\"dummy\":0,\"k\":2}");
        EXPECT_EQ(dump(b), "{\"dummy\":0,\"k\":2}");
    }
}

TEST(Sync, ConcurrentListInserts) {
    crdt::doc a(1), b(2);
    EXPECT_FALSE(a.make_list({}, "l"));
    sync_all(a, b);
    EXPECT_FALSE(a.insert(k("l"), 0, crdt::value{"a"}));  // (1, actor 1)
    EXPECT_FALSE(b.insert(k("l"), 0, crdt::value{"b"}));  // (1, actor 2)
    sync_all(a, b);
    sync_all(b, a);
    // Same position, same lamport: higher actor id first. No element lost.
    EXPECT_EQ(dump(a), "{\"l\":[\"b\",\"a\"]}");
    EXPECT_EQ(dump(b), "{\"l\":[\"b\",\"a\"]}");
}

TEST(Sync, CounterMergesAcrossActors) {
    crdt::doc a(1), b(2), c(3);
    EXPECT_FALSE(a.put_counter({}, "likes"));
    sync_all(a, b);
    sync_all(a, c);
    EXPECT_FALSE(a.increment(k("likes"), 5));
    EXPECT_FALSE(b.increment(k("likes"), 3));
    EXPECT_FALSE(c.increment(k("likes"), -2));
    sync2(a, b);
    sync2(a, c);
    sync2(b, c);
    crdt::value v;
    for (crdt::doc* d : {&a, &b, &c}) {
        EXPECT_FALSE(d->get(k("likes"), v));
        EXPECT_EQ(v, crdt::value::counter(6));
    }
    EXPECT_EQ(dump(a), dump(b));
    EXPECT_EQ(dump(b), dump(c));
}

TEST(Sync, RemoveVsInsertListElement) {
    crdt::doc a(1), b(2);
    EXPECT_FALSE(a.make_list({}, "l"));
    EXPECT_FALSE(a.insert(k("l"), 0, crdt::value{"x"}));
    EXPECT_FALSE(a.insert(k("l"), 1, crdt::value{"y"}));
    sync_all(a, b);
    EXPECT_FALSE(b.remove(at("l", 0)));          // remove 'x'
    EXPECT_FALSE(a.insert(k("l"), 1, crdt::value{"z"}));  // insert after 'x'
    sync_all(a, b);
    sync_all(b, a);
    // 'x' is tombstoned; 'z' stays after its position. Both converge.
    EXPECT_EQ(dump(a), "{\"l\":[\"z\",\"y\"]}");
    EXPECT_EQ(dump(b), "{\"l\":[\"z\",\"y\"]}");
}

TEST(Sync, NestedSync) {
    crdt::doc a(1), b(2);
    EXPECT_FALSE(a.make_map({}, "doc"));
    EXPECT_FALSE(a.make_list(k("doc"), "items"));
    sync_all(a, b);
    EXPECT_FALSE(a.insert(k("doc", "items"), 0, crdt::value{"one"}));
    EXPECT_FALSE(b.make_map(k("doc"), "meta"));
    EXPECT_FALSE(b.put(k("doc", "meta"), "by", crdt::value{"bob"}));
    sync_all(a, b);
    sync_all(b, a);
    EXPECT_EQ(dump(a), "{\"doc\":{\"items\":[\"one\"],\"meta\":{\"by\":\"bob\"}}}");
    EXPECT_EQ(dump(b), dump(a));
}

// Regression: a put that loses the LWW race for its map entry must still
// create its container node. The node is part of the document's history
// and later ops may reference it (here: an insert into the list the losing
// put created). Before the fix, loading C after A left the insert pending
// forever because node (1,3) never existed in the receiving doc.
TEST(Sync, LosingPutStillCreatesNode) {
    crdt::doc a(1), c(3);
    // C creates a list at "b" (op (1,3)) and inserts into it (op (2,3)).
    EXPECT_FALSE(c.make_list({}, "b"));
    EXPECT_FALSE(c.insert(k("b"), 0, crdt::value{42}));
    // A overwrites "b" with a higher op id (3,1) > (1,3), so C's put loses.
    EXPECT_FALSE(a.put({}, "x", crdt::value{1}));
    EXPECT_FALSE(a.put({}, "y", crdt::value{2}));
    EXPECT_FALSE(a.put({}, "b", crdt::value{true}));

    crdt::doc d1(11), d2(12);
    sync_all(a, d1);
    sync_all(c, d1);  // C's ops arrive after A's winning put.
    sync_all(c, d2);
    sync_all(a, d2);  // Same ops, opposite order.
    EXPECT_EQ(d1.pending_count(), 0u);
    EXPECT_EQ(d2.pending_count(), 0u);
    EXPECT_EQ(d1.op_count(), 5u);
    EXPECT_EQ(d2.op_count(), 5u);
    // A's value wins the visible entry; C's list is an orphaned subtree.
    EXPECT_EQ(dump(d1), "{\"b\":true,\"x\":1,\"y\":2}");
    EXPECT_EQ(dump(d2), dump(d1));
    EXPECT_EQ(save(d1), save(d2));
}
