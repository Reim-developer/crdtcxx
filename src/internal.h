#pragma once

// Internal structures: shared by src/*.cpp only. Never included by
// tests or users; the public API in include/crdtcxx/ is the contract.

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <unordered_map>
#include <variant>
#include <vector>

namespace crdt::detail {

// SplitMix64 finalizer: a strong hash for op ids (and anything built
// from two u64s). std::hash<std::uint64_t> is the identity on
// libstdc++, which would cluster sequential Lamport timestamps.
inline std::uint64_t hash_mix(std::uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

// An op's identity: (Lamport timestamp, actor). Ordered lamport-first;
// causally related ops always have distinct lamports, so this order is
// a causal order.
struct op_id {
    std::uint64_t lamport = 0;
    std::uint64_t actor = 0;
    bool operator==(const op_id&) const = default;
    bool operator<(const op_id& o) const {
        if (lamport != o.lamport) return lamport < o.lamport;
        return actor < o.actor;
    }
};

struct op_id_hash {
    std::size_t operator()(const op_id& id) const noexcept {
        return static_cast<std::size_t>(
            hash_mix(id.lamport ^ (id.actor * 0x9e3779b97f4a7c15ULL)));
    }
};

// The root map's id. Also the "insert at head" marker for list ops:
// it is never a real op id (local ops start at lamport 1).
inline const op_id k_root_id{0, 0};

// The value a put/insert op carries. Containers and counters carry no
// payload beyond their kind; the op id itself becomes the new node's id.
enum class payload_tag : std::uint8_t {
    null,
    boolean,
    integer,
    real,
    string,
    map,
    list,
    counter
};

struct payload {
    payload_tag tag = payload_tag::null;
    std::variant<std::monostate, bool, std::int64_t, double, std::string> scalar;
};

enum class op_kind : std::uint8_t {
    map_put,
    map_remove,
    list_insert,
    list_remove,
    counter_inc
};

struct op {
    op_id id;
    op_kind kind = op_kind::map_put;
    op_id parent{};  // map_put/map_remove/list_insert/list_remove
    std::string key;  // map_put/map_remove
    op_id after{};    // list_insert: element to insert after (k_root_id = head)
    op_id target{};   // list_remove: element id; counter_inc: counter id
    payload data;     // map_put/list_insert value
    std::int64_t delta = 0;  // counter_inc
    std::int64_t total = 0;  // counter_inc: creator's running total
};

// One container/counter node in the tree. Nodes live in the doc's node
// table for the doc's lifetime, even after they leave the visible tree
// (a replaced subtree's ops must still apply somewhere deterministic).
struct node {
    enum class kind { map, list, counter } type = kind::map;
    op_id id{};

    struct map_entry {
        op_id last_op{};  // winning op for this key (LWW)
        bool removed = false;
        payload scalar;        // valid when child == nullptr
        node* child = nullptr;  // container/counter, owned by the node table
    };
    std::unordered_map<std::string, map_entry> entries;  // map

    struct list_element {
        op_id id{};
        op_id after{};
        bool tombstoned = false;
        payload scalar;  // valid when child == nullptr
        node* child = nullptr;
        // RGA order maintenance (see doc.cpp): this element's children,
        // sorted by id descending (the RGA sibling order), and the
        // number of visible elements in this element's subtree
        // (itself, if live, plus visible descendants). Both are kept
        // up to date by apply_op on every list insert/remove, so the
        // visible sequence never needs a full rebuild. `parent` is the
        // element this one was inserted after (nullptr for root
        // children): the ancestor walks in doc.cpp chase pointers,
        // never map lookups, so they stay cheap even on a 100k-deep
        // append chain.
        list_element* parent = nullptr;
        std::vector<list_element*> children;
        std::size_t visible_subtree = 1;
    };
    std::unordered_map<op_id, list_element, op_id_hash> elements;  // list

    // The visible sequence (live elements in RGA order), maintained
    // incrementally by apply_op. Pointers stay valid: elements live in
    // a node-based map and are never moved. The root's children, sorted
    // by id descending, back the same order computation.
    std::vector<list_element*> visible_;
    std::vector<list_element*> root_children;

    // counter: actor -> (lamport of that actor's latest inc, its total)
    std::unordered_map<std::uint64_t, std::pair<std::uint64_t, std::int64_t>> slots;
    std::int64_t counter_value() const;  // saturating sum of slot totals
};

std::int64_t saturating_add(std::int64_t a, std::int64_t b) noexcept;

// Binary op-log codec (src/codec.cpp). encode_ops emits ops in the
// order given (callers pass log order, which is causal order).
std::vector<std::uint8_t> encode_ops(const std::vector<op>& ops);
std::error_code decode_ops(const std::uint8_t* data, std::size_t size,
                           std::vector<op>& out);

}  // namespace crdt::detail
