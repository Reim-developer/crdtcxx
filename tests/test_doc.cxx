#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

namespace {

// Path helpers: k("a") = ["a"], k("a","b") = ["a","b"],
// at("items", 0) = ["items", 0].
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

crdt::value get(crdt::doc& d, const crdt::path& p) {
    crdt::value v;
    EXPECT_FALSE(d.get(p, v));
    return v;
}

}  // namespace

TEST(Doc, Scalars) {
    crdt::doc d(1);
    EXPECT_FALSE(d.put({}, "null", crdt::value{}));
    EXPECT_FALSE(d.put({}, "flag", crdt::value{true}));
    EXPECT_FALSE(d.put({}, "n", crdt::value{42}));
    EXPECT_FALSE(d.put({}, "pi", crdt::value{3.5}));
    EXPECT_FALSE(d.put({}, "s", crdt::value{"hello"}));
    EXPECT_EQ(get(d, k("null")), crdt::value{});
    EXPECT_EQ(get(d, k("flag")), crdt::value{true});
    EXPECT_EQ(get(d, k("n")), crdt::value{42});
    EXPECT_EQ(get(d, k("pi")), crdt::value{3.5});
    EXPECT_EQ(get(d, k("s")), crdt::value{"hello"});
    EXPECT_EQ(dump(d), "{\"flag\":true,\"n\":42,\"null\":null,\"pi\":3.5,\"s\":\"hello\"}");
}

TEST(Doc, NestedMapsAndLists) {
    crdt::doc d(1);
    EXPECT_FALSE(d.make_map({}, "server"));
    EXPECT_FALSE(d.put(k("server"), "host", crdt::value{"localhost"}));
    EXPECT_FALSE(d.put(k("server"), "port", crdt::value{8080}));
    EXPECT_FALSE(d.make_list(k("server"), "tags"));
    EXPECT_FALSE(d.insert(k("server", "tags"), 0, crdt::value{"a"}));
    EXPECT_FALSE(d.insert(k("server", "tags"), 1, crdt::value{"b"}));
    EXPECT_FALSE(d.insert(k("server", "tags"), 1, crdt::value{"c"}));
    const crdt::value expected{crdt::value::map{
        {"host", crdt::value{"localhost"}},
        {"port", crdt::value{8080}},
        {"tags", crdt::value{crdt::value::list{crdt::value{"a"}, crdt::value{"c"},
                                               crdt::value{"b"}}}}}};
    EXPECT_EQ(get(d, k("server")), expected);
    EXPECT_EQ(dump(d),
              "{\"server\":{\"host\":\"localhost\",\"port\":8080,\"tags\":[\"a\",\"c\",\"b\"]}}");
}

TEST(Doc, ListInsertOrder) {
    // Two inserts at index 0: the later op has the higher id, and RGA
    // orders siblings by id descending, so it comes first.
    crdt::doc d(1);
    EXPECT_FALSE(d.make_list({}, "items"));
    EXPECT_FALSE(d.insert(k("items"), 0, crdt::value{"b"}));
    EXPECT_FALSE(d.insert(k("items"), 0, crdt::value{"a"}));
    EXPECT_EQ(dump(d), "{\"items\":[\"a\",\"b\"]}");
    // Append, then insert in the middle.
    EXPECT_FALSE(d.insert(k("items"), 2, crdt::value{"d"}));
    EXPECT_FALSE(d.insert(k("items"), 2, crdt::value{"c"}));
    EXPECT_EQ(dump(d), "{\"items\":[\"a\",\"b\",\"c\",\"d\"]}");
}

TEST(Doc, TextAsListOfChars) {
    crdt::doc d(1);
    EXPECT_FALSE(d.make_list({}, "text"));
    for (std::size_t i = 0; i < 5; ++i) {
        const char c = "hello"[i];
        EXPECT_FALSE(d.insert(k("text"), i, crdt::value{std::string(1, c)}));
    }
    EXPECT_EQ(dump(d), "{\"text\":[\"h\",\"e\",\"l\",\"l\",\"o\"]}");
    EXPECT_FALSE(d.remove(at("text", 1)));  // remove 'e'
    EXPECT_EQ(dump(d), "{\"text\":[\"h\",\"l\",\"l\",\"o\"]}");
}

TEST(Doc, RemoveAndReput) {
    crdt::doc d(1);
    EXPECT_FALSE(d.put({}, "a", crdt::value{1}));
    EXPECT_FALSE(d.remove(k("a")));
    EXPECT_EQ(dump(d), "{}");
    crdt::value v;
    EXPECT_TRUE(d.get(k("a"), v));  // not_found
    // Re-put after remove wins: its op id is higher.
    EXPECT_FALSE(d.put({}, "a", crdt::value{2}));
    EXPECT_EQ(get(d, k("a")), crdt::value{2});
}

TEST(Doc, Counter) {
    crdt::doc d(1);
    EXPECT_FALSE(d.put_counter({}, "likes"));
    EXPECT_EQ(get(d, k("likes")), crdt::value::counter(0));
    EXPECT_FALSE(d.increment(k("likes"), 5));
    EXPECT_FALSE(d.increment(k("likes"), -2));
    EXPECT_FALSE(d.increment(k("likes"), 10));
    EXPECT_EQ(get(d, k("likes")), crdt::value::counter(13));
    // Counter inside a list.
    EXPECT_FALSE(d.make_list({}, "counts"));
    EXPECT_FALSE(d.insert_counter(k("counts"), 0));
    EXPECT_FALSE(d.increment(at("counts", 0), 7));
    EXPECT_EQ(get(d, at("counts", 0)), crdt::value::counter(7));
    EXPECT_EQ(dump(d), "{\"counts\":[counter(7)],\"likes\":counter(13)}");
}

TEST(Doc, Errors) {
    crdt::doc d(1);
    EXPECT_FALSE(d.make_list({}, "items"));
    EXPECT_FALSE(d.make_map({}, "m"));
    // put into a list / insert into a map.
    EXPECT_EQ(d.put(k("items"), "x", crdt::value{1}),
              crdt::make_error_code(crdt::errc::type_mismatch));
    EXPECT_EQ(d.insert(k("m"), 0, crdt::value{1}),
              crdt::make_error_code(crdt::errc::type_mismatch));
    // put/insert of a container value through the scalar ops.
    EXPECT_EQ(d.put({}, "x", crdt::value{crdt::value::map{}}),
              crdt::make_error_code(crdt::errc::invalid_argument));
    EXPECT_EQ(d.insert(k("items"), 0, crdt::value{crdt::value::list{}}),
              crdt::make_error_code(crdt::errc::invalid_argument));
    // Missing paths.
    crdt::value v;
    EXPECT_EQ(d.get(k("nope"), v), crdt::make_error_code(crdt::errc::not_found));
    EXPECT_EQ(d.remove(k("nope")), crdt::make_error_code(crdt::errc::not_found));
    EXPECT_EQ(d.put(k("nope"), "x", crdt::value{1}),
              crdt::make_error_code(crdt::errc::not_found));
    // Remove the root.
    EXPECT_EQ(d.remove(crdt::path{}),
              crdt::make_error_code(crdt::errc::invalid_argument));
    // Insert out of range.
    EXPECT_EQ(d.insert(k("items"), 1, crdt::value{1}),
              crdt::make_error_code(crdt::errc::invalid_argument));
    // Increment a scalar.
    EXPECT_FALSE(d.put({}, "n", crdt::value{1}));
    EXPECT_EQ(d.increment(k("n"), 1),
              crdt::make_error_code(crdt::errc::type_mismatch));
    // Descend into a scalar.
    EXPECT_EQ(d.put(k("n"), "x", crdt::value{1}),
              crdt::make_error_code(crdt::errc::type_mismatch));
}

TEST(Doc, DumpIsDeterministic) {
    crdt::doc a(1), b(1);
    for (crdt::doc* d : {&a, &b}) {
        EXPECT_FALSE(d->put({}, "x", crdt::value{1}));
        EXPECT_FALSE(d->make_list({}, "l"));
        EXPECT_FALSE(d->insert(k("l"), 0, crdt::value{"s"}));
        EXPECT_FALSE(d->put_counter({}, "c"));
        EXPECT_FALSE(d->increment(k("c"), 3));
    }
    EXPECT_EQ(dump(a), dump(b));
    EXPECT_EQ(dump(a), "{\"c\":counter(3),\"l\":[\"s\"],\"x\":1}");
}
