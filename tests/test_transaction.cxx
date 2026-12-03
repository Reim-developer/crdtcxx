// Transaction tests: atomic multi-op transactions — local
// atomicity, peer atomicity (partial-group delivery), patches, and
// the wire shape (a 1-op transaction is a plain op; a grouped op
// costs 13 bytes on the wire).
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <utility>
#include <vector>

namespace {

crdt::path k(const char* key) { return {crdt::path_segment::key_of(key)}; }
crdt::path at(const char* key, std::size_t i) {
    return {crdt::path_segment::key_of(key), crdt::path_segment::index_of(i)};
}

bool is_err(const std::error_code& ec, crdt::errc e) {
    return ec == crdt::make_error_code(e);
}

std::string dump_of(crdt::doc& d) {
    std::string s;
    EXPECT_FALSE(d.dump(s));
    return s;
}

std::vector<std::uint8_t> save_of(crdt::doc& d) {
    std::vector<std::uint8_t> bytes;
    EXPECT_FALSE(d.save(bytes));
    return bytes;
}

std::vector<crdt::patch> drain(crdt::doc& d) {
    std::vector<crdt::patch> patches;
    EXPECT_FALSE(d.take_patches(patches));
    return patches;
}

// A doc with a list "l" = ["x"] and a counter "c" = 0, for the tests
// that need existing state to stage against.
crdt::doc seeded_doc(std::uint64_t actor) {
    crdt::doc d(actor);
    EXPECT_FALSE(d.make_list({}, "l"));
    EXPECT_FALSE(d.insert(k("l"), 0, crdt::value{"x"}));
    EXPECT_FALSE(d.put_counter({}, "c"));
    EXPECT_EQ(drain(d).size(), 3u);  // discard the seeding patches
    return d;
}

}  // namespace

TEST(Transaction, CommitAppliesAllOps) {
    crdt::doc d(1);
    {
        auto tx = d.begin_transaction();
        ASSERT_FALSE(tx.put({}, "a", crdt::value{std::int64_t{1}}));
        ASSERT_FALSE(tx.put({}, "b", crdt::value{std::int64_t{2}}));
        ASSERT_FALSE(tx.make_list({}, "l"));
        ASSERT_FALSE(tx.insert(k("l"), 0, crdt::value{"x"}));
        // Reads see the pre-transaction state: the doc has not changed.
        EXPECT_EQ(dump_of(d), "{}");
        EXPECT_EQ(d.op_count(), 0u);
        ASSERT_FALSE(tx.commit());
    }
    EXPECT_EQ(d.op_count(), 4u);
    EXPECT_EQ(dump_of(d), R"({"a":1,"b":2,"l":["x"]})");
    // The effects drain as individual patches in member order.
    std::vector<crdt::patch> patches = drain(d);
    ASSERT_EQ(patches.size(), 4u);
    EXPECT_EQ(patches[0].kind, crdt::patch_kind::put);
    EXPECT_EQ(patches[0].target, k("a"));
    EXPECT_EQ(patches[1].kind, crdt::patch_kind::put);
    EXPECT_EQ(patches[1].target, k("b"));
    EXPECT_EQ(patches[2].kind, crdt::patch_kind::make_list);
    EXPECT_EQ(patches[2].target, k("l"));
    EXPECT_EQ(patches[3].kind, crdt::patch_kind::insert);
    EXPECT_EQ(patches[3].target, at("l", 0));
}

TEST(Transaction, EmptyCommitCreatesNoOp) {
    crdt::doc d = seeded_doc(1);
    const std::vector<std::uint8_t> before = save_of(d);
    {
        auto tx = d.begin_transaction();
        ASSERT_FALSE(tx.commit());
    }
    EXPECT_EQ(d.op_count(), 3u);
    EXPECT_EQ(save_of(d), before);
    // Staging only no-ops (an empty insert, an empty delete) also
    // commits empty: no intent is recorded for an op that creates
    // nothing.
    {
        auto tx = d.begin_transaction();
        ASSERT_FALSE(tx.insert_text(k("l"), 0, ""));
        ASSERT_FALSE(tx.commit());
    }
    EXPECT_EQ(d.op_count(), 3u);
    EXPECT_EQ(save_of(d), before);
}

TEST(Transaction, DiscardOnDestroy) {
    crdt::doc d = seeded_doc(1);
    const std::vector<std::uint8_t> before = save_of(d);
    {
        auto tx = d.begin_transaction();
        ASSERT_FALSE(tx.put({}, "a", crdt::value{std::int64_t{1}}));
        ASSERT_FALSE(tx.remove(k("l")));
        // No commit: the transaction is discarded.
    }
    EXPECT_EQ(d.op_count(), 3u);
    EXPECT_EQ(save_of(d), before);
    EXPECT_EQ(dump_of(d), R"({"c":counter(0),"l":["x"]})");
    EXPECT_TRUE(drain(d).empty());
}

TEST(Transaction, NestedBeginRejected) {
    crdt::doc d(1);
    auto tx1 = d.begin_transaction();
    auto tx2 = d.begin_transaction();
    // The second begin returns a dead transaction: every method
    // returns transaction_open (value 7).
    EXPECT_TRUE(is_err(tx2.put({}, "a", crdt::value{std::int64_t{1}}),
                       crdt::errc::transaction_open));
    EXPECT_TRUE(is_err(tx2.commit(), crdt::errc::transaction_open));
    EXPECT_EQ(crdt::make_error_code(crdt::errc::transaction_open).value(), 7);
    // The first transaction is unaffected, and a new begin works
    // once it commits.
    ASSERT_FALSE(tx1.put({}, "a", crdt::value{std::int64_t{1}}));
    ASSERT_FALSE(tx1.commit());
    auto tx3 = d.begin_transaction();
    ASSERT_FALSE(tx3.put({}, "b", crdt::value{std::int64_t{2}}));
    ASSERT_FALSE(tx3.commit());
    EXPECT_EQ(dump_of(d), R"({"a":1,"b":2})");
}

TEST(Transaction, FailedCommitLeavesSaveByteIdentical) {
    crdt::doc d = seeded_doc(1);
    // Stage an insert into "l" (valid now), then directly remove
    // "l": commit re-validates against the current state and fails.
    auto tx = d.begin_transaction();
    ASSERT_FALSE(tx.insert(k("l"), 1, crdt::value{"y"}));
    ASSERT_FALSE(d.remove(k("l")));
    const std::vector<std::uint8_t> before_commit = save_of(d);
    const std::error_code ec = tx.commit();
    EXPECT_TRUE(is_err(ec, crdt::errc::not_found));
    // The doc is unchanged by the failed commit: byte-identical
    // save, and the direct remove is the only change.
    EXPECT_EQ(save_of(d), before_commit);
    EXPECT_EQ(d.op_count(), 4u);
    EXPECT_EQ(dump_of(d), R"({"c":counter(0)})");
    // The failed commit closed the transaction: staging now fails,
    // and a new transaction can begin.
    EXPECT_TRUE(tx.put({}, "z", crdt::value{std::int64_t{1}}));
    auto tx2 = d.begin_transaction();
    ASSERT_FALSE(tx2.put({}, "z", crdt::value{std::int64_t{1}}));
    ASSERT_FALSE(tx2.commit());
}

TEST(Transaction, ReadsSeePreTransactionState) {
    crdt::doc d = seeded_doc(1);
    auto tx = d.begin_transaction();
    ASSERT_FALSE(tx.put({}, "a", crdt::value{std::int64_t{1}}));
    ASSERT_FALSE(tx.remove(k("l")));
    ASSERT_FALSE(tx.increment(k("c"), 5));
    // get() and dump() see the pre-transaction state throughout.
    crdt::value v;
    ASSERT_FALSE(d.get({}, v));
    EXPECT_EQ(dump_of(d), R"({"c":counter(0),"l":["x"]})");
    ASSERT_FALSE(d.get(k("c"), v));
    EXPECT_EQ(std::get<crdt::counter_value>(v.data).value, 0);
    ASSERT_FALSE(tx.commit());
    EXPECT_EQ(dump_of(d), R"({"a":1,"c":counter(5)})");
}

TEST(Transaction, CommitAfterDirectMutationRevalidates) {
    crdt::doc d = seeded_doc(1);
    // Stage an insert at index 1 (valid: "l" has 1 element), then
    // directly insert at index 0. Commit re-validates: index 1 is
    // still valid, so it succeeds — and the staged insert lands at
    // index 1 of the CURRENT list (after the direct insert), not
    // where the list was at staging time.
    auto tx = d.begin_transaction();
    ASSERT_FALSE(tx.insert(k("l"), 1, crdt::value{"y"}));
    ASSERT_FALSE(d.insert(k("l"), 0, crdt::value{"head"}));
    ASSERT_FALSE(tx.commit());
    EXPECT_EQ(dump_of(d), R"({"c":counter(0),"l":["head","y","x"]})");
}

TEST(Transaction, GroupOf100Ops) {
    crdt::doc d(1);
    {
        auto tx = d.begin_transaction();
        for (int i = 0; i < 100; ++i) {
            ASSERT_FALSE(tx.put({}, "k" + std::to_string(i),
                                crdt::value{std::int64_t{i}}));
        }
        ASSERT_FALSE(tx.commit());
    }
    EXPECT_EQ(d.op_count(), 100u);
    EXPECT_EQ(drain(d).size(), 100u);
    // A peer that loads the save converges, byte-identically.
    crdt::doc peer(2);
    ASSERT_FALSE(peer.load(save_of(d)));
    EXPECT_EQ(dump_of(peer), dump_of(d));
    EXPECT_EQ(save_of(peer), save_of(d));
    EXPECT_EQ(peer.pending_count(), 0u);
}

TEST(Transaction, StagingFailurePoisonsTransaction) {
    crdt::doc d = seeded_doc(1);
    auto tx = d.begin_transaction();
    ASSERT_FALSE(tx.put({}, "a", crdt::value{std::int64_t{1}}));
    // A staging call that fails (bad path) poisons the
    // transaction: later staging calls stage nothing and
    // report the first error...
    const std::error_code bad =
        tx.put(k("missing"), "b", crdt::value{std::int64_t{2}});
    EXPECT_TRUE(is_err(bad, crdt::errc::not_found));
    EXPECT_EQ(tx.insert_text(k("l"), 0, "").error(), bad);
    EXPECT_EQ(tx.put({}, "d", crdt::value{std::int64_t{3}}).error(),
              bad);
    // ...and commit applies nothing, returning that error.
    EXPECT_EQ(tx.commit(), bad);
    EXPECT_EQ(d.op_count(), 3u);  // the seeded ops only
    EXPECT_EQ(dump_of(d), R"({"c":counter(0),"l":["x"]})");
}

TEST(Transaction, OneOpTransactionIsPlainOp) {
    // A 1-op transaction is a plain op: the save is byte-identical
    // to the same op done directly (no group marker on the wire).
    crdt::doc via_tx(1), direct(1);
    {
        auto tx = via_tx.begin_transaction();
        ASSERT_FALSE(tx.put({}, "a", crdt::value{std::int64_t{1}}));
        ASSERT_FALSE(tx.commit());
    }
    ASSERT_FALSE(direct.put({}, "a", crdt::value{std::int64_t{1}}));
    EXPECT_EQ(save_of(via_tx), save_of(direct));
    EXPECT_EQ(via_tx.op_count(), 1u);
}

TEST(Transaction, GroupedOpCosts13BytesPerMember) {
    // A grouped op carries a kind-7 marker (1) + group lamport (8)
    // + group size (4) = 13 bytes more than the same plain op.
    crdt::doc via_tx(1), direct(1);
    {
        auto tx = via_tx.begin_transaction();
        ASSERT_FALSE(tx.put({}, "a", crdt::value{std::int64_t{1}}));
        ASSERT_FALSE(tx.put({}, "b", crdt::value{std::int64_t{2}}));
        ASSERT_FALSE(tx.commit());
    }
    ASSERT_FALSE(direct.put({}, "a", crdt::value{std::int64_t{1}}));
    ASSERT_FALSE(direct.put({}, "b", crdt::value{std::int64_t{2}}));
    EXPECT_EQ(save_of(via_tx).size(), save_of(direct).size() + 26u);
}

TEST(Transaction, CommitTwiceAndStageAfterCommitFail) {
    crdt::doc d(1);
    auto tx = d.begin_transaction();
    ASSERT_FALSE(tx.put({}, "a", crdt::value{std::int64_t{1}}));
    ASSERT_FALSE(tx.commit());
    EXPECT_TRUE(tx.commit());
    EXPECT_TRUE(tx.put({}, "b", crdt::value{std::int64_t{2}}));
    EXPECT_EQ(d.op_count(), 1u);
}

TEST(Transaction, MoveTransaction) {
    crdt::doc d(1);
    auto tx = d.begin_transaction();
    ASSERT_FALSE(tx.put({}, "a", crdt::value{std::int64_t{1}}));
    auto moved = std::move(tx);
    // The moved-from transaction is dead; the moved-to one commits.
    EXPECT_TRUE(tx.put({}, "b", crdt::value{std::int64_t{2}}));
    ASSERT_FALSE(moved.put({}, "b", crdt::value{std::int64_t{2}}));
    ASSERT_FALSE(moved.commit());
    EXPECT_EQ(dump_of(d), R"({"a":1,"b":2})");
}

TEST(Transaction, TextInTransaction) {
    crdt::doc d(1);
    {
        auto tx = d.begin_transaction();
        ASSERT_FALSE(tx.make_text({}, "body"));
        ASSERT_FALSE(tx.insert_text(k("body"), 0, "hello"));
        ASSERT_FALSE(tx.insert_text(k("body"), 5, " world"));
        ASSERT_FALSE(tx.delete_text(k("body"), 5, 1));
        ASSERT_FALSE(tx.commit());
    }
    EXPECT_EQ(dump_of(d), R"({"body":"helloworld"})");
    crdt::doc peer(2);
    ASSERT_FALSE(peer.load(save_of(d)));
    EXPECT_EQ(dump_of(peer), dump_of(d));
    EXPECT_EQ(save_of(peer), save_of(d));
}

TEST(Transaction, CounterInTransaction) {
    crdt::doc d = seeded_doc(1);
    {
        auto tx = d.begin_transaction();
        ASSERT_FALSE(tx.put_counter({}, "views"));
        ASSERT_FALSE(tx.increment(k("views"), 5));
        ASSERT_FALSE(tx.increment(k("c"), -3));
        ASSERT_FALSE(tx.commit());
    }
    EXPECT_EQ(dump_of(d),
              R"({"c":counter(-3),"l":["x"],"views":counter(5)})");
    crdt::doc peer(2);
    ASSERT_FALSE(peer.load(save_of(d)));
    EXPECT_EQ(dump_of(peer), dump_of(d));
}

TEST(Transaction, NestedCreationInOneTransaction) {
    // Member 1 creates a map, member 2 creates a text node inside
    // it, member 3 types into it. On the peer this exercises the
    // group overlay: member 3 validates against a node member 2
    // created, which member 2 validated against a node member 1
    // created — none of them exists in the peer's tables yet.
    crdt::doc d(1);
    const crdt::path inner = {crdt::path_segment::key_of("outer"),
                              crdt::path_segment::key_of("inner")};
    {
        auto tx = d.begin_transaction();
        ASSERT_FALSE(tx.make_map({}, "outer"));
        ASSERT_FALSE(tx.make_text(k("outer"), "inner"));
        ASSERT_FALSE(tx.insert_text(inner, 0, "deep"));
        ASSERT_FALSE(tx.commit());
    }
    EXPECT_EQ(dump_of(d), R"({"outer":{"inner":"deep"}})");
    crdt::doc peer(2);
    ASSERT_FALSE(peer.load(save_of(d)));
    EXPECT_EQ(dump_of(peer), dump_of(d));
    EXPECT_EQ(peer.pending_count(), 0u);
}

// Deliver a group's suffix first (the first member is missing):
// the peer must observe NOTHING — no visible change, no patches —
// until the first member arrives, then the whole group applies.
TEST(Transaction, PartialGroupDeliverySeesNothing) {
    crdt::doc d(1);
    {
        auto tx = d.begin_transaction();
        ASSERT_FALSE(tx.put({}, "a", crdt::value{std::int64_t{1}}));
        ASSERT_FALSE(tx.put({}, "b", crdt::value{std::int64_t{2}}));
        ASSERT_FALSE(tx.make_list({}, "l"));
        ASSERT_FALSE(tx.insert(k("l"), 0, crdt::value{"x"}));
        ASSERT_FALSE(tx.commit());
    }
    // The group members are lamports 1..4. The suffix (lamports
    // 2..4) is everything above cutoff 1.
    std::vector<std::uint8_t> suffix;
    ASSERT_FALSE(d.save_incremental({{1, {1, 0}}}, suffix));
    crdt::doc peer(2);
    ASSERT_FALSE(peer.load(suffix));
    EXPECT_EQ(dump_of(peer), "{}");
    EXPECT_EQ(peer.pending_count(), 3u);
    EXPECT_TRUE(drain(peer).empty());
    // Now the full save: the missing first member arrives (the
    // rest are duplicates) and the whole group applies at once.
    ASSERT_FALSE(peer.load(save_of(d)));
    EXPECT_EQ(dump_of(peer), R"({"a":1,"b":2,"l":["x"]})");
    EXPECT_EQ(peer.pending_count(), 0u);
    EXPECT_EQ(drain(peer).size(), 4u);
}

TEST(Transaction, InterleavedGroupsApply) {
    // Regression: retry_group sorted a group's member indices by
    // op id (lamport order) but erased them from pending_ in
    // reverse list order, assuming that was descending index
    // order. When two groups interleave in pending_ — the victim
    // group blocked on a missing dependency while the other group
    // applies — the erase removed the wrong elements: a live
    // member of the blocked group (lost forever, since it stays in
    // pending_ids_ and re-delivery is filtered as a duplicate) and
    // ran past the end. The blocked group then never completes.
    // Reproduce the interleave: the second group's later members
    // arrive first (high cutoffs), the first group's members and
    // the blocked group's members arrive after, so the applying
    // group's members sit out of op-id order in pending_.
    crdt::doc d(1);
    ASSERT_FALSE(d.put_counter({}, "c"));  // lamport 1: counter (1,1)
    {
        auto tx = d.begin_transaction();
        ASSERT_FALSE(tx.increment(k("c"), 1));  // lamport 2: targets (1,1)
        ASSERT_FALSE(tx.put({}, "y1", crdt::value{std::int64_t{1}}));  // 3
        ASSERT_FALSE(tx.put({}, "y2", crdt::value{std::int64_t{2}}));  // 4
        ASSERT_FALSE(tx.commit());
    }
    {
        auto tx = d.begin_transaction();
        ASSERT_FALSE(tx.put({}, "x1", crdt::value{std::int64_t{1}}));  // 5
        ASSERT_FALSE(tx.put({}, "x2", crdt::value{std::int64_t{2}}));  // 6
        ASSERT_FALSE(tx.put({}, "x3", crdt::value{std::int64_t{3}}));  // 7
        ASSERT_FALSE(tx.commit());
    }
    crdt::doc peer(2);
    // Member 7 first, then 6: the applying group's members arrive
    // in descending lamport order.
    std::vector<std::uint8_t> s;
    ASSERT_FALSE(d.save_incremental({{1, {6, 0}}}, s));
    ASSERT_FALSE(peer.load(s));
    EXPECT_EQ(peer.pending_count(), 1u);
    ASSERT_FALSE(d.save_incremental({{1, {5, 0}}}, s));
    ASSERT_FALSE(peer.load(s));
    EXPECT_EQ(peer.pending_count(), 2u);
    // Now members 2..5: pending_ is [7, 6, 2, 3, 4, 5]. Group
    // (2,1) is complete but blocked — member 2 targets (1,1),
    // which has not arrived — and group (5,1) chains behind it
    // (member 5's predecessor is member 4), so neither group
    // applies yet. "c" is absent: the counter itself (op 1) has
    // not arrived yet.
    ASSERT_FALSE(d.save_incremental({{1, {1, 0}}}, s));
    ASSERT_FALSE(peer.load(s));
    EXPECT_EQ(dump_of(peer), "{}");
    EXPECT_EQ(peer.pending_count(), 6u);
    // The missing counter op arrives: the blocked group applies.
    ASSERT_FALSE(peer.load(save_of(d)));
    EXPECT_EQ(dump_of(peer), dump_of(d));
    EXPECT_EQ(peer.pending_count(), 0u);
    EXPECT_EQ(save_of(peer), save_of(d));
    EXPECT_EQ(drain(peer).size(), 7u);
}

TEST(Transaction, OutOfOrderGroupDeliveryConverges) {
    crdt::doc d(1);
    {
        auto tx = d.begin_transaction();
        ASSERT_FALSE(tx.put({}, "a", crdt::value{std::int64_t{1}}));
        ASSERT_FALSE(tx.make_list({}, "l"));
        ASSERT_FALSE(tx.insert(k("l"), 0, crdt::value{"x"}));
        ASSERT_FALSE(tx.commit());
    }
    std::vector<std::uint8_t> suffix;
    ASSERT_FALSE(d.save_incremental({{1, {1, 0}}}, suffix));
    // Peer 1 gets the suffix first, then the full save. Peer 2
    // gets the full save at once. Both must converge
    // byte-identically with the source.
    crdt::doc p1(2), p2(3);
    ASSERT_FALSE(p1.load(suffix));
    EXPECT_EQ(dump_of(p1), "{}");
    ASSERT_FALSE(p1.load(save_of(d)));
    ASSERT_FALSE(p2.load(save_of(d)));
    EXPECT_EQ(dump_of(p1), dump_of(d));
    EXPECT_EQ(dump_of(p2), dump_of(d));
    EXPECT_EQ(save_of(p1), save_of(d));
    EXPECT_EQ(save_of(p2), save_of(d));
}

TEST(Transaction, DuplicateGroupDeliveryIsSilent) {
    crdt::doc d(1);
    {
        auto tx = d.begin_transaction();
        ASSERT_FALSE(tx.put({}, "a", crdt::value{std::int64_t{1}}));
        ASSERT_FALSE(tx.put({}, "b", crdt::value{std::int64_t{2}}));
        ASSERT_FALSE(tx.commit());
    }
    crdt::doc peer(2);
    ASSERT_FALSE(peer.load(save_of(d)));
    EXPECT_EQ(drain(peer).size(), 2u);
    ASSERT_FALSE(peer.load(save_of(d)));
    EXPECT_TRUE(drain(peer).empty());
    EXPECT_EQ(peer.pending_count(), 0u);
    EXPECT_EQ(dump_of(peer), dump_of(d));
}

TEST(Transaction, ConcurrentTransactionsConverge) {
    // Two peers transact on the SAME keys concurrently; after a
    // full sync both ways they must converge byte-identically
    // (LWW/RGA/counter rules, same as single ops).
    crdt::doc a(1), b(2);
    {
        auto tx = a.begin_transaction();
        ASSERT_FALSE(tx.put({}, "k", crdt::value{"from-a"}));
        ASSERT_FALSE(tx.put_counter({}, "c"));
        ASSERT_FALSE(tx.increment(k("c"), 5));
        ASSERT_FALSE(tx.commit());
    }
    {
        auto tx = b.begin_transaction();
        ASSERT_FALSE(tx.put({}, "k", crdt::value{"from-b"}));
        ASSERT_FALSE(tx.put_counter({}, "c"));
        ASSERT_FALSE(tx.increment(k("c"), 3));
        ASSERT_FALSE(tx.commit());
    }
    std::vector<std::uint8_t> a_bytes = save_of(a);
    std::vector<std::uint8_t> b_bytes = save_of(b);
    ASSERT_FALSE(a.load(b_bytes));
    ASSERT_FALSE(b.load(a_bytes));
    EXPECT_EQ(dump_of(a), dump_of(b));
    EXPECT_EQ(save_of(a), save_of(b));
    EXPECT_EQ(a.pending_count(), 0u);
    EXPECT_EQ(b.pending_count(), 0u);
}

TEST(Transaction, InterleavedWithSingleOps) {
    crdt::doc a(1), b(2);
    {
        auto tx = a.begin_transaction();
        ASSERT_FALSE(tx.put({}, "k", crdt::value{"tx-a"}));
        ASSERT_FALSE(tx.make_list({}, "l"));
        ASSERT_FALSE(tx.insert(k("l"), 0, crdt::value{"tx"}));
        ASSERT_FALSE(tx.commit());
    }
    ASSERT_FALSE(b.put({}, "k", crdt::value{"single-b"}));
    ASSERT_FALSE(b.make_list({}, "l"));
    ASSERT_FALSE(b.insert(k("l"), 0, crdt::value{"single"}));
    std::vector<std::uint8_t> a_bytes = save_of(a);
    std::vector<std::uint8_t> b_bytes = save_of(b);
    ASSERT_FALSE(a.load(b_bytes));
    ASSERT_FALSE(b.load(a_bytes));
    EXPECT_EQ(dump_of(a), dump_of(b));
    EXPECT_EQ(save_of(a), save_of(b));
}

// A complete group whose members depend on a node the peer does
// not have yet waits in pending (not_found), then applies when the
// dependency arrives.
TEST(Transaction, CompleteGroupWaitsForDependency) {
    crdt::doc d(1);
    ASSERT_FALSE(d.make_list({}, "l"));  // lamport 1
    {
        auto tx = d.begin_transaction();
        ASSERT_FALSE(tx.insert(k("l"), 0, crdt::value{"x"}));
        ASSERT_FALSE(tx.insert(k("l"), 1, crdt::value{"y"}));
        ASSERT_FALSE(tx.commit());
    }
    // The tx members are lamports 2..3; the suffix above cutoff 1
    // is the complete group, without its dependency (lamport 1).
    std::vector<std::uint8_t> group_only;
    ASSERT_FALSE(d.save_incremental({{1, {1, 0}}}, group_only));
    crdt::doc peer(2);
    ASSERT_FALSE(peer.load(group_only));
    EXPECT_EQ(dump_of(peer), "{}");
    EXPECT_EQ(peer.pending_count(), 2u);
    EXPECT_TRUE(drain(peer).empty());
    // The dependency arrives: the group applies at once.
    ASSERT_FALSE(peer.load(save_of(d)));
    EXPECT_EQ(dump_of(peer), R"({"l":["x","y"]})");
    EXPECT_EQ(peer.pending_count(), 0u);
    EXPECT_EQ(drain(peer).size(), 3u);  // make_list + 2 inserts
}

// A member whose group size disagrees with the size already held
// for the group is malformed and dropped on arrival; the group
// waits, and recovers when the member arrives with the right size.
// The forged byte is the low byte of the second op's group-size
// field, and the record hash is recomputed over the forged
// record so the decoder accepts it and the group layer is what
// drops the member. Layout of a 2-put tx save (actor 1): header
// 10 bytes, then op 1 (84 bytes: id 16, prev lamport 8, prev
// hash 8, marker 1, group lamport 8, size 4, kind 1, parent 16,
// key len 4, key 1, tag 1, i64 8, record hash 8), so op 2 starts
// at 94; its marker is at 126 and its group size at 135..138.
// The marker assertions anchor the layout: if the encoding
// changes, they fail first instead of patching a silent wrong
// byte.
TEST(Transaction, GroupSizeMismatchDropsMember) {
    crdt::doc d(1);
    {
        auto tx = d.begin_transaction();
        ASSERT_FALSE(tx.put({}, "a", crdt::value{std::int64_t{1}}));
        ASSERT_FALSE(tx.put({}, "b", crdt::value{std::int64_t{2}}));
        ASSERT_FALSE(tx.commit());
    }
    const std::vector<std::uint8_t> valid = save_of(d);
    ASSERT_EQ(valid.size(), 178u);  // 10 header + 84 + 84
    ASSERT_EQ(valid[42], 7u);       // op 1 marker
    ASSERT_EQ(valid[126], 7u);      // op 2 marker
    std::vector<std::uint8_t> forged = valid;
    forged[135] = 3;  // op 2 now claims group size 3; op 1 claims 2
    // Re-seal op 2's record hash (FNV-1a 64 over the record bytes
    // before it) so the forgery reaches the group layer.
    std::uint64_t hash = 14695981039346656037ULL;
    for (std::size_t i = 94; i < 170; ++i) {
        hash ^= forged[i];
        hash *= 1099511628211ULL;
    }
    for (int i = 0; i < 8; ++i)
        forged[170 + i] =
            static_cast<std::uint8_t>(hash >> (8 * i));
    crdt::doc peer(2);
    ASSERT_FALSE(peer.load(forged));
    // Member 1 is held (group size 2); member 2 was dropped.
    EXPECT_EQ(dump_of(peer), "{}");
    EXPECT_EQ(peer.pending_count(), 1u);
    EXPECT_TRUE(drain(peer).empty());
    // Loading the valid save again delivers member 2 with the right
    // size (member 1 is a duplicate in pending): the group completes.
    ASSERT_FALSE(peer.load(valid));
    EXPECT_EQ(dump_of(peer), R"({"a":1,"b":2})");
    EXPECT_EQ(peer.pending_count(), 0u);
    EXPECT_EQ(drain(peer).size(), 2u);
}
