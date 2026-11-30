#pragma once

// Internal structures: shared by src/*.cxx only. Never included by
// tests or users; the public API in include/crdtcxx/ is the contract.

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <variant>
#include <vector>

#include "flat_map.hxx"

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

// Strong hash for plain u64 keys (counter slots): std::hash<u64> is
// the identity on libstdc++, which would cluster sequential keys.
struct u64_hash {
    std::size_t operator()(std::uint64_t x) const noexcept {
        return static_cast<std::size_t>(hash_mix(x));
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

    // Where this node sits in the tree, for visible-path resolution
    // (see doc.cxx node_path): the container that holds it, and the
    // key (when the holder is a map) or the list element (when the
    // holder is a list) that holds it. The root has holder_node ==
    // nullptr. The links go STALE when the node leaves the visible
    // tree (a lost LWW race, a remove, a tombstoned ancestor) — the
    // walk verifies every link against the holder's current state
    // and reports "not visible" instead of trusting them, so a stale
    // link can never produce a wrong path.
    struct list_element;  // defined below
    node* holder_node = nullptr;
    std::string holder_key;  // map-held: the key
    list_element* holder_element = nullptr;  // list-held: the element

    struct map_entry {
        op_id last_op{};  // winning op for this key (LWW)
        bool removed = false;
        payload scalar;        // valid when child == nullptr
        node* child = nullptr;  // container/counter, owned by the node table
    };
    flat_map<std::string, map_entry> entries;  // map

    struct list_element {
        op_id id{};
        op_id after{};
        bool tombstoned = false;
        payload scalar;  // valid when child == nullptr
        node* child = nullptr;
        // RGA order maintenance (see doc.cxx): this element's children,
        // sorted by id descending (the RGA sibling order), and the
        // number of visible elements in this element's subtree
        // (itself, if live, plus visible descendants). The count is
        // LAZY: `count_cache` is valid only when `count_version`
        // equals the list node's version, which apply_op bumps on
        // every insert/remove. A walk only ever reads counts at branch
        // points (a chain's single child is always the child on the
        // path, so its count is never summed), so lazy counts cost
        // nothing on append chains — the shape that eager counts made
        // 26x slower to load. `parent` is the element this one was
        // inserted after (nullptr for root children): the ancestor
        // walks chase pointers, never map lookups.
        list_element* parent = nullptr;
        std::vector<list_element*> children;
        std::size_t count_cache = 0;
        // Invalid until a count is computed for the list's current
        // version; max() never equals a real version.
        std::uint64_t count_version = (std::numeric_limits<std::uint64_t>::max)();
    };
    // list: the elements live in the doc's arena (see doc.cxx) and
    // the table holds pointers — a rehash moves the pointers, never
    // the elements, so visible_/root_children/children/parent stay
    // valid. ~node() destroys the pointees (their children vectors
    // and payloads) before the arena's blocks are released.
    flat_map<op_id, list_element*, op_id_hash> elements;

    // The visible sequence (live elements in RGA order), maintained
    // incrementally by apply_op. Pointers stay valid: elements live in
    // a node-based map and are never moved. The root's children, sorted
    // by id descending, back the same order computation. `version` is
    // the list's mutation clock: it bumps on every insert/remove and
    // stamps the lazy subtree-count caches (see doc.cxx).
    std::vector<list_element*> visible_;
    std::vector<list_element*> root_children;
    std::uint64_t version = 0;

    // counter: actor -> (lamport of that actor's latest inc, its total)
    flat_map<std::uint64_t, std::pair<std::uint64_t, std::int64_t>, u64_hash> slots;

    // The exact 128-bit running sum of the slot totals, maintained
    // incrementally by apply_op (the only writer of slots) — see
    // counter_value(). The (hi, lo) representation is the one the
    // old slot-iterating counter_value() accumulated: the sum is
    // hi * 2^64 + lo. Keeping it here makes counter_value() O(1)
    // and the counter-increment patch delta O(1) instead of two
    // full slot iterations on the mutation hot path. Exact 128-bit
    // addition is associative, so the incremental sum always equals
    // the iterated sum regardless of application order.
    std::int64_t sum_hi = 0;
    std::uint64_t sum_lo = 0;

    ~node() {
        for (auto& [key, e] : elements) {
            (void)key;
            e->~list_element();
        }
    }
    std::int64_t counter_value() const;  // exact sum of slot totals,
                                         // clamped once to the int64 range
};

std::int64_t saturating_add(std::int64_t a, std::int64_t b) noexcept;

// Binary op-log codec (src/codec.cxx). encode_ops emits ops in the
// order given (callers pass log order, which is causal order).
// Streaming op-log encoder (src/codec.cxx): lets save() encode
// straight from the log, op by op, with no intermediate op vector.
// begin() writes the header with a placeholder count (patched by
// finish()); push() encodes one op; finish() returns the bytes.
struct stream_encoder {
    std::vector<std::uint8_t> out;
    std::uint32_t count = 0;
    void begin(std::uint32_t expected_ops);
    void push(const op& o);
    std::vector<std::uint8_t> finish();
};

std::vector<std::uint8_t> encode_ops(const std::vector<op>& ops);
std::error_code decode_ops(const std::uint8_t* data, std::size_t size,
                           std::vector<op>& out);

}  // namespace crdt::detail
