#include <crdtcxx/crdtcxx.hxx>

#include <gtest/gtest.h>

#include <cstdint>
#include <system_error>
#include <vector>

namespace {

using namespace crdt;

}  // namespace

TEST(Checked, MustThrowsOnlyOnError) {
    EXPECT_NO_THROW(must(std::error_code{}));
    try {
        must(make_error_code(errc::not_found));
        FAIL() << "must did not throw";
    } catch (const std::system_error& e) {
        EXPECT_EQ(e.code(), make_error_code(errc::not_found));
    }
}

TEST(Checked, MutationsAndReadsReturnValues) {
    checked_doc d(1);
    d.make_map({}, "m");
    d.put({"m"}, "x", value{std::int64_t{3}});
    EXPECT_EQ(d.dump(), "{\"m\":{\"x\":3}}");
    value v = d.get({"m", "x"});
    EXPECT_EQ(v, value{std::int64_t{3}});
    EXPECT_EQ(d.op_count(), 2u);
}

TEST(Checked, FailureThrowsWithTheCode) {
    checked_doc d(1);
    try {
        d.put({"missing"}, "x", value{std::int64_t{1}});
        FAIL() << "put into a missing parent did not throw";
    } catch (const std::system_error& e) {
        EXPECT_EQ(e.code(), make_error_code(errc::not_found));
    }
}

TEST(Checked, UndoOnEmptyStackThrows) {
    checked_doc d(1);
    EXPECT_FALSE(d.can_undo());
    try {
        d.undo();
        FAIL() << "undo on an empty stack did not throw";
    } catch (const std::system_error& e) {
        EXPECT_EQ(e.code(), make_error_code(errc::nothing_to_undo));
    }
    d.put({}, "a", value{std::int64_t{1}});
    d.undo();
    EXPECT_EQ(d.dump(), "{}");
    d.redo();
    EXPECT_EQ(d.dump(), "{\"a\":1}");
}

TEST(Checked, SyncRoundTripThroughValues) {
    checked_doc a(1), b(2);
    a.make_list({}, "items");
    a.insert({"items"}, 0, value{"one"});
    b.load(a.save_incremental(b.state_vector()));
    EXPECT_EQ(b.dump(), a.dump());
    b.insert({"items"}, 1, value{"two"});
    a.load(b.save_incremental(a.state_vector()));
    EXPECT_EQ(a.dump(), "{\"items\":[\"one\",\"two\"]}");
    checked_doc c(3);
    c.load_snapshot(a.snapshot());
    EXPECT_EQ(c.dump(), a.dump());
}

TEST(Checked, BadBytesThrowBadData) {
    checked_doc d(1);
    const std::vector<std::uint8_t> junk = {0x01, 0x02, 0x03};
    try {
        d.load(junk);
        FAIL() << "load of junk bytes did not throw";
    } catch (const std::system_error& e) {
        EXPECT_EQ(e.code(), make_error_code(errc::bad_data));
    }
    // The raw doc still reports the same failure as a code, for
    // callers that handle untrusted input locally.
    EXPECT_EQ(d.raw().load(junk), make_error_code(errc::bad_data));
}

TEST(Checked, TransactionCommitsAtomically) {
    checked_doc d(1);
    d.make_map({}, "m");
    {
        checked_transaction tx = d.begin_transaction();
        tx.put({"m"}, "x", value{std::int64_t{1}});
        tx.put({"m"}, "y", value{std::int64_t{2}});
        tx.commit();
    }
    EXPECT_EQ(d.dump(), "{\"m\":{\"x\":1,\"y\":2}}");
    {
        checked_transaction tx = d.begin_transaction();
        tx.put({"m"}, "z", value{std::int64_t{3}});
        // No commit: destroying the transaction discards it.
    }
    EXPECT_EQ(d.dump(), "{\"m\":{\"x\":1,\"y\":2}}");
}

TEST(Checked, CheckedCallWrapsPlainCalls) {
    doc d(1);
    checked_call([&] { return d.put({}, "a", value{std::int64_t{1}}); });
    EXPECT_THROW(
        checked_call([&] { return d.remove({"nope"}); }),
        std::system_error);
}

TEST(Checked, PatchesAndCompact) {
    checked_doc d(1);
    d.put({}, "a", value{std::int64_t{1}});
    std::vector<patch> patches = d.take_patches();
    EXPECT_EQ(patches.size(), 1u);
    d.compact(d.state_vector());
    EXPECT_EQ(d.dump(), "{\"a\":1}");
}
