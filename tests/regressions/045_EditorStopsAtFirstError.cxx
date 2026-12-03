// 045_EditorStopsAtFirstError: an editor chain must stop
// applying at its first failure and report that error from
// done(); calls after the failure apply nothing. A chain
// with no failure applies everything and done() succeeds.
//
// Bug guarded against: a fluent builder that keeps applying
// past a failure (the chain's later ops land on a state the
// caller never intended) or that swallows the error (done()
// reporting success for a half-applied chain). Either is
// silent data corruption from the caller's side: the chain
// reads as one intent.
//
// Fix: editor records the first error_code and turns later
// calls into no-ops; done() returns the recorded error.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <string>

namespace {

std::string dump_of(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

bool is_err(const std::error_code& ec, crdt::errc e) {
    return ec == crdt::make_error_code(e);
}

}  // namespace

TEST(Regression045, ChainStopsAtFirstError) {
    crdt::doc d(1);
    ASSERT_FALSE(d.make_map({}, "m"));
    const std::size_t before = d.op_count();

    const std::error_code ec =
        d.edit()
            .put({"m"}, "a", crdt::value{std::int64_t{1}})
            .put({"missing"}, "b", crdt::value{std::int64_t{2}})
            .put({"m"}, "c", crdt::value{std::int64_t{3}})
            .done();

    EXPECT_TRUE(is_err(ec, crdt::errc::not_found));
    // Exactly one op landed: the put before the failure.
    EXPECT_EQ(d.op_count(), before + 1);
    EXPECT_EQ(dump_of(d), R"({"m":{"a":1}})");
}

TEST(Regression045, SuccessfulChainAppliesEverything) {
    crdt::doc d(1);
    const std::error_code ec =
        d.edit()
            .make_map({}, "m")
            .put({"m"}, "a", crdt::value{std::int64_t{1}})
            .make_list({}, "l")
            .insert({"l"}, 0, crdt::value{std::string{"x"}})
            .put_counter({}, "n")
            .increment({"n"}, 5)
            .done();
    EXPECT_FALSE(ec);
    EXPECT_EQ(d.op_count(), 6u);
    EXPECT_EQ(dump_of(d), R"({"l":["x"],"m":{"a":1},"n":counter(5)})");
}

TEST(Regression045, FirstErrorWins) {
    crdt::doc d(1);
    auto ed = d.edit();
    ed.put({"missing"}, "a", crdt::value{std::int64_t{1}});
    const std::error_code first = ed.error();
    EXPECT_TRUE(is_err(first, crdt::errc::not_found));
    // A second, different failure must not replace the first.
    ed.increment({"also-missing"}, 1);
    EXPECT_EQ(ed.done(), first);
    EXPECT_EQ(d.op_count(), 0u);
}

TEST(Regression045, CheckedChainThrowsAtFailingCall) {
    crdt::checked_doc d(1);
    d.make_map({}, "m");
    EXPECT_THROW(d.put({"m"}, "a", crdt::value{std::int64_t{1}})
                     .put({"missing"}, "b", crdt::value{std::int64_t{2}})
                     .put({"m"}, "c", crdt::value{std::int64_t{3}}),
                 std::system_error);
    // The put before the failure applied; the one after the
    // throw never ran.
    EXPECT_EQ(d.dump(), R"({"m":{"a":1}})");
}

TEST(Regression045, TransactionChainPoisonsOnStagingFailure) {
    crdt::doc d(1);
    auto tx = d.begin_transaction();
    const std::error_code ec =
        tx.put({}, "a", crdt::value{std::int64_t{1}})
            .put({"missing"}, "b", crdt::value{std::int64_t{2}})
            .put({}, "c", crdt::value{std::int64_t{3}})
            .commit();
    EXPECT_TRUE(is_err(ec, crdt::errc::not_found));
    // Poisoned: nothing applied, not even the first put.
    EXPECT_EQ(d.op_count(), 0u);
    EXPECT_EQ(dump_of(d), "{}");
}

TEST(Regression045, SyncEditorAppliesAndStops) {
    crdt::sync_doc d(1);
    const std::error_code ec =
        d.edit()
            .make_list({}, "l")
            .insert({"l"}, 0, crdt::value{std::int64_t{7}})
            .remove({"missing"})
            .insert({"l"}, 1, crdt::value{std::int64_t{8}})
            .done();
    EXPECT_TRUE(is_err(ec, crdt::errc::not_found));
    std::string out;
    ASSERT_FALSE(d.dump(out));
    EXPECT_EQ(out, R"({"l":[7]})");
}
