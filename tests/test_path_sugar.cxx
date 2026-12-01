// Path sugar: strings convert to key segments and integers to
// index segments, so paths can be written inline ({"users", 2,
// "name"}) instead of through key_of/index_of at every step. The
// factories stay as the explicit forms and must agree with the
// conversions segment for segment.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <string>
#include <type_traits>
#include <utility>

namespace {

using crdt::path;
using crdt::path_segment;

static_assert(std::is_constructible_v<path_segment, const char*>);
static_assert(std::is_constructible_v<path_segment, std::string>);
static_assert(std::is_constructible_v<path_segment, int>);
static_assert(std::is_constructible_v<path_segment, std::size_t>);
static_assert(std::is_constructible_v<path_segment, long>);
static_assert(std::is_constructible_v<path_segment, std::uint64_t>);
// Not segments: a null pointer, a bool, a character, a real.
static_assert(!std::is_constructible_v<path_segment, std::nullptr_t>);
static_assert(!std::is_constructible_v<path_segment, bool>);
static_assert(!std::is_constructible_v<path_segment, char>);
static_assert(!std::is_constructible_v<path_segment, double>);

TEST(PathSugar, ConversionsMatchFactories) {
    EXPECT_EQ(path_segment("name"), path_segment::key_of("name"));
    EXPECT_EQ(path_segment(std::string("name")),
              path_segment::key_of("name"));
    EXPECT_EQ(path_segment(3), path_segment::index_of(3));
    // The literal 0 is an index, never a null key.
    EXPECT_EQ(path_segment(0), path_segment::index_of(0));
    EXPECT_TRUE(path_segment(0).is_index);
    EXPECT_FALSE(path_segment("0").is_index);
}

TEST(PathSugar, MixedPathEqualsExplicitPath) {
    const path sugar = {"users", 2, "name"};
    const path explicit_path = {path_segment::key_of("users"),
                                path_segment::index_of(2),
                                path_segment::key_of("name")};
    EXPECT_EQ(sugar, explicit_path);
}

TEST(PathSugar, NegativeIndexNeverResolves) {
    EXPECT_EQ(path_segment(-1),
              path_segment::index_of(static_cast<std::size_t>(-1)));
    crdt::doc d;
    ASSERT_FALSE(d.make_list({}, "items"));
    ASSERT_FALSE(d.insert({"items"}, 0, "a"));
    crdt::value out;
    EXPECT_EQ(d.get({"items", -1}, out).value(),
              static_cast<int>(crdt::errc::not_found));
}

TEST(PathSugar, EndToEndWithSugarOnly) {
    crdt::doc d;
    ASSERT_FALSE(d.make_list({}, "users"));
    ASSERT_FALSE(d.make_map_at({"users"}, 0));
    ASSERT_FALSE(d.put({"users", 0}, "name", "Reim"));
    ASSERT_FALSE(d.put_counter({"users", 0}, "likes"));
    ASSERT_FALSE(d.increment({"users", 0, "likes"}, 7));

    crdt::value out;
    ASSERT_FALSE(d.get({"users", 0, "name"}, out));
    EXPECT_EQ(std::get<std::string>(out.data), "Reim");
    ASSERT_FALSE(d.get({"users", 0, "likes"}, out));
    EXPECT_EQ(std::get<crdt::counter_value>(out.data).value, 7);

    ASSERT_FALSE(d.remove({"users", 0, "name"}));
    EXPECT_EQ(d.get({"users", 0, "name"}, out).value(),
              static_cast<int>(crdt::errc::not_found));
}

}  // namespace
