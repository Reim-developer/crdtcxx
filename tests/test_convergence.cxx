// Convergence property test: random op logs, applied to three docs in
// different sync orders, must produce byte-identical state and bytes.
//
// The generator drives the public API only. Each scenario uses a
// deterministic seed (0xC0FFEE + scenario index), so any failure is
// reproducible by re-running the scenario number.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <array>
#include <random>

namespace {

struct slots {
    std::vector<crdt::path> maps;
    std::vector<crdt::path> lists;
    std::vector<crdt::path> counters;
    std::vector<crdt::path> removable;  // map keys + list elements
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

// One random mutation through the public API. The snapshot is taken
// fresh, so the chosen target is valid; any error is a real bug.
void do_random_op(crdt::doc& d, std::mt19937_64& rng) {
    crdt::value root;
    ASSERT_FALSE(d.get({}, root));
    slots s;
    collect(root, {}, s);
    const int action = static_cast<int>(rng() % 10);
    std::error_code ec;
    switch (action) {
        case 0:
        case 1:
        case 2: {  // put a scalar into a random map
            const crdt::path& parent = s.maps[pick(rng, s.maps.size())];
            ec = d.put(parent, random_key(rng), random_scalar(rng));
            break;
        }
        case 3:
        case 4: {  // insert a scalar into a random list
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
        case 5: {  // remove a random target
            if (s.removable.empty()) {
                ec = d.put({}, random_key(rng), random_scalar(rng));
                break;
            }
            ec = d.remove(s.removable[pick(rng, s.removable.size())]);
            break;
        }
        case 6: {  // increment a random counter
            if (s.counters.empty()) {
                ec = d.put_counter({}, random_key(rng));
                break;
            }
            ec = d.increment(s.counters[pick(rng, s.counters.size())],
                             static_cast<std::int64_t>(rng() % 7) - 3);
            break;
        }
        case 7: {  // create a nested map or list
            const crdt::path& parent = s.maps[pick(rng, s.maps.size())];
            ec = rng() % 2 == 0 ? d.make_map(parent, random_key(rng))
                                : d.make_list(parent, random_key(rng));
            break;
        }
        case 8: {  // create a counter, or insert one into a list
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
        default: {  // create a nested container inside a list element slot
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

}  // namespace

TEST(Convergence, RandomScenarios) {
    constexpr int kScenarios = 200;
    const std::array<std::array<int, 3>, 3> kOrders = {{
        {{0, 1, 2}},
        {{2, 1, 0}},
        {{1, 2, 0}},
    }};
    for (int s = 0; s < kScenarios; ++s) {
        std::mt19937_64 rng(0xC0FFEEULL + static_cast<unsigned>(s));
        crdt::doc a(1), b(2), c(3);
        crdt::doc* docs[3] = {&a, &b, &c};
        const int steps = 20 + static_cast<int>(rng() % 41);  // 20..60
        for (int i = 0; i < steps; ++i) {
            do_random_op(*docs[rng() % 3], rng);
        }
        std::string first_dump;
        std::vector<std::uint8_t> first_save;
        std::size_t first_ops = 0;
        for (int o = 0; o < 3; ++o) {
            crdt::doc d(11 + static_cast<std::uint64_t>(o));
            for (int idx : kOrders[o]) {
                std::vector<std::uint8_t> bytes;
                ASSERT_FALSE(docs[idx]->save(bytes));
                ASSERT_FALSE(d.load(bytes));
            }
            std::string dump;
            ASSERT_FALSE(d.dump(dump));
            std::vector<std::uint8_t> saved;
            ASSERT_FALSE(d.save(saved));
            if (o == 0) {
                first_dump = dump;
                first_save = saved;
                first_ops = d.op_count();
            } else {
                EXPECT_EQ(dump, first_dump) << "scenario " << s << " order " << o;
                EXPECT_EQ(saved, first_save) << "scenario " << s << " order " << o;
                EXPECT_EQ(d.op_count(), first_ops) << "scenario " << s;
            }
            EXPECT_EQ(d.pending_count(), 0u) << "scenario " << s;
        }
    }
}
