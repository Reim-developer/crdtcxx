#pragma once

#include "crdtcxx/error.hxx"
#include "crdtcxx/value.hxx"
#include "crdtcxx/version.hxx"

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace crdt {

namespace detail {

// The hash path resolution probes map entries with, computed
// once per segment at construction. FNV-1a over the key with
// a murmur-style finalizer: cheap enough that precomputing
// it for a single-use literal path costs less than the
// lookup it replaces, and small enough to inline into the
// segment constructors (an out-of-line segment constructor
// would also lose the literal-length optimization on the
// string construction inside it).
#if defined(_MSC_VER)
#define CRDTCXX_ALWAYS_INLINE __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#define CRDTCXX_ALWAYS_INLINE __attribute__((always_inline)) inline
#else
#define CRDTCXX_ALWAYS_INLINE inline
#endif

CRDTCXX_ALWAYS_INLINE std::size_t
path_key_hash(std::string_view s) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (const char c : s) {
        h ^= static_cast<unsigned char>(c);
        h *= 1099511628211ULL;
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return static_cast<std::size_t>(h);
}

}  // namespace detail

// One actor's position in a state vector: the lamport of its
// latest applied op, and that op's integrity hash. The hash
// pins the head op's identity — two docs can agree on a lamport
// while holding different ops there (a corrupted or forked
// stream), and the hash is what tells them apart. A hash of 0
// means "unspecified": a frontier built by hand may name only
// a lamport, and checks that need the hash then fall back to
// the lamport alone.
struct chain_head {
    std::uint64_t lamport = 0;
    std::uint64_t hash = 0;
    bool operator==(const chain_head&) const = default;
};

// A doc's sync position: actor -> its chain head. Two docs with
// equal state vectors hold the same ops (see state_vector()).
using state_vector = std::map<std::uint64_t, chain_head>;

// One address step in the visible tree: a map key or a list index.
//
// Strings convert to key segments and integers to index segments,
// so a path can be written inline: {"users", 2, "name"}. The
// key_of/index_of factories remain the explicit forms. A negative
// integer becomes the largest index and fails to resolve, like any
// other out-of-range index.
struct path_segment {
    std::string key;
    std::size_t index = 0;
    bool is_index = false;
    // The resolution hash of `key`, computed when the
    // segment is built so path resolution never re-hashes a
    // key it has seen before. Derived state: assigning `key`
    // directly invalidates it — build a fresh segment or call
    // rehash() after mutating `key` by hand.
    std::size_t key_hash = detail::path_key_hash(key);

    path_segment() = default;
    path_segment(std::string k) : key(std::move(k)) {}
    path_segment(const char* k) : key(k != nullptr ? k : "") {}
    path_segment(std::nullptr_t) = delete;

    void rehash() noexcept { key_hash = detail::path_key_hash(key); }

    template <typename T>
        requires std::integral<T> && (!std::same_as<T, bool>) &&
                 (!std::same_as<T, char>) && (!std::same_as<T, wchar_t>) &&
                 (!std::same_as<T, char8_t>) &&
                 (!std::same_as<T, char16_t>) &&
                 (!std::same_as<T, char32_t>)
    path_segment(T i) : is_index(true) {
        if constexpr (std::is_signed_v<T>) {
            index = i < 0 ? static_cast<std::size_t>(-1)
                          : static_cast<std::size_t>(i);
        } else {
            index = static_cast<std::size_t>(i);
        }
    }

    static path_segment key_of(std::string k) {
        path_segment s;
        s.key = std::move(k);
        s.is_index = false;
        s.rehash();
        return s;
    }
    static path_segment index_of(std::size_t i) {
        path_segment s;
        s.index = i;
        s.is_index = true;
        return s;
    }

    bool operator==(const path_segment&) const = default;
};

// An address in the visible tree. The empty path is the root map.
// Indices address the *visible* list (tombstoned elements excluded).
//
// A small-buffer sequence of segments: up to four live inline (no
// allocation — the shape of nearly every call-site path), longer
// paths spill to the heap. The interface mirrors the vector
// operations call sites use: initializer lists, range
// construction, iteration, indexing, push_back/pop_back.
class path {
public:
    using value_type = path_segment;
    using iterator = path_segment*;
    using const_iterator = const path_segment*;

    static constexpr std::size_t kInlineCapacity = 4;

    path() = default;
    path(std::initializer_list<path_segment> init) {
        if (init.size() > kInlineCapacity) {
            heap_.assign(init.begin(), init.end());
            size_ = heap_.size();
            spilled_ = true;
            return;
        }
        for (const path_segment& s : init) push_back(s);
    }
    template <typename It>
    path(It first, It last) {
        if constexpr (std::random_access_iterator<It>) {
            if (static_cast<std::size_t>(last - first) >
                kInlineCapacity) {
                heap_.assign(first, last);
                size_ = heap_.size();
                spilled_ = true;
                return;
            }
        }
        for (; first != last; ++first) push_back(*first);
    }
    path(const path& o) { assign(o); }
    path(path&& o) noexcept { move_from(o); }
    path& operator=(const path& o) {
        if (this != &o) {
            clear();
            assign(o);
        }
        return *this;
    }
    path& operator=(path&& o) noexcept {
        if (this != &o) {
            clear();
            move_from(o);
        }
        return *this;
    }
    ~path() { destroy_inline(); }

    std::size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }

    path_segment* data() noexcept {
        return spilled_ ? heap_.data() : inline_ptr();
    }
    const path_segment* data() const noexcept {
        return spilled_ ? heap_.data() : inline_ptr();
    }
    iterator begin() noexcept { return data(); }
    iterator end() noexcept { return data() + size_; }
    const_iterator begin() const noexcept { return data(); }
    const_iterator end() const noexcept { return data() + size_; }
    const_iterator cbegin() const noexcept { return data(); }
    const_iterator cend() const noexcept { return data() + size_; }
    using reverse_iterator = std::reverse_iterator<iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;
    reverse_iterator rbegin() noexcept { return reverse_iterator(end()); }
    reverse_iterator rend() noexcept { return reverse_iterator(begin()); }
    const_reverse_iterator rbegin() const noexcept {
        return const_reverse_iterator(end());
    }
    const_reverse_iterator rend() const noexcept {
        return const_reverse_iterator(begin());
    }

    path_segment& operator[](std::size_t i) noexcept { return data()[i]; }
    const path_segment& operator[](std::size_t i) const noexcept {
        return data()[i];
    }
    path_segment& front() noexcept { return data()[0]; }
    const path_segment& front() const noexcept { return data()[0]; }
    path_segment& back() noexcept { return data()[size_ - 1]; }
    const path_segment& back() const noexcept { return data()[size_ - 1]; }

    void push_back(const path_segment& s) {
        if (!spilled_ && size_ < kInlineCapacity) {
            new (inline_ptr() + size_) path_segment(s);
            ++size_;
            return;
        }
        spill();
        heap_.push_back(s);
        size_ = heap_.size();
    }
    void push_back(path_segment&& s) {
        if (!spilled_ && size_ < kInlineCapacity) {
            new (inline_ptr() + size_) path_segment(std::move(s));
            ++size_;
            return;
        }
        spill();
        heap_.push_back(std::move(s));
        size_ = heap_.size();
    }
    void pop_back() noexcept {
        if (spilled_) {
            heap_.pop_back();
            size_ = heap_.size();
        } else if (size_ > 0) {
            --size_;
            inline_ptr()[size_].~path_segment();
        }
    }
    void clear() noexcept {
        destroy_inline();
        heap_.clear();
        size_ = 0;
        spilled_ = false;
    }
    template <typename It>
    void assign(It first, It last) {
        clear();
        for (; first != last; ++first) push_back(*first);
    }
    void assign(std::initializer_list<path_segment> init) {
        clear();
        for (const path_segment& s : init) push_back(s);
    }
    void reserve(std::size_t n) {
        if (n > kInlineCapacity) {
            spill();
            heap_.reserve(n);
        }
    }

    bool operator==(const path& o) const {
        if (size_ != o.size_) return false;
        const path_segment* a = data();
        const path_segment* b = o.data();
        for (std::size_t i = 0; i < size_; ++i)
            if (!(a[i] == b[i])) return false;
        return true;
    }
    bool operator!=(const path& o) const { return !(*this == o); }

private:
    // Inline segments live in raw storage and are constructed
    // only while in use: a default or short path pays no
    // per-slot string construction, and copying a path copies
    // exactly its segments.
    path_segment* inline_ptr() noexcept {
        return reinterpret_cast<path_segment*>(inline_buf_);
    }
    const path_segment* inline_ptr() const noexcept {
        return reinterpret_cast<const path_segment*>(inline_buf_);
    }
    void destroy_inline() noexcept {
        if (spilled_) return;
        for (std::size_t i = 0; i < size_; ++i)
            inline_ptr()[i].~path_segment();
    }
    void spill() {
        if (spilled_) return;
        heap_.reserve(size_ + 1);
        for (std::size_t i = 0; i < size_; ++i)
            heap_.push_back(std::move(inline_ptr()[i]));
        destroy_inline();
        spilled_ = true;
    }
    void assign(const path& o) {
        if (o.spilled_) {
            heap_ = o.heap_;
            size_ = heap_.size();
            spilled_ = true;
            return;
        }
        for (const path_segment& s : o) push_back(s);
    }
    void move_from(path& o) noexcept {
        if (o.spilled_) {
            heap_ = std::move(o.heap_);
            size_ = heap_.size();
            spilled_ = true;
        } else {
            for (std::size_t i = 0; i < o.size_; ++i)
                new (inline_ptr() + i)
                    path_segment(std::move(o.inline_ptr()[i]));
            size_ = o.size_;
            spilled_ = false;
        }
        o.clear();
    }

    alignas(path_segment) std::byte
        inline_buf_[sizeof(path_segment) * kInlineCapacity];
    std::vector<path_segment> heap_;
    std::size_t size_ = 0;
    bool spilled_ = false;
};

// One visible change to the tree, as reported by doc::take_patches().
// A patch describes what the VISIBLE tree actually changed: a losing
// LWW put, a remove of a missing element, a duplicate op, or an
// increment that leaves the counter's clamped value unchanged
// produces no patch. Patches are reported in apply order; list
// indices are the visible indices at the moment the change applied,
// so a consumer that applies them in order to its own view of the
// tree (starting from the state before the drained batch) reproduces
// the document's visible state exactly.
enum class patch_kind {
    put,           // map key set to a scalar; new_value is the scalar
    make_map,      // a map appeared; new_value is an empty map
    make_list,     // a list appeared; new_value is an empty list
    make_counter,  // a counter appeared; new_value is counter(0)
    make_text,     // a text node appeared; new_value is an empty string
    insert,        // a scalar was inserted into a list; new_value is it
    remove,        // a map key or list element disappeared
    move,          // a list element moved; target is the list,
                   // from_index/to_index are its visible indices
    counter_inc,   // a counter changed; delta is the signed change
    text_insert,   // text was inserted; new_value is the inserted run
    text_delete    // text was deleted; length is the code points removed
};

struct patch {
    patch_kind kind = patch_kind::put;
    path target;  // full path from the root to the changed node
    value new_value;  // put/insert/make_*/text_insert: the new value
    std::int64_t delta = 0;  // counter_inc only: signed change in value
    std::size_t length = 0;  // text_delete only: code points removed
    std::size_t from_index = 0;  // move only: visible index before
    std::size_t to_index = 0;    // move only: visible index after
    bool operator==(const patch&) const = default;
};

// A multi-op transaction: a group of mutations staged on a doc and
// applied as ONE atomic group by commit(). Created by
// doc::begin_transaction(); there is no other way to make one.
//
// Staging methods mirror the doc mutations exactly (same arguments,
// same validation) but stage the op instead of applying it: the doc
// does not change, and reads on the doc see the PRE-transaction
// state — a transaction has no read-your-writes. commit() validates
// every staged op against the doc state at commit time (direct doc
// mutations may have happened between staging and commit) and applies
// all of them or none of them: any validation failure fails the whole
// commit and the doc is unchanged. Lamport timestamps are assigned at
// commit time, in staging order. An empty transaction commits
// successfully and creates no op.
//
// On a peer, the group is atomic too: a peer that has received only
// part of a group observes nothing of it — no visible change, no
// patches — until every member has arrived, then the whole group
// applies at once. The group's effects drain through take_patches()
// as individual patches in member order; one drain can contain a
// whole group, and a UI may apply the drain as one refresh.
//
// Destroying a transaction without commit discards it, as does a
// failed commit. A transaction must not outlive its doc (holding one
// after the doc is destroyed is a caller bug, same as holding a path
// after remove). No nested transactions: begin_transaction() while
// one is open returns a transaction whose every method returns
// errc::transaction_open.
class transaction {
public:
    transaction(transaction&&) noexcept;
    transaction& operator=(transaction&&) noexcept;
    ~transaction();

    transaction(const transaction&) = delete;
    transaction& operator=(const transaction&) = delete;

    // -- staging: same methods as doc, staging instead of applying --
    [[nodiscard]] std::error_code put(const path& parent, const std::string& key,
                        const value& scalar);
    [[nodiscard]] std::error_code put_counter(const path& parent, const std::string& key);
    [[nodiscard]] std::error_code make_map(const path& parent, const std::string& key);
    [[nodiscard]] std::error_code make_list(const path& parent, const std::string& key);
    [[nodiscard]] std::error_code make_text(const path& parent, const std::string& key);
    [[nodiscard]] std::error_code insert(const path& parent, std::size_t index,
                           const value& scalar);
    [[nodiscard]] std::error_code insert_counter(const path& parent, std::size_t index);
    [[nodiscard]] std::error_code make_map_at(const path& parent, std::size_t index);
    [[nodiscard]] std::error_code make_list_at(const path& parent, std::size_t index);
    [[nodiscard]] std::error_code make_text_at(const path& parent, std::size_t index);
    [[nodiscard]] std::error_code move(const path& list, std::size_t from,
                                       std::size_t to);
    [[nodiscard]] std::error_code remove(const path& target);
    [[nodiscard]] std::error_code increment(const path& target, std::int64_t delta);
    [[nodiscard]] std::error_code insert_text(const path& target, std::size_t index,
                                std::string_view text);
    [[nodiscard]] std::error_code delete_text(const path& target, std::size_t index,
                                std::size_t length);

    // Apply all staged ops as one atomic group. On any failure nothing
    // applies and the error is returned. Either way the transaction is
    // closed afterwards.
    [[nodiscard]] std::error_code commit();

private:
    struct impl;
    std::unique_ptr<impl> impl_;
    transaction();
    friend class doc;
};

// A CRDT document: a JSON-like tree (maps, ordered lists, scalars,
// counters) replicated by an op log. All replicas that have applied the
// same set of ops hold the same visible state, regardless of the order
// the ops arrived in.
//
// The library is single-threaded: the caller synchronizes access. It
// does no I/O and no networking; sync is byte buffers in, byte buffers
// out (see save/load/save_incremental).
//
// No crdt::doc method throws. Fallible methods return std::error_code
// (default-constructed means success). `value` and `path` are plain
// value types with standard allocation behavior.
class doc {
public:
    // Random actor id (never 0). Actor ids must be unique per doc
    // instance; two live docs sharing an actor id will corrupt each
    // other's counter state.
    doc();
    // Deterministic actor id, for tests. The caller owns uniqueness.
    explicit doc(std::uint64_t actor_id);

    doc(const doc&) = delete;
    doc& operator=(const doc&) = delete;
    doc(doc&&) noexcept;
    doc& operator=(doc&&) noexcept;
    ~doc();

    std::uint64_t actor_id() const noexcept;
    // Current Lamport clock: >= every lamport in the op log.
    std::uint64_t clock() const noexcept;
    // Number of applied ops in the log.
    std::size_t op_count() const noexcept;
    // Ops received but not yet applicable (a dependency is missing).
    // They are retried on every load().
    std::size_t pending_count() const noexcept;

    // -- mutations: each creates one op, applies it locally, appends
    // it to the log. `parent` must resolve to a map (put family) or a
    // list (insert family) in the visible tree.
    //
    // put/insert carry scalars only (null/bool/int/double/string);
    // containers and counters have their own ops below.
    [[nodiscard]] std::error_code put(const path& parent, const std::string& key,
                        const value& scalar);
    [[nodiscard]] std::error_code put_counter(const path& parent, const std::string& key);
    [[nodiscard]] std::error_code make_map(const path& parent, const std::string& key);
    [[nodiscard]] std::error_code make_list(const path& parent, const std::string& key);
    // Insert at `index` in the visible list; index == size appends.
    [[nodiscard]] std::error_code insert(const path& parent, std::size_t index,
                           const value& scalar);
    [[nodiscard]] std::error_code insert_counter(const path& parent, std::size_t index);
    [[nodiscard]] std::error_code make_map_at(const path& parent, std::size_t index);
    [[nodiscard]] std::error_code make_list_at(const path& parent, std::size_t index);
    // Move the visible element at index `from` of the list at
    // `list` so it ends at visible index `to`; its whole subtree
    // (a container element's contents, and elements anchored
    // behind it) travels with it. from == to succeeds and
    // creates no op. An index at or past the list's size is
    // invalid_argument; a path that is not a list (a text node
    // included) is type_mismatch. Concurrent moves of the same
    // element resolve last-writer-wins on the op id, like every
    // other conflict; a move of a deleted element still records
    // (the element stays deleted). Undoing a move moves the
    // element back behind its previous anchor.
    [[nodiscard]] std::error_code move(const path& list, std::size_t from,
                                       std::size_t to);
    // Remove the map entry or list element at `target` (not the root).
    [[nodiscard]] std::error_code remove(const path& target);
    // Add `delta` to the counter at `target` (may be negative).
    [[nodiscard]] std::error_code increment(const path& target, std::int64_t delta);

    // -- text: a node kind with character-level merging --
    // A text node reads back as a plain string via get()/dump(); it
    // is not a value kind. Indices and lengths are Unicode scalar
    // values (code points) over UTF-8 storage, never byte indices,
    // so an index can never land inside a multi-byte sequence.
    // insert_text inserts the whole run as ONE op (concurrent
    // inserts at different positions both survive); delete_text
    // deletes a range as ONE op (it tombstones only the characters
    // that existed when it was created — a concurrent insert inside
    // the range survives). Invalid UTF-8 is invalid_argument. An
    // empty insert, or a delete of length 0, succeeds and creates
    // no op. An index past the end is invalid_argument; a delete
    // length running past the end is clamped to the end.
    [[nodiscard]] std::error_code make_text(const path& parent, const std::string& key);
    [[nodiscard]] std::error_code make_text_at(const path& parent, std::size_t index);
    [[nodiscard]] std::error_code insert_text(const path& target, std::size_t index,
                                std::string_view text);
    [[nodiscard]] std::error_code delete_text(const path& target, std::size_t index,
                                std::size_t length);

    // -- reads --
    // Snapshot of the visible subtree at `target` (empty path = root).
    [[nodiscard]] std::error_code get(const path& target, value& out) const;
    // Canonical text form of the whole visible tree, for tests and
    // debugging. Deterministic: same state, same bytes.
    [[nodiscard]] std::error_code dump(std::string& out) const;

    // -- transactions --
    // Begin a multi-op transaction (see `transaction`). While one is
    // open, a second begin returns a transaction whose every method
    // returns errc::transaction_open.
    transaction begin_transaction();

    // -- undo / redo --
    // Undo and redo are local, per-doc operations: the undo and redo
    // stacks live in this doc instance only and are never synced.
    // undo() appends inverse ops to the op log (it never deletes
    // history): peers see ordinary ops, so sync, save/load and
    // patches work unchanged. One undo step is one local op, or one
    // committed transaction group (a group undoes as a whole, never
    // half). Only this doc's own ops are undoable — a remote op is
    // never undone by my undo().
    //
    // Each member of a step is inverted only if the current visible
    // state still reflects that op's effect: if a peer has since
    // changed the same spot, the member is skipped and the peer's
    // edit is never clobbered. If at least one member inverted, the
    // step moves to the redo stack (redo re-applies the inverted
    // members, under the same rule, in original order); if none
    // inverted, undo() returns nothing_to_undo and the step is
    // dropped. Undoing a list remove restores the element with its
    // original identity, so a peer's concurrent edit inside the
    // removed subtree reappears.
    //
    // Any new local mutation clears the redo stack; remote ops
    // applied by load() do not. load_snapshot() and compact() clear
    // both stacks. undo() and redo() while a transaction is open
    // return transaction_open.
    [[nodiscard]] std::error_code undo();
    [[nodiscard]] std::error_code redo();
    bool can_undo() const noexcept;
    bool can_redo() const noexcept;

    // -- sync & persistence (implemented in the next step) --
    // actor -> its chain head (latest applied lamport + that
    // op's hash). Ops chain per actor — each op names its
    // actor's previous op and applies only on top of it — so a
    // head also means every earlier op from that actor is
    // reflected here, and two docs with equal state vectors
    // hold the same ops.
    [[nodiscard]] std::error_code state_vector(crdt::state_vector& out) const;
    // Serialize the whole op log.
    [[nodiscard]] std::error_code save(std::vector<std::uint8_t>& out) const;
    // Serialize the ops the peer (at `since`) does not have yet.
    // Returns needs_snapshot (writing nothing) when the peer
    // cannot be caught up from the log: it is behind the pruned
    // frontier, or its head for some actor is not on this doc's
    // chain (the streams forked, e.g. through corruption) — send
    // that peer a snapshot instead.
    [[nodiscard]] std::error_code save_incremental(
        const crdt::state_vector& since, std::vector<std::uint8_t>& out) const;
    // Apply serialized ops. Duplicate ops are ignored; ops
    // whose dependencies are missing are buffered and retried on
    // the next load(). Malformed bytes are a clean bad_data
    // error, as is a stream that forks an actor's chain or
    // carries a different op under an id this doc already holds
    // (corruption the op hashes detect); ops from such a stream
    // that arrived before the corrupt one may already have
    // applied.
    [[nodiscard]] std::error_code load(const std::uint8_t* data, std::size_t size);
    [[nodiscard]] std::error_code load(const std::vector<std::uint8_t>& bytes);

    // -- snapshots and compaction --
    // A snapshot is the doc's current applied state in one buffer:
    // the materialized node graph plus the state-vector frontier at
    // snapshot time. It carries applied state ONLY — ops received
    // but not yet applicable (pending) are not in it. A peer that
    // loads it takes the snapshot as its new base and replays
    // its own ops above the frontier on top (see load_snapshot);
    // later incremental sync continues from the frontier. Snapshots are a
    // different format from op logs and need a reader of this
    // version or later; an older reader rejects snapshot bytes with
    // bad_data. A snapshot never cuts a transaction group: groups
    // in the log are complete, and the snapshot materializes their
    // effects.
    [[nodiscard]] std::error_code snapshot(std::vector<std::uint8_t>& out) const;
    // Replace this doc's state with the snapshot's, atomically.
    // Ops this doc holds that the snapshot does not cover — log
    // ops above its frontier, and pending ops — are replayed on
    // top of the snapshot state, so local work newer than the
    // snapshot survives the load; ops at or below the frontier
    // are already reflected in the snapshot and drop with the
    // old log. A snapshot whose frontier is behind this doc's
    // absorbed frontier (from compact or an earlier snapshot),
    // or whose frontier head for some actor disagrees in hash
    // with the absorbed head at the same lamport, is rejected
    // with invalid_argument: absorbed ops live only in the
    // materialized state, and such a snapshot would lose or
    // fork them. On malformed bytes (including a snapshot whose
    // integrity hash does not verify) returns bad_data and
    // changes nothing. Fails with transaction_open while
    // a transaction is open on this doc.
    [[nodiscard]] std::error_code load_snapshot(const std::uint8_t* data, std::size_t size);
    [[nodiscard]] std::error_code load_snapshot(const std::vector<std::uint8_t>& bytes);
    // Prune the op log and tombstoned nodes against a frontier the
    // app asserts is stable: every peer has applied everything at
    // or below it. An op is pruned when its (Lamport, actor) is at
    // or below the frontier for its actor; a transaction group is
    // pruned only when ALL its members are (a partial group must
    // never be delivered). A tombstoned node or subtree is dropped
    // when the op that created it is at or below the frontier. An
    // op arriving later with an id at or below the pruned frontier
    // is already reflected in the state and is ignored as a
    // duplicate. If any frontier entry is beyond this doc's state
    // vector for that actor (including an actor this doc has never
    // seen), names a lamport that is not a position on that
    // actor's chain, or carries a hash that disagrees with the
    // op at that position, returns invalid_argument and prunes
    // nothing. (A hash of 0 names only the lamport and is
    // accepted on the lamport alone.)
    // Compacting an already-compacted doc is a no-op success.
    // After compaction, save() writes the pruned log only, and
    // save_incremental() for a peer behind the pruned frontier
    // returns needs_snapshot: send that peer a snapshot instead.
    [[nodiscard]] std::error_code compact(
        const crdt::state_vector& stable_frontier);

    // -- change observation --
    // Drain the visible-effect patches accumulated since the last
    // drain, in apply order. Both local mutations and remote ops
    // applied by load() are reported here, and only here, so a patch
    // is never reported twice. Draining clears the queue; a second
    // drain with no intervening change returns an empty vector.
    // Undrained patches are retained (one record per applied op, the
    // same order of magnitude as the op log itself), so drain
    // regularly in a long-lived process. compact() drops the
    // undrained patches for the ops it prunes; drain before
    // compacting if you need them.
    [[nodiscard]] std::error_code take_patches(std::vector<patch>& out);

private:
    struct impl;
    std::unique_ptr<impl> impl_;
    friend class transaction;
};

}  // namespace crdt
