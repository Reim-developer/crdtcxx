// 011_ListRemoveTreapOrder: random insert/remove/text/transaction
// ops keep the visible sequence in RGA order under the treap.
//
// Bug: list_remove was quadratic — remove_visible re-derived the
// element's index by walking its ancestor chain (O(depth)) and
// erased from a flat vector (O(n) memmove), so removing N elements
// cost O(N^2) either way (20k removes took 1.3-1.7s, 40k 5.2s).
// The fix replaces the flat visible sequence with an intrusive
// implicit treap (expected O(log n) rank/insert/erase). The treap
// reorders nothing by itself, but a wrong split/merge/rank would
// silently scramble the visible order — so this test mirrors the
// expected list, text, and map contents in plain std:: containers
// and checks get() against the mirror every 250 ops, then removes
// the whole list one element at a time and checks the doc is empty
// and still round-trips through save/load and snapshots. The fix
// itself is a performance change (the old code was correct, just
// slow): after it, 20k removes take ~22ms and 40k ~40ms, linear.
// Timings were measured with the bench-remove harness, not here.
//
// Fix commit: 05732e5 (Replace the visible sequence vector with an
// implicit treap).
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace {

using namespace crdt;

std::uint64_t rng_state = 0x12345678ULL;
std::uint64_t next_rand() {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

path k(const char* a) { return {path_segment::key_of(a)}; }
path at_list(std::size_t i) {
    return {path_segment::key_of("items"), path_segment::index_of(i)};
}

std::string dump_of(doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

void check_mirror(doc& d, const std::vector<value>& list_mirror,
                  const std::string& text_mirror,
                  const std::map<std::string, value>& map_mirror) {
    value v;
    ASSERT_FALSE(d.get(k("items"), v));
    ASSERT_EQ(v.type(), value::kind::list);
    EXPECT_EQ(std::get<value::list>(v.data), list_mirror);
    ASSERT_FALSE(d.get(k("t"), v));
    ASSERT_EQ(v.type(), value::kind::string);
    EXPECT_EQ(std::get<std::string>(v.data), text_mirror);
    ASSERT_FALSE(d.get(k("m"), v));
    ASSERT_EQ(v.type(), value::kind::map);
    EXPECT_EQ(std::get<value::map>(v.data), map_mirror);
}

TEST(Regression011, RandomOpsKeepVisibleOrder) {
    doc d(1);
    ASSERT_FALSE(d.make_list({}, "items"));
    ASSERT_FALSE(d.make_map({}, "m"));
    ASSERT_FALSE(d.make_text({}, "t"));

    std::vector<value> list_mirror;
    std::string text_mirror;
    std::map<std::string, value> map_mirror;

    for (int i = 0; i < 2000; ++i) {
        const std::uint64_t r = next_rand() % 100;
        if (r < 35) {
            const std::size_t idx =
                list_mirror.empty() ? 0 : next_rand() % (list_mirror.size() + 1);
            const value v{static_cast<std::int64_t>(next_rand() % 1000)};
            ASSERT_FALSE(d.insert(k("items"), idx, v));
            list_mirror.insert(list_mirror.begin() +
                                   static_cast<std::ptrdiff_t>(idx),
                               v);
        } else if (r < 60 && !list_mirror.empty()) {
            const std::size_t idx = next_rand() % list_mirror.size();
            ASSERT_FALSE(d.remove(at_list(idx)));
            list_mirror.erase(list_mirror.begin() +
                              static_cast<std::ptrdiff_t>(idx));
        } else if (r < 70) {
            const std::string key =
                "k" + std::to_string(next_rand() % 5);
            const value v{static_cast<std::int64_t>(next_rand() % 100)};
            ASSERT_FALSE(d.put(k("m"), key, v));
            map_mirror[key] = v;
        } else if (r < 85) {
            const std::size_t idx =
                text_mirror.empty() ? 0 : next_rand() % (text_mirror.size() + 1);
            const char c = static_cast<char>('a' + next_rand() % 26);
            ASSERT_FALSE(d.insert_text(k("t"), idx, std::string(1, c)));
            text_mirror.insert(idx, 1, c);
        } else if (r < 92 && !text_mirror.empty()) {
            const std::size_t idx = next_rand() % text_mirror.size();
            const std::size_t len =
                std::min<std::size_t>(1 + next_rand() % 3, text_mirror.size() - idx);
            ASSERT_FALSE(d.delete_text(k("t"), idx, len));
            text_mirror.erase(idx, len);
        } else if (r < 97) {
            transaction tx = d.begin_transaction();
            const std::size_t idx =
                list_mirror.empty() ? 0 : next_rand() % (list_mirror.size() + 1);
            const value v{static_cast<std::int64_t>(next_rand() % 1000)};
            ASSERT_FALSE(tx.insert(k("items"), idx, v));
            ASSERT_FALSE(tx.commit());
            list_mirror.insert(list_mirror.begin() +
                                   static_cast<std::ptrdiff_t>(idx),
                               v);
        } else {
            std::vector<std::uint8_t> bytes;
            ASSERT_FALSE(d.save(bytes));
            doc e(2);
            ASSERT_FALSE(e.load(bytes));
            EXPECT_EQ(dump_of(e), dump_of(d));
        }
        if (i % 250 == 249) check_mirror(d, list_mirror, text_mirror, map_mirror);
    }
    check_mirror(d, list_mirror, text_mirror, map_mirror);

    // Remove the whole list one element at a time, from random
    // positions: the rank/erase path the treap exists for.
    while (!list_mirror.empty()) {
        const std::size_t idx = next_rand() % list_mirror.size();
        ASSERT_FALSE(d.remove(at_list(idx)));
        list_mirror.erase(list_mirror.begin() +
                          static_cast<std::ptrdiff_t>(idx));
    }
    check_mirror(d, list_mirror, text_mirror, map_mirror);

    // The doc still round-trips through save/load and snapshots.
    std::vector<std::uint8_t> bytes;
    ASSERT_FALSE(d.save(bytes));
    doc e(2);
    ASSERT_FALSE(e.load(bytes));
    EXPECT_EQ(dump_of(e), dump_of(d));
    std::vector<std::uint8_t> snap;
    ASSERT_FALSE(d.snapshot(snap));
    doc s(3);
    ASSERT_FALSE(s.load_snapshot(snap));
    EXPECT_EQ(dump_of(s), dump_of(d));
}

}  // namespace
