// Patches API tests: visible-effect patches for local and remote
// changes, plus the mirror property — applying the drained patches
// to a pre-change snapshot reproduces the document's visible state
// exactly, over random op sequences, out-of-order delivery, and
// duplicates.
#include "crdtcxx/crdtcxx.hxx"
#include "utf8.hxx"

#include <gtest/gtest.h>

#include <algorithm>
#include <limits>
#include <random>


namespace {

crdt::path k(const char* key) { return {crdt::path_segment::key_of(key)}; }
crdt::path at(const char* key, std::size_t i) {
    return {crdt::path_segment::key_of(key), crdt::path_segment::index_of(i)};
}

std::int64_t sat_add(std::int64_t a, std::int64_t b) {
    const std::int64_t max = (std::numeric_limits<std::int64_t>::max)();
    const std::int64_t min = (std::numeric_limits<std::int64_t>::min)();
    if (b > 0 && a > max - b) return max;
    if (b < 0 && a < min - b) return min;
    return a + b;
}

// Navigate a value tree by path. Returns nullptr when the path does
// not resolve (missing key, index out of range, wrong node kind).
crdt::value* navigate(crdt::value& root, const crdt::path& p) {
    crdt::value* cur = &root;
    for (const auto& seg : p) {
        if (!seg.is_index) {
            if (cur->type() != crdt::value::kind::map) return nullptr;
            auto& m = std::get<crdt::value::map>(cur->data);
            auto it = m.find(seg.key);
            if (it == m.end()) return nullptr;
            cur = &it->second;
        } else {
            if (cur->type() != crdt::value::kind::list) return nullptr;
            auto& l = std::get<crdt::value::list>(cur->data);
            if (seg.index >= l.size()) return nullptr;
            cur = &l[seg.index];
        }
    }
    return cur;
}

// Apply one patch to a value-tree mirror. False means the patch does
// not apply — the patch stream itself is wrong.
bool apply_patch(crdt::value& root, const crdt::patch& p) {
    using kind = crdt::patch_kind;
    if (p.target.empty()) return false;
    if (p.kind == kind::counter_inc) {
        crdt::value* v = navigate(root, p.target);
        if (v == nullptr || v->type() != crdt::value::kind::counter)
            return false;
        auto& c = std::get<crdt::counter_value>(v->data);
        c.value = sat_add(c.value, p.delta);
        return true;
    }
    if (p.kind == kind::move) {
        // The target is the list itself: take the element at
        // from_index out and put it back at to_index.
        crdt::value* v = navigate(root, p.target);
        if (v == nullptr || v->type() != crdt::value::kind::list)
            return false;
        auto& l = std::get<crdt::value::list>(v->data);
        if (p.from_index >= l.size() || p.to_index >= l.size())
            return false;
        crdt::value moved = std::move(l[p.from_index]);
        l.erase(l.begin() + static_cast<std::ptrdiff_t>(p.from_index));
        l.insert(l.begin() + static_cast<std::ptrdiff_t>(p.to_index),
                 std::move(moved));
        return true;
    }
    const crdt::path parent_path(p.target.begin(), p.target.end() - 1);
    crdt::value* parent = navigate(root, parent_path);
    if (parent == nullptr) return false;
    const auto& last = p.target.back();
    switch (p.kind) {
        case kind::put:
        case kind::make_map:
        case kind::make_list:
        case kind::make_counter:
        case kind::make_text: {
            if (last.is_index) {
                // A container created inside a list: a NEW element
                // appears at this index (same as insert, but the
                // value is an empty container / counter(0)).
                if (parent->type() != crdt::value::kind::list) return false;
                auto& l = std::get<crdt::value::list>(parent->data);
                if (last.index > l.size()) return false;
                l.insert(l.begin() +
                             static_cast<std::ptrdiff_t>(last.index),
                         p.new_value);
            } else {
                if (parent->type() != crdt::value::kind::map) return false;
                std::get<crdt::value::map>(parent->data)[last.key] =
                    p.new_value;
            }
            return true;
        }
        case kind::insert: {
            if (last.is_index == false ||
                parent->type() != crdt::value::kind::list)
                return false;
            auto& l = std::get<crdt::value::list>(parent->data);
            if (last.index > l.size()) return false;
            l.insert(l.begin() + static_cast<std::ptrdiff_t>(last.index),
                     p.new_value);
            return true;
        }
        case kind::remove: {
            if (last.is_index) {
                if (parent->type() != crdt::value::kind::list) return false;
                auto& l = std::get<crdt::value::list>(parent->data);
                if (last.index >= l.size()) return false;
                l.erase(l.begin() + static_cast<std::ptrdiff_t>(last.index));
            } else {
                if (parent->type() != crdt::value::kind::map) return false;
                auto& m = std::get<crdt::value::map>(parent->data);
                if (m.erase(last.key) == 0) return false;
            }
            return true;
        }
        case kind::text_insert: {
            // The parent is the text node itself, read as a plain
            // string; the run goes in at the code-point index.
            if (last.is_index == false ||
                parent->type() != crdt::value::kind::string)
                return false;
            auto& s = std::get<std::string>(parent->data);
            if (last.index > crdt_test::utf8_count(s)) return false;
            if (p.new_value.type() != crdt::value::kind::string)
                return false;
            crdt_test::utf8_insert(
                s, last.index,
                std::get<std::string>(p.new_value.data));
            return true;
        }
        case kind::text_delete: {
            if (last.is_index == false ||
                parent->type() != crdt::value::kind::string)
                return false;
            auto& s = std::get<std::string>(parent->data);
            if (last.index > crdt_test::utf8_count(s)) return false;
            crdt_test::utf8_erase(s, last.index, p.length);
            return true;
        }
        case kind::counter_inc:
        case kind::move:
            return false;  // handled above
    }
    return false;
}

std::string quote_string(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else out += c;
    }
    return out + "\"";
}

// Canonical text form of a value, mirroring the doc's dump() format,
// for readable failure output.
std::string canonical(const crdt::value& v) {
    switch (v.type()) {
        case crdt::value::kind::null: return "null";
        case crdt::value::kind::boolean:
            return std::get<bool>(v.data) ? "true" : "false";
        case crdt::value::kind::integer:
            return std::to_string(std::get<std::int64_t>(v.data));
        case crdt::value::kind::real:
            return std::to_string(std::get<double>(v.data));
        case crdt::value::kind::string:
            return quote_string(std::get<std::string>(v.data));
        case crdt::value::kind::counter:
            return "counter(" +
                   std::to_string(std::get<crdt::counter_value>(v.data).value) +
                   ")";
        case crdt::value::kind::map: {
            std::string out = "{";
            bool first = true;
            for (const auto& [k, val] : std::get<crdt::value::map>(v.data)) {
                if (!first) out += ",";
                first = false;
                out += quote_string(k);
                out += ":";
                out += canonical(val);
            }
            return out + "}";
        }
        case crdt::value::kind::list: {
            std::string out = "[";
            bool first = true;
            for (const crdt::value& item :
                 std::get<crdt::value::list>(v.data)) {
                if (!first) out += ",";
                first = false;
                out += canonical(item);
            }
            return out + "]";
        }
    }
    return "null";
}

// Drain a doc's patches, apply them to the mirror, and check the
// mirror equals the doc's visible state. The mirror must start as
// the doc's state before the drained batch.
void drain_check(crdt::doc& d, crdt::value& mirror, const char* ctx) {
    std::vector<crdt::patch> patches;
    ASSERT_FALSE(d.take_patches(patches)) << ctx;
    for (const auto& p : patches) {
        ASSERT_TRUE(apply_patch(mirror, p))
            << ctx << " kind=" << static_cast<int>(p.kind);
    }
    crdt::value current;
    ASSERT_FALSE(d.get({}, current)) << ctx;
    std::string dump;
    ASSERT_FALSE(d.dump(dump)) << ctx;
    EXPECT_EQ(mirror, current)
        << ctx << " mirror=" << canonical(mirror) << " doc=" << dump;
}

std::vector<crdt::patch> drain(crdt::doc& d) {
    std::vector<crdt::patch> patches;
    EXPECT_FALSE(d.take_patches(patches));
    return patches;
}

}  // namespace

TEST(Patches, LocalPut) {
    crdt::doc d(1);
    ASSERT_FALSE(d.put({}, "title", crdt::value{"Shopping"}));
    std::vector<crdt::patch> patches = drain(d);
    ASSERT_EQ(patches.size(), 1u);
    EXPECT_EQ(patches[0].kind, crdt::patch_kind::put);
    EXPECT_EQ(patches[0].target, k("title"));
    EXPECT_EQ(patches[0].new_value, crdt::value{"Shopping"});
    // A second drain with no intervening change is empty.
    EXPECT_TRUE(drain(d).empty());
}

TEST(Patches, LocalPutSameValueIsSilent) {
    crdt::doc d(1);
    ASSERT_FALSE(d.put({}, "n", crdt::value{std::int64_t{7}}));
    EXPECT_EQ(drain(d).size(), 1u);
    // Same scalar again: the op wins the LWW race, but the visible
    // tree is unchanged, so there is no patch.
    ASSERT_FALSE(d.put({}, "n", crdt::value{std::int64_t{7}}));
    EXPECT_TRUE(drain(d).empty());
    ASSERT_FALSE(d.put({}, "n", crdt::value{std::int64_t{8}}));
    ASSERT_EQ(drain(d).size(), 1u);
}

TEST(Patches, LocalInsertIndices) {
    crdt::doc d(1);
    ASSERT_FALSE(d.make_list({}, "lines"));
    EXPECT_EQ(drain(d).size(), 1u);  // make_list patch
    ASSERT_FALSE(d.insert(k("lines"), 0, crdt::value{"a"}));
    ASSERT_FALSE(d.insert(k("lines"), 1, crdt::value{"b"}));
    ASSERT_FALSE(d.insert(k("lines"), 0, crdt::value{"head"}));
    ASSERT_FALSE(d.insert(k("lines"), 2, crdt::value{"mid"}));
    std::vector<crdt::patch> patches = drain(d);
    ASSERT_EQ(patches.size(), 4u);
    EXPECT_EQ(patches[0].target, at("lines", 0));
    EXPECT_EQ(patches[0].new_value, crdt::value{"a"});
    EXPECT_EQ(patches[1].target, at("lines", 1));
    EXPECT_EQ(patches[2].target, at("lines", 0));
    EXPECT_EQ(patches[2].new_value, crdt::value{"head"});
    EXPECT_EQ(patches[3].target, at("lines", 2));
    EXPECT_EQ(patches[3].new_value, crdt::value{"mid"});
}

TEST(Patches, LocalRemove) {
    crdt::doc d(1);
    ASSERT_FALSE(d.put({}, "a", crdt::value{std::int64_t{1}}));
    ASSERT_FALSE(d.make_list({}, "l"));
    ASSERT_FALSE(d.insert(k("l"), 0, crdt::value{"x"}));
    EXPECT_EQ(drain(d).size(), 3u);
    ASSERT_FALSE(d.remove(k("a")));
    std::vector<crdt::patch> patches = drain(d);
    ASSERT_EQ(patches.size(), 1u);
    EXPECT_EQ(patches[0].kind, crdt::patch_kind::remove);
    EXPECT_EQ(patches[0].target, k("a"));
    ASSERT_FALSE(d.remove(at("l", 0)));
    patches = drain(d);
    ASSERT_EQ(patches.size(), 1u);
    EXPECT_EQ(patches[0].kind, crdt::patch_kind::remove);
    EXPECT_EQ(patches[0].target, at("l", 0));
    // Removing again fails (already gone) and reports nothing.
    EXPECT_TRUE(d.remove(k("a")));
    EXPECT_TRUE(drain(d).empty());
}

TEST(Patches, LocalCounter) {
    crdt::doc d(1);
    ASSERT_FALSE(d.put_counter({}, "views"));
    std::vector<crdt::patch> patches = drain(d);
    ASSERT_EQ(patches.size(), 1u);
    EXPECT_EQ(patches[0].kind, crdt::patch_kind::make_counter);
    EXPECT_EQ(patches[0].target, k("views"));
    EXPECT_EQ(patches[0].new_value, crdt::value::counter(0));
    ASSERT_FALSE(d.increment(k("views"), 5));
    ASSERT_FALSE(d.increment(k("views"), -3));
    patches = drain(d);
    ASSERT_EQ(patches.size(), 2u);
    EXPECT_EQ(patches[0].kind, crdt::patch_kind::counter_inc);
    EXPECT_EQ(patches[0].target, k("views"));
    EXPECT_EQ(patches[0].delta, 5);
    EXPECT_EQ(patches[1].delta, -3);
}

TEST(Patches, CounterClampIsSilent) {
    crdt::doc d(1);
    ASSERT_FALSE(d.put_counter({}, "c"));
    ASSERT_FALSE(d.increment(k("c"),
                             (std::numeric_limits<std::int64_t>::max)()));
    EXPECT_EQ(drain(d).size(), 2u);  // make_counter + one inc
    // The counter is already at INT64_MAX; another +5 changes
    // nothing visible (the total saturates), so no patch.
    ASSERT_FALSE(d.increment(k("c"), 5));
    EXPECT_TRUE(drain(d).empty());
    crdt::value v;
    ASSERT_FALSE(d.get(k("c"), v));
    EXPECT_EQ(std::get<crdt::counter_value>(v.data).value,
              (std::numeric_limits<std::int64_t>::max)());
}

TEST(Patches, RemoteLosingPutIsSilent) {
    crdt::doc a(1), b(2);
    ASSERT_FALSE(a.put({}, "k", crdt::value{"from-a"}));
    ASSERT_FALSE(b.put({}, "k", crdt::value{"from-b"}));
    EXPECT_EQ(drain(a).size(), 1u);  // local puts, drained first
    EXPECT_EQ(drain(b).size(), 1u);
    std::vector<std::uint8_t> a_bytes, b_bytes;
    ASSERT_FALSE(a.save(a_bytes));
    ASSERT_FALSE(b.save(b_bytes));
    // b's op (lamport 1, actor 2) beats a's (lamport 1, actor 1):
    // a changes, b does not.
    ASSERT_FALSE(a.load(b_bytes));
    std::vector<crdt::patch> patches = drain(a);
    ASSERT_EQ(patches.size(), 1u);
    EXPECT_EQ(patches[0].kind, crdt::patch_kind::put);
    EXPECT_EQ(patches[0].new_value, crdt::value{"from-b"});
    ASSERT_FALSE(b.load(a_bytes));
    EXPECT_TRUE(drain(b).empty());
}

TEST(Patches, DuplicateLoadIsSilent) {
    crdt::doc a(1), b(2);
    ASSERT_FALSE(a.put({}, "k", crdt::value{std::int64_t{1}}));
    ASSERT_FALSE(a.make_list({}, "l"));
    ASSERT_FALSE(a.insert(k("l"), 0, crdt::value{"x"}));
    std::vector<std::uint8_t> bytes;
    ASSERT_FALSE(a.save(bytes));
    ASSERT_FALSE(b.load(bytes));
    EXPECT_EQ(drain(b).size(), 3u);
    ASSERT_FALSE(b.load(bytes));
    EXPECT_TRUE(drain(b).empty());
}

TEST(Patches, NestedPaths) {
    crdt::doc d(1);
    ASSERT_FALSE(d.make_map({}, "outer"));
    ASSERT_FALSE(d.make_list(k("outer"), "inner"));
    const crdt::path inner = {crdt::path_segment::key_of("outer"),
                              crdt::path_segment::key_of("inner")};
    ASSERT_FALSE(d.insert(inner, 0, crdt::value{"deep"}));
    // The insert targets the list at ["outer", "inner"]; the element
    // lands at index 0, so the patch target is ["outer", "inner", 0].
    std::vector<crdt::patch> patches = drain(d);
    ASSERT_EQ(patches.size(), 3u);
    EXPECT_EQ(patches[0].kind, crdt::patch_kind::make_map);
    EXPECT_EQ(patches[0].target, k("outer"));
    EXPECT_EQ(patches[1].kind, crdt::patch_kind::make_list);
    EXPECT_EQ(patches[1].target, inner);
    EXPECT_EQ(patches[2].kind, crdt::patch_kind::insert);
    EXPECT_EQ(patches[2].target,
              (crdt::path{crdt::path_segment::key_of("outer"),
                          crdt::path_segment::key_of("inner"),
                          crdt::path_segment::index_of(0)}));
    EXPECT_EQ(patches[2].new_value, crdt::value{"deep"});
}

TEST(Patches, SubtreeRemoveIsOnePatch) {
    crdt::doc d(1);
    ASSERT_FALSE(d.make_map({}, "sub"));
    ASSERT_FALSE(d.put(k("sub"), "x", crdt::value{std::int64_t{1}}));
    ASSERT_FALSE(d.put(k("sub"), "y", crdt::value{std::int64_t{2}}));
    ASSERT_FALSE(d.make_list(k("sub"), "items"));
    ASSERT_FALSE(d.insert((crdt::path{crdt::path_segment::key_of("sub"),
                                      crdt::path_segment::key_of("items")}),
                          0, crdt::value{"z"}));
    EXPECT_EQ(drain(d).size(), 5u);
    ASSERT_FALSE(d.remove(k("sub")));
    std::vector<crdt::patch> patches = drain(d);
    ASSERT_EQ(patches.size(), 1u);
    EXPECT_EQ(patches[0].kind, crdt::patch_kind::remove);
    EXPECT_EQ(patches[0].target, k("sub"));
}

TEST(Patches, PendingOpPatchesOnRetry) {
    crdt::doc a(1), b(2);
    ASSERT_FALSE(a.make_list({}, "l"));   // lamport 1
    ASSERT_FALSE(a.insert(k("l"), 0, crdt::value{"x"}));  // lamport 2
    // Slice with only the insert (lamport > 1): its parent list is
    // missing on b, so it buffers and reports nothing.
    std::vector<std::uint8_t> only_insert;
    ASSERT_FALSE(a.save_incremental({{1, {1, 0}}}, only_insert));
    ASSERT_FALSE(b.load(only_insert));
    EXPECT_EQ(b.pending_count(), 1u);
    EXPECT_TRUE(drain(b).empty());
    // Now the full log: the list arrives, the pending insert retries
    // and both patches appear, in apply order.
    std::vector<std::uint8_t> full;
    ASSERT_FALSE(a.save(full));
    ASSERT_FALSE(b.load(full));
    EXPECT_EQ(b.pending_count(), 0u);
    std::vector<crdt::patch> patches = drain(b);
    ASSERT_EQ(patches.size(), 2u);
    EXPECT_EQ(patches[0].kind, crdt::patch_kind::make_list);
    EXPECT_EQ(patches[1].kind, crdt::patch_kind::insert);
    EXPECT_EQ(patches[1].new_value, crdt::value{"x"});
}

TEST(Patches, OrphanInsertIsSilent) {
    // a builds a list at "a" and inserts into it; b builds a
    // DIFFERENT list at "a" with a winning op id. d loads b's list
    // first (it wins), then a's insert: the insert applies to a's
    // orphaned list node, which is not in the visible tree, so it
    // must produce no patch.
    crdt::doc a(1), b(2), d(9);
    ASSERT_FALSE(a.make_list({}, "a"));
    ASSERT_FALSE(a.insert(k("a"), 0, crdt::value{"from-a"}));
    ASSERT_FALSE(b.make_list({}, "a"));
    std::vector<std::uint8_t> b_bytes, a_bytes;
    ASSERT_FALSE(b.save(b_bytes));
    ASSERT_FALSE(a.save(a_bytes));
    ASSERT_FALSE(d.load(b_bytes));
    EXPECT_EQ(drain(d).size(), 1u);  // b's make_list
    ASSERT_FALSE(d.load(a_bytes));
    // a's make_list loses (no patch); a's insert targets the
    // orphaned list (no patch either).
    EXPECT_TRUE(drain(d).empty());
    crdt::value v;
    ASSERT_FALSE(d.get({}, v));
    EXPECT_EQ(std::get<crdt::value::list>(
                  std::get<crdt::value::map>(v.data).at("a").data)
                  .size(),
              0u);
}

TEST(Patches, DeepPathSpillsInlineBuffer) {
    // 10 nested maps: deeper than the old 8-segment inline buffer,
    // so the deep-path handling is exercised.
    crdt::doc d(1);
    crdt::path p;
    for (int i = 0; i < 10; ++i) {
        const std::string key = "m" + std::to_string(i);
        ASSERT_FALSE(d.make_map(p, key));
        p.push_back(crdt::path_segment::key_of(key));
    }
    ASSERT_FALSE(d.put(p, "leaf", crdt::value{std::int64_t{42}}));
    std::vector<crdt::patch> patches = drain(d);
    ASSERT_EQ(patches.size(), 11u);
    const auto& last = patches.back();
    EXPECT_EQ(last.kind, crdt::patch_kind::put);
    EXPECT_EQ(last.target.size(), 11u);
    EXPECT_EQ(last.target.back(), crdt::path_segment::key_of("leaf"));
    EXPECT_EQ(last.new_value, crdt::value{std::int64_t{42}});
}

TEST(Patches, LongAndSpecialKeys) {
    crdt::doc d(1);
    const std::string long_key(40, 'k');  // heap string, past SSO
    ASSERT_FALSE(d.put({}, long_key, crdt::value{"v"}));
    const std::string weird = std::string("a\0b\n", 4);
    ASSERT_FALSE(d.put({}, weird, crdt::value{std::int64_t{3}}));
    std::vector<crdt::patch> patches = drain(d);
    ASSERT_EQ(patches.size(), 2u);
    EXPECT_EQ(patches[0].target, (crdt::path{
                      crdt::path_segment::key_of(long_key)}));
    EXPECT_EQ(patches[1].target, (crdt::path{
                      crdt::path_segment::key_of(weird)}));
}

TEST(Patches, SecondDrainReturnsNewPatches) {
    // Regression: the patch queue keeps its blocks across a drain
    // (like vector::clear keeps capacity). A second drain must
    // return the patches recorded after the first drain, not the
    // stale ones from before it.
    crdt::doc d(1);
    ASSERT_FALSE(d.put({}, "a", crdt::value{std::int64_t{1}}));
    std::vector<crdt::patch> first = drain(d);
    ASSERT_EQ(first.size(), 1u);
    EXPECT_EQ(first[0].target, k("a"));
    ASSERT_FALSE(d.put({}, "b", crdt::value{std::int64_t{2}}));
    ASSERT_FALSE(d.put({}, "c", crdt::value{std::int64_t{3}}));
    std::vector<crdt::patch> second = drain(d);
    ASSERT_EQ(second.size(), 2u);
    EXPECT_EQ(second[0].target, k("b"));
    EXPECT_EQ(second[1].target, k("c"));
    EXPECT_TRUE(drain(d).empty());
}

TEST(Patches, PatchPathSurvivesAncestorReplace) {
    // A patch's path is reconstructed from the op log at drain
    // time, so it still carries the path the change had when it
    // applied — even when a later op has since replaced an
    // ancestor. Here the put at /a/b/c is recorded, then a winning
    // concurrent put replaces /a/b; the drain must still report
    // /a/b/c for the first patch.
    crdt::doc a(1), b(2);
    ASSERT_FALSE(a.make_map({}, "a"));
    ASSERT_FALSE(a.make_map(k("a"), "b"));
    const crdt::path ab = {crdt::path_segment::key_of("a"),
                           crdt::path_segment::key_of("b")};
    const crdt::path abc = {crdt::path_segment::key_of("a"),
                            crdt::path_segment::key_of("b"),
                            crdt::path_segment::key_of("c")};
    ASSERT_FALSE(a.put(ab, "c", crdt::value{std::int64_t{1}}));
    // b learns a's tree, then replaces /a/b with its own map: b's
    // op has a higher Lamport timestamp, so it wins the LWW race
    // and orphans a's /a/b subtree.
    std::vector<std::uint8_t> bytes;
    ASSERT_FALSE(a.save(bytes));
    ASSERT_FALSE(b.load(bytes));
    ASSERT_FALSE(b.make_map(k("a"), "b"));
    ASSERT_FALSE(b.save(bytes));
    ASSERT_FALSE(a.load(bytes));
    // a's /a/b is now b's empty map.
    crdt::value current;
    ASSERT_FALSE(a.get({}, current));
    EXPECT_EQ(current, (crdt::value{crdt::value::map{
                     {"a", crdt::value{crdt::value::map{
                              {"b", crdt::value{crdt::value::map{}}}}}}}}));
    std::vector<crdt::patch> patches = drain(a);
    ASSERT_EQ(patches.size(), 4u);
    EXPECT_EQ(patches[2].kind, crdt::patch_kind::put);
    EXPECT_EQ(patches[2].target, abc);
    EXPECT_EQ(patches[2].new_value, crdt::value{std::int64_t{1}});
    EXPECT_EQ(patches[3].kind, crdt::patch_kind::make_map);
    EXPECT_EQ(patches[3].target, ab);
}

namespace {

// Random-op generator in the style of test_convergence.cxx: drives
// the public API only, from a fresh snapshot, so any error is a bug.
struct slots {
    std::vector<crdt::path> maps;
    std::vector<crdt::path> lists;
    std::vector<crdt::path> counters;
    std::vector<crdt::path> removable;
    // Paths whose value is a string: text nodes AND plain string
    // scalars. Text ops on a scalar fail with type_mismatch, which
    // the generator treats as "not a text node, skip".
    std::vector<crdt::path> strings;
};

void collect(const crdt::value& v, const crdt::path& p, slots& s) {
    switch (v.type()) {
        case crdt::value::kind::map: {
            s.maps.push_back(p);
            for (const auto& [k, child] : std::get<crdt::value::map>(v.data)) {
                crdt::path child_path = p;
                child_path.push_back(crdt::path_segment::key_of(k));
                s.removable.push_back(child_path);
                collect(child, child_path, s);
            }
            break;
        }
        case crdt::value::kind::list: {
            s.lists.push_back(p);
            const auto& l = std::get<crdt::value::list>(v.data);
            for (std::size_t i = 0; i < l.size(); ++i) {
                crdt::path child_path = p;
                child_path.push_back(crdt::path_segment::index_of(i));
                s.removable.push_back(child_path);
                collect(l[i], child_path, s);
            }
            break;
        }
        case crdt::value::kind::counter:
            s.counters.push_back(p);
            break;
        case crdt::value::kind::string:
            s.strings.push_back(p);
            break;
        default:
            break;
    }
}

std::size_t pick(std::mt19937_64& rng, std::size_t n) {
    return static_cast<std::size_t>(rng() % n);
}

crdt::value random_scalar(std::mt19937_64& rng) {
    switch (rng() % 6) {
        case 0: return crdt::value{};
        case 1: return crdt::value{rng() % 2 == 0};
        case 2:
            return crdt::value{
                static_cast<std::int64_t>(rng() % 11) - 5};  // -5..5
        case 3: {
            static const double k_reals[] = {0.5, 1.5, -2.25, 3.75};
            return crdt::value{k_reals[rng() % 4]};
        }
        case 4: {
            static const char* k_strs[] = {"a", "b", "c", "key", "x"};
            return crdt::value{k_strs[rng() % 5]};
        }
        default:
            return crdt::value{static_cast<std::int64_t>(rng() % 100)};
    }
}

const char* random_key(std::mt19937_64& rng) {
    static const char* k_keys[] = {"a", "b", "c", "k", "n", "x", "y"};
    return k_keys[rng() % 7];
}

const char* random_text_run(std::mt19937_64& rng) {
    // Multi-byte runs exercise code-point indexing in the mirror:
    // Vietnamese diacritics (1 code point each, 2-3 bytes) and emoji
    // (1 code point, 4 bytes) must never be split by an index.
    static const char* k_runs[] = {"a", "xy", "hello", "Tiếng", "😀",
                                   "a😀b", "Việt 😀!", "zz", ""};
    return k_runs[rng() % 9];
}

// The current string at a collected path (text node or scalar).
std::string string_at(crdt::doc& d, const crdt::path& p) {
    crdt::value v;
    EXPECT_FALSE(d.get(p, v));
    EXPECT_EQ(v.type(), crdt::value::kind::string);
    return std::get<std::string>(v.data);
}

void do_random_tx(crdt::doc& d, std::mt19937_64& rng) {
    // Stage 2-4 random mutations into a transaction and commit it
    // as one group. Staging failures are expected — a staged op may
    // invalidate a later staged op's target (the slots were
    // collected from the doc before the transaction, and the scratch
    // moves under them) — and are skipped, not asserted; the op
    // simply does not join the transaction. The commit itself must
    // succeed: the staged intents were validated against the
    // scratch, and nothing mutates the doc between staging and
    // commit. This is the transaction extension of the mirror
    // property: concurrent transactions, transactions interleaved
    // with single ops, and groups split across the shuffled slices
    // in the sync phase.
    crdt::value root;
    ASSERT_FALSE(d.get({}, root));
    slots s;
    collect(root, {}, s);
    auto tx = d.begin_transaction();
    std::error_code poison;
    const int count = 2 + static_cast<int>(rng() % 3);  // 2..4
    for (int i = 0; i < count; ++i) {
        const int action = static_cast<int>(rng() % 8);
        std::error_code ec;
        switch (action) {
            case 0:
            case 1: {
                const crdt::path& parent = s.maps[pick(rng, s.maps.size())];
                ec = tx.put(parent, random_key(rng), random_scalar(rng));
                break;
            }
            case 2: {
                const crdt::path& parent = s.maps[pick(rng, s.maps.size())];
                const int which = static_cast<int>(rng() % 3);
                if (which == 0) ec = tx.make_map(parent, random_key(rng));
                else if (which == 1) ec = tx.make_list(parent, random_key(rng));
                else ec = tx.put_counter(parent, random_key(rng));
                break;
            }
            case 3: {
                if (s.lists.empty()) {
                    ec = tx.put({}, random_key(rng), random_scalar(rng));
                    break;
                }
                const crdt::path& parent = s.lists[pick(rng, s.lists.size())];
                crdt::value list_v;
                if (d.get(parent, list_v)) break;  // parent gone: skip
                const std::size_t size =
                    std::get<crdt::value::list>(list_v.data).size();
                ec = tx.insert(parent, pick(rng, size + 1),
                               random_scalar(rng));
                break;
            }
            case 4: {
                if (s.counters.empty()) {
                    ec = tx.put_counter({}, random_key(rng));
                    break;
                }
                ec = tx.increment(s.counters[pick(rng, s.counters.size())],
                                  static_cast<std::int64_t>(rng() % 7) - 3);
                break;
            }
            case 5: {
                if (s.removable.empty()) {
                    ec = tx.put({}, random_key(rng), random_scalar(rng));
                    break;
                }
                ec = tx.remove(s.removable[pick(rng, s.removable.size())]);
                break;
            }
            case 6: {
                // Type into a text node (or create one). On a plain
                // scalar this is a type error — it poisons the
                // transaction (handled below).
                if (s.strings.empty()) {
                    const crdt::path& parent =
                        s.maps[pick(rng, s.maps.size())];
                    ec = tx.make_text(parent, random_key(rng));
                    break;
                }
                const crdt::path& target =
                    s.strings[pick(rng, s.strings.size())];
                const std::string cur = string_at(d, target);
                const std::size_t nchars = crdt_test::utf8_count(cur);
                ec = tx.insert_text(target, pick(rng, nchars + 1),
                                    random_text_run(rng));
                break;
            }
            default: {
                if (s.strings.empty()) {
                    const crdt::path& parent =
                        s.maps[pick(rng, s.maps.size())];
                    ec = tx.make_text(parent, random_key(rng));
                    break;
                }
                const crdt::path& target =
                    s.strings[pick(rng, s.strings.size())];
                const std::string cur = string_at(d, target);
                const std::size_t nchars = crdt_test::utf8_count(cur);
                const std::size_t at = pick(rng, nchars + 1);
                ec = tx.delete_text(target, at,
                                    pick(rng, nchars - at + 1));
                break;
            }
        }
        // A staging failure poisons the transaction: the
        // rest stage nothing and commit applies nothing.
        if (!poison && ec) poison = ec;
    }
    const std::error_code cec = tx.commit();
    if (poison) {
        EXPECT_EQ(cec, poison);
    } else {
        ASSERT_FALSE(cec);
    }
}

void do_random_op(crdt::doc& d, std::mt19937_64& rng) {
    crdt::value root;
    ASSERT_FALSE(d.get({}, root));
    slots s;
    collect(root, {}, s);
    const int action = static_cast<int>(rng() % 14);
    std::error_code ec;
    switch (action) {
        case 0:
        case 1:
        case 2: {
            const crdt::path& parent = s.maps[pick(rng, s.maps.size())];
            ec = d.put(parent, random_key(rng), random_scalar(rng));
            break;
        }
        case 3:
        case 4: {
            if (s.lists.empty()) {
                ec = d.put({}, random_key(rng), random_scalar(rng));
                break;
            }
            const crdt::path& parent = s.lists[pick(rng, s.lists.size())];
            crdt::value list_v;
            ASSERT_FALSE(d.get(parent, list_v));
            const std::size_t size = std::get<crdt::value::list>(list_v.data).size();
            ec = d.insert(parent, pick(rng, size + 1), random_scalar(rng));
            break;
        }
        case 5: {
            if (s.removable.empty()) {
                ec = d.put({}, random_key(rng), random_scalar(rng));
                break;
            }
            ec = d.remove(s.removable[pick(rng, s.removable.size())]);
            break;
        }
        case 6: {
            if (s.counters.empty()) {
                ec = d.put_counter({}, random_key(rng));
                break;
            }
            ec = d.increment(s.counters[pick(rng, s.counters.size())],
                             static_cast<std::int64_t>(rng() % 7) - 3);
            break;
        }
        case 7: {
            const crdt::path& parent = s.maps[pick(rng, s.maps.size())];
            ec = rng() % 2 == 0 ? d.make_map(parent, random_key(rng))
                                : d.make_list(parent, random_key(rng));
            break;
        }
        case 8: {
            if (!s.lists.empty() && rng() % 2 == 0) {
                const crdt::path& parent = s.lists[pick(rng, s.lists.size())];
                crdt::value list_v;
                ASSERT_FALSE(d.get(parent, list_v));
                const std::size_t size =
                    std::get<crdt::value::list>(list_v.data).size();
                ec = d.insert_counter(parent, pick(rng, size + 1));
            } else {
                const crdt::path& parent = s.maps[pick(rng, s.maps.size())];
                ec = d.put_counter(parent, random_key(rng));
            }
            break;
        }
        case 9: {
            // A transaction: 2-4 staged mutations, committed as one
            // group (see do_random_tx).
            do_random_tx(d, rng);
            return;
        }
        case 10: {
            // Create a text node in a random map.
            const crdt::path& parent = s.maps[pick(rng, s.maps.size())];
            ec = d.make_text(parent, random_key(rng));
            break;
        }
        case 11: {
            // Create a text node inside a random list (or a map if
            // there is no list yet).
            if (s.lists.empty()) {
                const crdt::path& parent =
                    s.maps[pick(rng, s.maps.size())];
                ec = d.make_text(parent, random_key(rng));
                break;
            }
            const crdt::path& parent = s.lists[pick(rng, s.lists.size())];
            crdt::value list_v;
            ASSERT_FALSE(d.get(parent, list_v));
            const std::size_t size =
                std::get<crdt::value::list>(list_v.data).size();
            ec = d.make_text_at(parent, pick(rng, size + 1));
            break;
        }
        case 12: {
            // Type a run into a random string path. On a plain
            // scalar this is a type error — skip, the path is not
            // a text node.
            if (s.strings.empty()) {
                const crdt::path& parent =
                    s.maps[pick(rng, s.maps.size())];
                ec = d.make_text(parent, random_key(rng));
                break;
            }
            const crdt::path& target =
                s.strings[pick(rng, s.strings.size())];
            const std::string cur = string_at(d, target);
            const std::size_t count = crdt_test::utf8_count(cur);
            ec = d.insert_text(target, pick(rng, count + 1),
                               random_text_run(rng));
            if (ec == crdt::make_error_code(crdt::errc::type_mismatch))
                return;  // plain scalar, not a text node
            break;
        }
        case 13: {
            // Delete a range of a random string path (whole,
            // partial, or empty — all legal). Same skip rule as 12.
            if (s.strings.empty()) {
                const crdt::path& parent =
                    s.maps[pick(rng, s.maps.size())];
                ec = d.make_text(parent, random_key(rng));
                break;
            }
            const crdt::path& target =
                s.strings[pick(rng, s.strings.size())];
            const std::string cur = string_at(d, target);
            const std::size_t count = crdt_test::utf8_count(cur);
            const std::size_t at = pick(rng, count + 1);
            ec = d.delete_text(target, at, pick(rng, count - at + 1));
            if (ec == crdt::make_error_code(crdt::errc::type_mismatch))
                return;  // plain scalar, not a text node
            break;
        }
        default: {
            if (s.lists.empty()) {
                ec = d.make_list({}, random_key(rng));
                break;
            }
            const crdt::path& parent = s.lists[pick(rng, s.lists.size())];
            crdt::value list_v;
            ASSERT_FALSE(d.get(parent, list_v));
            const std::size_t size = std::get<crdt::value::list>(list_v.data).size();
            ec = rng() % 2 == 0
                     ? d.make_map_at(parent, pick(rng, size + 1))
                     : d.make_list_at(parent, pick(rng, size + 1));
            break;
        }
    }
    ASSERT_FALSE(ec) << "random op failed";
}

// One peer in the property test: a doc plus a value mirror kept in
// sync purely by applying drained patches.
struct peer {
    crdt::doc doc;
    crdt::value mirror = crdt::value{crdt::value::map{}};

    explicit peer(std::uint64_t actor) : doc(actor) {}
};

// Load bytes into a peer, then check the mirror (patches applied in
// drain order) reproduces the doc's visible state.
void load_and_check(peer& p, const std::vector<std::uint8_t>& bytes,
                    const char* ctx) {
    ASSERT_FALSE(p.doc.load(bytes)) << ctx;
    drain_check(p.doc, p.mirror, ctx);
}

// Do one local op on a peer, then check the mirror.
void local_op_and_check(peer& p, std::mt19937_64& rng, const char* ctx) {
    do_random_op(p.doc, rng);
    drain_check(p.doc, p.mirror, ctx);
}

}  // namespace

TEST(Patches, MirrorProperty) {
    // 200 seeded scenarios. Each: two peers do random local ops
    // (mirrors checked after every op), then sync in shuffled
    // incremental slices — a later slice may arrive before the one
    // it depends on (pending + retry) and slices are delivered
    // twice (duplicates) — with the mirror checked after every
    // delivery. Finally both peers sync fully and must converge.
    constexpr int kScenarios = 200;
    for (int s = 0; s < kScenarios; ++s) {
        std::mt19937_64 rng(0x9A7C4E5ULL + static_cast<unsigned>(s));
        peer a(1), b(2);
        // Phase 1: local ops on both peers.
        const int steps = 20 + static_cast<int>(rng() % 41);  // 20..60
        for (int i = 0; i < steps; ++i) {
            if (rng() % 2 == 0) {
                local_op_and_check(a, rng, "phase1 a");
            } else {
                local_op_and_check(b, rng, "phase1 b");
            }
        }
        // Phase 2: capture incremental slices from each peer at
        // lamport cutoffs, then deliver them shuffled (and some
        // twice). A slice is the ops strictly above the previous
        // cutoff for that peer's own actor id.
        auto slices_from = [&](crdt::doc& d, std::uint64_t actor) {
            std::vector<std::vector<std::uint8_t>> slices;
            std::uint64_t cutoff = 0;
            const std::uint64_t top = d.clock();
            while (cutoff < top) {
                const std::uint64_t next =
                    std::min(top, cutoff + 1 + rng() % 7);
                std::vector<std::uint8_t> bytes;
                EXPECT_FALSE(d.save_incremental({{actor, {cutoff, 0}}}, bytes));
                slices.push_back(std::move(bytes));
                cutoff = next;
            }
            return slices;
        };
        std::vector<std::vector<std::uint8_t>> ab = slices_from(a.doc, 1);
        std::vector<std::vector<std::uint8_t>> ba = slices_from(b.doc, 2);
        // Shuffle each direction's slices (Fisher-Yates on the rng).
        auto shuffle = [&](std::vector<std::vector<std::uint8_t>>& v) {
            for (std::size_t i = v.size(); i > 1; --i) {
                std::swap(v[i - 1],
                          v[static_cast<std::size_t>(rng() % i)]);
            }
        };
        shuffle(ab);
        shuffle(ba);
        for (const auto& bytes : ab) {
            load_and_check(b, bytes, "phase2 a->b");
            if (rng() % 4 == 0) load_and_check(b, bytes, "phase2 a->b dup");
        }
        for (const auto& bytes : ba) {
            load_and_check(a, bytes, "phase2 b->a");
            if (rng() % 4 == 0) load_and_check(a, bytes, "phase2 b->a dup");
        }
        // Phase 3: full sync both ways; both must converge, and both
        // mirrors must match their docs.
        std::vector<std::uint8_t> a_bytes, b_bytes;
        ASSERT_FALSE(a.doc.save(a_bytes));
        ASSERT_FALSE(b.doc.save(b_bytes));
        load_and_check(a, b_bytes, "phase3 b->a");
        load_and_check(b, a_bytes, "phase3 a->b");
        std::string dump_a, dump_b;
        ASSERT_FALSE(a.doc.dump(dump_a));
        ASSERT_FALSE(b.doc.dump(dump_b));
        EXPECT_EQ(dump_a, dump_b) << "scenario " << s << " did not converge";
        EXPECT_EQ(a.doc.pending_count(), 0u) << "scenario " << s;
        EXPECT_EQ(b.doc.pending_count(), 0u) << "scenario " << s;
    }
}
