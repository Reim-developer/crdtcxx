#pragma once

// Internal structures: shared by src/*.cxx only. Never included by
// tests or users; the public API in include/crdtcxx/ is the contract.

#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <string_view>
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

// UTF-8 helpers (strict). Text indices and lengths in the public API
// are Unicode scalar values (code points) over UTF-8 storage, never
// byte indices — so a multi-byte sequence can never be split.
// utf8_valid rejects overlong encodings, surrogates, values above
// U+10FFFF, truncated sequences, and stray continuation bytes.
// utf8_count / utf8_byte_offset / utf8_cp_len take VALID input only
// (callers validate first); on invalid input their results are
// unspecified but they never read out of bounds.
inline bool utf8_valid(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            ++i;
            continue;
        }
        std::uint32_t cp = 0;
        std::size_t len = 0;
        if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1F;
            len = 2;
            if (cp < 2) return false;  // C0/C1 are overlong
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0F;
            len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            cp = c & 0x07;
            len = 4;
            if (cp > 4) return false;  // F5..F7 exceed U+10FFFF
        } else {
            return false;
        }
        if (i + len > s.size()) return false;
        for (std::size_t j = 1; j < len; ++j) {
            const unsigned char cc = static_cast<unsigned char>(s[i + j]);
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (len == 3) {
            if (cp < 0x800) return false;  // overlong
            if (cp >= 0xD800 && cp <= 0xDFFF) return false;  // surrogate
        } else if (len == 4) {
            if (cp < 0x10000 || cp > 0x10FFFF) return false;
        }
        i += len;
    }
    return true;
}

inline std::size_t utf8_count(std::string_view s) noexcept {
    std::size_t n = 0;
    for (char ch : s) {
        if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80) ++n;
    }
    return n;
}

inline std::size_t utf8_cp_len(unsigned char lead) noexcept {
    if (lead < 0x80) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    return 4;
}

inline std::size_t utf8_byte_offset(std::string_view s,
                                    std::size_t cp_index) noexcept {
    std::size_t byte = 0;
    std::size_t cp = 0;
    while (byte < s.size() && cp < cp_index) {
        byte += utf8_cp_len(static_cast<unsigned char>(s[byte]));
        ++cp;
    }
    return byte;
}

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
    counter,
    text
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
    counter_inc,
    text_insert,
    text_delete,
    // Restore ops: re-attach a previously removed node or list
    // element under its ORIGINAL id, so a peer's concurrent edit
    // inside the removed subtree reappears when the remove is
    // undone. A fresh put/insert would create a new node and lose
    // that edit. The payload carries the element's value (list) or
    // the child's kind tag (map) for patch reporting.
    list_restore,
    map_restore
};

struct op {
    op_id id;
    op_kind kind = op_kind::map_put;
    // Group identity, for transactions (v0.6.0): the Lamport of the
    // first member op of the group this op belongs to, and the
    // group's size. Both are 0 for a plain (ungrouped) op. Only the
    // Lamport is stored: a group is created by one actor's
    // transaction, so every member shares the actor, and the group
    // id is (group_lamport, the op's own actor) — derivable by every
    // replica from the first member, and the same as the wire
    // identity (the wire carries only the group Lamport). Member
    // lamports increase strictly (each member's lamport is above the
    // previous member's — a text_insert member reserves one lamport
    // per character, so the gap can be wider than 1), so member
    // order is lamport order and the member index needs no storage:
    // it is neither stored nor validated. group_size sits right
    // after `kind` so it reuses the padding the kind byte already
    // leaves; the group Lamport is the 8 bytes the size grows by.
    std::uint32_t group_size = 0;
    std::uint64_t group_lamport = 0;
    op_id parent{};  // map_put/map_remove/map_restore/list_insert/
                      // list_remove/list_restore
    std::string key;  // map_put/map_remove/map_restore
    op_id after{};    // list_insert/text_insert: element to insert after
                      // (k_root_id = head)
    op_id target{};   // list_remove/list_restore: element id;
                      // counter_inc: counter id; map_restore: child id
    payload data;     // map_put/list_insert value; text_insert run;
                      // list_restore: the element's value;
                      // map_restore: the child's kind tag
    std::int64_t delta = 0;  // counter_inc
    std::int64_t total = 0;  // counter_inc: creator's running total
    // text_delete only: the character element ids to tombstone, in
    // the deleter's visible order. A pointer (null for every other
    // op) so the other op kinds pay 8 bytes, not a 24-byte vector:
    // the op log is the memory hot spot. The op is moved, never
    // copied (see doc::load), so move-only storage is fine.
    std::unique_ptr<std::vector<op_id>> targets;
};

// The group id of a grouped op: (group_lamport, the op's own actor).
// Only meaningful when group_lamport != 0.
inline op_id group_id(const op& o) { return op_id{o.group_lamport, o.id.actor}; }

// One container/counter/text node in the tree. Nodes live in the
// doc's node table for the doc's lifetime, even after they leave the
// visible tree (a replaced subtree's ops must still apply somewhere
// deterministic).
struct node {
    // A text node IS a list node at the storage level: its elements
    // are the characters (one code point each, as a 1-char string
    // scalar), ordered by the same RGA, tombstoned the same way.
    // The kind tag is what makes insert_text/delete_text legal on
    // it (and put/insert illegal), and what makes snapshot() render
    // it as one plain string instead of a JSON list.
    enum class kind { map, list, counter, text } type = kind::map;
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
        // The op that last set the tombstone state: a list_remove or
        // list_restore wins only when its id exceeds this, so the
        // pair converges no matter which arrives first (the list
        // analogue of map_entry.last_op). The creation op is the
        // baseline: only a later op can change the state.
        op_id removed_by{};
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

// Snapshot materialization: the doc's applied state as plain data,
// for encode_snapshot/decode_snapshot. One entry per map key, one
// element per list/text element (tombstoned ones included), one slot
// per counter actor; `child` is k_root_id when the entry/element
// holds a scalar instead of a node.
struct snapshot_entry {
    std::string key;
    op_id last_op{};
    bool removed = false;
    payload scalar;
    op_id child = k_root_id;
};
struct snapshot_element {
    op_id id{};
    op_id after{};
    bool tombstoned = false;
    // The op that last set the tombstone state (see list_element).
    op_id removed_by{};
    payload scalar;
    op_id child = k_root_id;
};
struct snapshot_node {
    node::kind kind = node::kind::map;
    op_id id{};
    // Where this node is held (for the visibility walk and for
    // compaction's subtree roots): the holder node, and the key
    // (map-held) or the element (list-held) that holds it. The
    // root has holder == k_root_id and no key/element. The link
    // may be stale — a losing put's node is held by a key whose
    // entry now points at the winner — and is stored as it is.
    op_id holder = k_root_id;
    std::string holder_key;
    op_id holder_element = k_root_id;
    std::vector<snapshot_entry> entries;    // map only
    std::vector<snapshot_element> elements; // list/text only
    // counter only: actor -> (lamport of latest inc, its total)
    std::vector<std::pair<std::uint64_t,
                          std::pair<std::uint64_t, std::int64_t>>>
        slots;
};
struct snapshot_data {
    std::map<std::uint64_t, std::uint64_t> frontier;
    std::vector<snapshot_node> nodes;  // includes the root map
};

std::vector<std::uint8_t> encode_snapshot(const snapshot_data& snap);
std::error_code decode_snapshot(const std::uint8_t* data, std::size_t size,
                                snapshot_data& out);

}  // namespace crdt::detail
