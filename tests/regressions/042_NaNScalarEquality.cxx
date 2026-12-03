// 042_NaNScalarEquality: real values compare equal when
// both are NaN, in value::operator== and in the payload
// comparisons validation relies on.
//
// Bug: value equality was the variant default, so a NaN
// real compared unequal to itself. A presence update
// carrying NaN therefore changed the entry table on every
// redelivery (the presence fuzzer's idempotence invariant),
// and a list_restore whose payload was NaN never matched
// the element's NaN scalar, so an honest restore of a NaN
// element was dropped as malformed on peers that held the
// element while peers that had husked it applied it.
//
// Fix: value::operator== and detail::payload_equal treat
// NaN == NaN, making data equality total.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <string>
#include <vector>

namespace {

std::string dump_of(crdt::doc& d) {
    std::string s;
    EXPECT_FALSE(d.dump(s));
    return s;
}

double nan() { return std::numeric_limits<double>::quiet_NaN(); }

}  // namespace

TEST(Regression042, ValueEqualityIsTotal) {
    EXPECT_EQ(crdt::value{nan()}, crdt::value{nan()});
    EXPECT_NE(crdt::value{nan()}, crdt::value{1.0});
    crdt::value::list l;
    l.push_back(crdt::value{nan()});
    EXPECT_EQ(crdt::value{l}, crdt::value{l});
}

TEST(Regression042, NaNElementRestores) {
    crdt::doc a(1);
    ASSERT_FALSE(a.make_list({}, "l"));
    ASSERT_FALSE(a.insert({"l"}, 0, crdt::value{nan()}));
    crdt::doc b(2);
    std::vector<std::uint8_t> bytes;
    ASSERT_FALSE(a.save(bytes));
    ASSERT_FALSE(b.load(bytes));
    EXPECT_EQ(dump_of(a), dump_of(b));
    // Remove + undo on b: the inverse list_restore carries
    // the NaN payload and must match the element's scalar.
    ASSERT_FALSE(b.remove({"l", std::size_t{0}}));
    EXPECT_EQ(dump_of(b), R"({"l":[]})");
    ASSERT_FALSE(b.undo());
    EXPECT_EQ(dump_of(b), dump_of(a));
    // The restore op syncs back to a.
    ASSERT_FALSE(b.save(bytes));
    ASSERT_FALSE(a.load(bytes));
    EXPECT_EQ(dump_of(a), dump_of(b));
    EXPECT_EQ(a.pending_count(), 0u);
}

TEST(Regression042, PresenceNaNRedeliveryIsIdempotent) {
    crdt::presence a(1), b(2);
    ASSERT_FALSE(a.set("k", crdt::value{nan()}, 0, 10000));
    std::vector<std::uint8_t> msg;
    ASSERT_TRUE(a.take_outgoing(msg));
    ASSERT_FALSE(b.deliver(msg, 0));
    std::vector<crdt::presence_entry> once, twice;
    ASSERT_FALSE(b.entries(0, once));
    ASSERT_FALSE(b.deliver(msg, 0));
    ASSERT_FALSE(b.entries(0, twice));
    EXPECT_EQ(once, twice);
    ASSERT_EQ(once.size(), 1u);
    EXPECT_TRUE(std::isnan(std::get<double>(once[0].val.data)));
}
