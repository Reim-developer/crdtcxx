#pragma once

// Internal structures: shared by src/*.cxx only. Never included by
// tests or users; the public API in include/crdtcxx/ is the contract.

#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>
#include <vector>

#include "crdtcxx/doc.hxx"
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

// The public chain head (see crdtcxx/doc.hxx), shared with the
// snapshot frontier and the doc's per-actor head table.
using chain_head = crdt::chain_head;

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

// Payload equality with total real comparison (NaN equals
// NaN): two payloads carrying the same datum compare equal
// even when the datum is NaN, matching value::operator==.
inline bool payload_equal(const payload& a, const payload& b) {
    if (a.tag != b.tag) return false;
    if (const double* x = std::get_if<double>(&a.scalar)) {
        const double y = std::get<double>(b.scalar);
        return *x == y || (*x != *x && y != y);
    }
    return a.scalar == b.scalar;
}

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
    map_restore,
    // Move one list element to a new position: parent is the
    // list, target the element, after the element it moves
    // behind (the root id for the head). The move wins the
    // element's position claim when its id exceeds the claim
    // stamp (see list_element).
    list_move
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
    // The lamport of this actor's previous op (0 for the actor's
    // first op). Ops chain per actor: an op applies only when
    // its predecessor is the actor's current chain head, so the
    // applied set per actor is always one chain prefix and the
    // head is a sound coverage claim for the state vector.
    // Without the chain, an op delivered ahead of a same-actor
    // predecessor (a group held back while a later ungrouped op
    // applies) would advance the maximum past the missing op,
    // and incremental sync would never re-send it.
    std::uint64_t prev_lamport = 0;
    // The hash of the predecessor op (0 when there is none, or
    // when the op was decoded from a pre-hash wire version and
    // the predecessor's hash is unknown). Together with
    // prev_lamport this pins the predecessor's identity, not
    // just its position: two different ops cannot both claim
    // the same head.
    std::uint64_t prev_hash = 0;
    // False only for ops decoded from a wire version 2 log,
    // which carries no prev_hash: prev_hash is then unknown
    // (0) until ingest backfills it from the predecessor's
    // hash. The chain check compares hashes only when this
    // is true, so a v2 op's missing hash is never mistaken
    // for a forged zero.
    bool has_prev_hash = true;
    // This op's own hash: FNV-1a over its wire record (see
    // codec.cxx). Computed when the op is recorded or decoded;
    // 0 only transiently, before either happens.
    std::uint64_t hash = 0;
    // True when prev_lamport is authoritative (wire version 2
    // and later, and locally created ops). Version 1 logs carry
    // no predecessor; their ops decode with prev_lamport 0 and
    // chained false, and the chain check treats them as
    // unchained legacy ops.
    bool chained = true;
    op_id parent{};  // map_put/map_remove/map_restore/list_insert/
                      // list_remove/list_restore/list_move
    std::string key;  // map_put/map_remove/map_restore
    op_id after{};    // list_insert/text_insert: element to insert after
                      // (k_root_id = head); list_move: element to move
                      // behind (k_root_id = head)
    op_id target{};   // list_remove/list_restore/list_move: element id;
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

    // Holder-chain verification cache (see doc.cxx record_patch):
    // `chain_epoch` equals the doc's link epoch when the chain
    // from this node to the root was last verified link by link,
    // and `chain_list_above` then says whether that chain passes
    // through a list holder (whose apply-time indices a patch
    // still has to collect). Any op that breaks or heals an
    // existing link bumps the doc's epoch, so a stamp from an
    // older epoch is never trusted. Mutable: the cache is filled
    // by const visibility queries too.
    mutable std::uint64_t chain_epoch = 0;
    mutable bool chain_list_above = false;

    // Set by compact() when this node is the root of a
    // tombstoned subtree whose holder was marked a husk: the
    // subtree is retained with its contents (a restore must
    // bring back the same state a doc that never compacted
    // would restore), but the node is absent — find_node()
    // does not return it — until a restore or a duplicate
    // creation op materializes it back (create_node clears
    // the flag). A tombstoned subtree whose holder was NOT
    // husk-marked is pruned instead (gone for good); the two
    // states differ exactly in whether the node may come
    // back, so they are tracked separately.
    bool dropped_husk = false;

    struct map_entry {
        op_id last_op{};  // winning op for this key (LWW)
        bool removed = false;
        // A husk: the entry held a container whose node compact()
        // dropped (or whose snapshot never carried the node), so
        // the entry survives removed, with no child and no scalar
        // of its own. Only a husk may have a node materialized
        // back onto it (see doc.cxx): a live scalar entry also
        // has no child, and a null scalar is indistinguishable
        // from a husk by value alone. `scalar` still records the
        // dropped node's kind tag when known (set when the husk
        // is made); `husk_id` is that node's id, which a restore
        // must name. Both are meaningless when husk is false.
        // (husk sits beside removed so the flag costs no size:
        // list elements are the allocation hot spot.)
        bool husk = false;
        payload scalar;        // valid when child == nullptr
        node* child = nullptr;  // container/counter, owned by the node table
        op_id husk_id{};
    };
    // Keyed by the same hash path segments precompute, so
    // resolution probes with the segment's stored hash
    // instead of hashing the key again.
    struct entry_key_hash {
        std::size_t operator()(const std::string& k) const noexcept {
            return path_key_hash(k);
        }
    };
    flat_map<std::string, map_entry, entry_key_hash> entries;  // map

    struct list_element {
        op_id id{};
        op_id after{};
        bool tombstoned = false;
        // A husk: the element held a container whose node
        // compact() dropped (or whose snapshot never carried the
        // node), so the element survives tombstoned, with no
        // child. Only a husk may have a node materialized back
        // onto it (see doc.cxx): a live scalar element also has
        // no child, and a null scalar is indistinguishable from
        // a husk by value alone. `scalar` still records the
        // dropped node's kind tag when known (the insert stored
        // it; compact keeps it for husks). The husked node's id
        // is the element's own id, so no id field is needed.
        // (husk sits beside tombstoned so the flag costs no size:
        // list elements are the allocation hot spot.)
        bool husk = false;
        // The op that last set the tombstone state: a list_remove or
        // list_restore wins only when its id exceeds this, so the
        // pair converges no matter which arrives first (the list
        // analogue of map_entry.last_op). The creation op is the
        // baseline: only a later op can change the state.
        op_id removed_by{};
        // Position claim: the winning list_move for this element,
        // as (stamp, anchor). The element's effective parent is
        // the anchor element (the head when the anchor is the root
        // id), and siblings order by stamp descending. The claim
        // starts at (the element's own id, its insert predecessor)
        // — plain RGA order — and a list_move replaces it only
        // when the move's id exceeds the stamp, the same
        // last-writer-wins rule as removed_by. Text elements
        // never move, so their claim stays initial.
        op_id claim_stamp{};
        op_id claim_anchor{};
        payload scalar;  // valid when child == nullptr
        node* child = nullptr;
        // RGA order maintenance (see doc.cxx): this element's children,
        // sorted by claim stamp descending (the RGA sibling order;
        // the stamp is the element's id until a move replaces it),
        // and the
        // number of visible elements in this element's subtree
        // (itself, if live, plus visible descendants). The count is
        // LAZY: `count_cache` is valid only when `count_version`
        // equals the list node's version, which apply_op bumps on
        // every insert/remove. A walk only ever reads counts at branch
        // points (a chain's single child is always the child on the
        // path, so its count is never summed), so lazy counts cost
        // nothing on append chains — the shape that eager counts made
        // 26x slower to load. `parent` is the element's effective
        // parent (the claim anchor, with cycles broken at the
        // smallest stamp; nullptr for root children): the ancestor
        // walks chase pointers, never map lookups.
        list_element* parent = nullptr;
        std::vector<list_element*> children;
        std::size_t count_cache = 0;
        // Invalid until a count is computed for the list's current
        // version; max() never equals a real version.
        std::uint64_t count_version = (std::numeric_limits<std::uint64_t>::max)();
        // Implicit-treap links for the visible sequence (see
        // visible_seq): the element's position in RGA order is kept
        // as a balanced tree, so rank/insert/erase are expected
        // O(log n) instead of the O(depth) ancestor walk and the
        // O(n) vector memmove a flat sequence paid on every remove.
        list_element* seq_left = nullptr;
        list_element* seq_right = nullptr;
        list_element* seq_parent = nullptr;
        std::size_t seq_size = 1;
    };

    // The visible sequence (live elements in RGA order) as an
    // implicit treap: an order-statistic tree keyed by position,
    // not by id. size/rank/select/insert/erase are expected O(log n);
    // iteration is in-order. This replaces the flat vector, whose
    // erase memmoved O(n) pointers and whose rank needed the O(depth)
    // ancestor walk — removing N elements cost O(N^2) either way.
    // Priorities are a hash of the element id mixed with a
    // process-wide random salt, so a crafted log cannot arrange a
    // degenerate tree (the salt is unknown to the peer that wrote
    // the log). Elements are arena-owned: clear() only forgets the
    // root, and insert() resets a (re)inserted element's links, so
    // stale links on a dropped element are harmless. The treap
    // allocates nothing.
    struct visible_seq {
        list_element* root = nullptr;

        visible_seq() = default;
        visible_seq(const visible_seq&) = delete;
        visible_seq& operator=(const visible_seq&) = delete;
        visible_seq(visible_seq&& o) noexcept : root(o.root) { o.root = nullptr; }
        visible_seq& operator=(visible_seq&& o) noexcept {
            root = o.root;
            o.root = nullptr;
            return *this;
        }

        static std::uint64_t seq_priority(const list_element* el) noexcept {
            static const std::uint64_t salt = [] {
                std::random_device rd;
                return (static_cast<std::uint64_t>(rd()) << 32) |
                       static_cast<std::uint64_t>(rd());
            }();
            return hash_mix(el->id.lamport ^
                            (el->id.actor * 0x9e3779b97f4a7c15ULL) ^ salt);
        }
        static std::size_t seq_sz(const list_element* n) noexcept {
            return n == nullptr ? 0 : n->seq_size;
        }
        static void seq_upd(list_element* n) noexcept {
            if (n != nullptr)
                n->seq_size = 1 + seq_sz(n->seq_left) + seq_sz(n->seq_right);
        }
        static void seq_set_parent(list_element* ch, list_element* p) noexcept {
            if (ch != nullptr) ch->seq_parent = p;
        }
        // Split the first k elements to l, the rest to r.
        static void split(list_element* n, std::size_t k, list_element*& l,
                          list_element*& r) noexcept {
            if (n == nullptr) {
                l = nullptr;
                r = nullptr;
                return;
            }
            if (seq_sz(n->seq_left) >= k) {
                split(n->seq_left, k, l, n->seq_left);
                seq_set_parent(n->seq_left, n);
                r = n;
                r->seq_parent = nullptr;
                seq_upd(r);
            } else {
                split(n->seq_right, k - seq_sz(n->seq_left) - 1, n->seq_right, r);
                seq_set_parent(n->seq_right, n);
                l = n;
                l->seq_parent = nullptr;
                seq_upd(l);
            }
        }
        static list_element* merge(list_element* l, list_element* r) noexcept {
            if (l == nullptr) {
                seq_set_parent(r, nullptr);
                return r;
            }
            if (r == nullptr) {
                seq_set_parent(l, nullptr);
                return l;
            }
            if (seq_priority(l) >= seq_priority(r)) {
                l->seq_right = merge(l->seq_right, r);
                seq_set_parent(l->seq_right, l);
                seq_upd(l);
                l->seq_parent = nullptr;
                return l;
            }
            r->seq_left = merge(l, r->seq_left);
            seq_set_parent(r->seq_left, r);
            seq_upd(r);
            r->seq_parent = nullptr;
            return r;
        }

        std::size_t size() const noexcept { return seq_sz(root); }
        bool empty() const noexcept { return root == nullptr; }

        // Element at visible index i (nullptr when out of range;
        // callers check size first, as they did with the vector).
        list_element* operator[](std::size_t i) const noexcept {
            list_element* n = root;
            while (n != nullptr) {
                const std::size_t left = seq_sz(n->seq_left);
                if (i < left) {
                    n = n->seq_left;
                } else if (i == left) {
                    return n;
                } else {
                    i -= left + 1;
                    n = n->seq_right;
                }
            }
            return nullptr;
        }
        list_element* back() const noexcept {
            list_element* n = root;
            while (n != nullptr && n->seq_right != nullptr) n = n->seq_right;
            return n;
        }
        // Visible index of an element in the sequence.
        std::size_t rank(const list_element* el) const noexcept {
            std::size_t r = seq_sz(el->seq_left);
            const list_element* cur = el;
            const list_element* p = el->seq_parent;
            while (p != nullptr) {
                if (p->seq_right == cur) r += 1 + seq_sz(p->seq_left);
                cur = p;
                p = p->seq_parent;
            }
            return r;
        }
        void insert(std::size_t i, list_element* el) noexcept {
            el->seq_left = nullptr;
            el->seq_right = nullptr;
            el->seq_parent = nullptr;
            el->seq_size = 1;
            list_element* l = nullptr;
            list_element* r = nullptr;
            split(root, i, l, r);
            root = merge(merge(l, el), r);
        }
        void erase(std::size_t i) noexcept {
            list_element* l = nullptr;
            list_element* mid = nullptr;
            list_element* r = nullptr;
            split(root, i, l, mid);
            split(mid, 1, mid, r);
            if (mid != nullptr) {
                mid->seq_left = nullptr;
                mid->seq_right = nullptr;
                mid->seq_parent = nullptr;
                mid->seq_size = 1;
            }
            root = merge(l, r);
        }
        void erase_range(std::size_t a, std::size_t b) noexcept {
            list_element* l = nullptr;
            list_element* mid = nullptr;
            list_element* r = nullptr;
            split(root, a, l, mid);
            split(mid, b - a, mid, r);
            root = merge(l, r);
        }
        void push_back(list_element* el) noexcept { insert(size(), el); }
        void clear() noexcept { root = nullptr; }

        struct iterator {
            list_element* cur = nullptr;
            list_element* operator*() const noexcept { return cur; }
            bool operator!=(const iterator& o) const noexcept { return cur != o.cur; }
            bool operator==(const iterator& o) const noexcept { return cur == o.cur; }
            iterator& operator++() noexcept {
                cur = next(cur);
                return *this;
            }
            static list_element* next(list_element* n) noexcept {
                if (n == nullptr) return nullptr;
                if (n->seq_right != nullptr) {
                    n = n->seq_right;
                    while (n->seq_left != nullptr) n = n->seq_left;
                    return n;
                }
                list_element* p = n->seq_parent;
                while (p != nullptr && p->seq_right == n) {
                    n = p;
                    p = p->seq_parent;
                }
                return p;
            }
        };
        iterator begin() const noexcept {
            list_element* n = root;
            while (n != nullptr && n->seq_left != nullptr) n = n->seq_left;
            return iterator{n};
        }
        iterator end() const noexcept { return iterator{nullptr}; }
        // Iterator positioned at visible index i (end() past the end).
        iterator seek(std::size_t i) const noexcept {
            return iterator{(*this)[i]};
        }
    };
    // list: the elements live in the doc's arena (see doc.cxx) and
    // the table holds pointers — a rehash moves the pointers, never
    // the elements, so visible_/root_children/children/parent stay
    // valid. ~node() destroys the pointees (their children vectors
    // and payloads) before the arena's blocks are released.
    flat_map<op_id, list_element*, op_id_hash> elements;

    // The visible sequence (live elements in RGA order), maintained
    // incrementally by apply_op as an implicit treap (see
    // visible_seq). Pointers stay valid: elements live in a
    // node-based map and are never moved. The root's children, sorted
    // by claim stamp descending, back the same order computation.
    // `version` is
    // the list's mutation clock: it bumps on every insert/remove and
    // stamps the lazy subtree-count caches (see doc.cxx).
    visible_seq visible_;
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
// The op's integrity hash: FNV-1a over its wire record (the
// record carries prev_hash, so the hash binds the op to its
// predecessor). Deterministic in the op's fields alone.
std::uint64_t compute_op_hash(const op& o);

// Snapshot materialization: the doc's applied state as plain data,
// for encode_snapshot/decode_snapshot. One entry per map key, one
// element per list/text element (tombstoned ones included), one slot
// per counter actor; `child` is k_root_id when the entry/element
// holds a scalar instead of a node. `husk` marks an entry/element
// whose container node was dropped (see node::map_entry::husk);
// a husk entry also carries the dropped node's id, a husk element's
// is its own id.
struct snapshot_entry {
    std::string key;
    op_id last_op{};
    bool removed = false;
    payload scalar;
    op_id child = k_root_id;
    bool husk = false;
    op_id husk_id{};
};
struct snapshot_element {
    op_id id{};
    op_id after{};
    bool tombstoned = false;
    // The op that last set the tombstone state (see list_element).
    op_id removed_by{};
    // The position claim (see list_element). Snapshots before
    // version 7 carry no claim; the codec defaults it to the
    // insert anchor (stamp = the element's id).
    op_id claim_stamp{};
    op_id claim_anchor{};
    payload scalar;
    op_id child = k_root_id;
    bool husk = false;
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
    // The node is a retained husk interior: its holder entry or
    // element marks it husked (absent), but the node's contents
    // are carried so a later restore brings back the same state
    // a doc that never compacted would restore.
    bool husk = false;
    std::vector<snapshot_entry> entries;    // map only
    std::vector<snapshot_element> elements; // list/text only
    // counter only: actor -> (lamport of latest inc, its total)
    std::vector<std::pair<std::uint64_t,
                          std::pair<std::uint64_t, std::int64_t>>>
        slots;
};
struct snapshot_data {
    std::map<std::uint64_t, chain_head> frontier;
    std::vector<snapshot_node> nodes;  // includes the root map
    // Node ids the snapshot's doc dropped for good (compact's
    // pruned set), sorted. Ops acting on them no-op; without
    // the set, a loaded doc cannot tell a pruned node from a
    // scalar element sharing its id and buffers such ops
    // forever.
    std::vector<op_id> pruned;
};

std::vector<std::uint8_t> encode_snapshot(const snapshot_data& snap);
std::error_code decode_snapshot(const std::uint8_t* data, std::size_t size,
                                snapshot_data& out);

}  // namespace crdt::detail
