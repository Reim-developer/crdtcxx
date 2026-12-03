#include "crdtcxx/doc.hxx"

#include "crdtcxx/value.hxx"
#include "arena.hxx"
#include "internal.hxx"
#include "op_log.hxx"

#include <algorithm>
#include <charconv>
#include <functional>
#include <limits>
#include <map>
#include <new>
#include <random>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

namespace crdt {
namespace {

template <typename F>
std::error_code guard(F&& f) noexcept {
    try {
        return f();
    } catch (const std::bad_alloc&) {
        return make_error_code(errc::no_memory);
    } catch (...) {
        return make_error_code(errc::internal_error);
    }
}

std::uint64_t random_actor_id() {
    std::random_device rd;
    std::mt19937_64 rng(rd());
    std::uint64_t id = 0;
    while (id == 0) {
        id = rng();
    }
    return id;
}

detail::payload payload_from_value(const value& v) {
    detail::payload p;
    switch (v.type()) {
        case value::kind::null: p.tag = detail::payload_tag::null; break;
        case value::kind::boolean:
            p.tag = detail::payload_tag::boolean;
            p.scalar = std::get<bool>(v.data);
            break;
        case value::kind::integer:
            p.tag = detail::payload_tag::integer;
            p.scalar = std::get<std::int64_t>(v.data);
            break;
        case value::kind::real:
            p.tag = detail::payload_tag::real;
            p.scalar = std::get<double>(v.data);
            break;
        case value::kind::string:
            p.tag = detail::payload_tag::string;
            p.scalar = std::get<std::string>(v.data);
            break;
        case value::kind::counter: p.tag = detail::payload_tag::counter; break;
        case value::kind::map: p.tag = detail::payload_tag::map; break;
        case value::kind::list: p.tag = detail::payload_tag::list; break;
    }
    return p;
}

value value_from_payload(const detail::payload& p) {
    switch (p.tag) {
        case detail::payload_tag::null: return value{};
        case detail::payload_tag::boolean: return value{std::get<bool>(p.scalar)};
        case detail::payload_tag::integer: return value{std::get<std::int64_t>(p.scalar)};
        case detail::payload_tag::real: return value{std::get<double>(p.scalar)};
        case detail::payload_tag::string: return value{std::get<std::string>(p.scalar)};
        case detail::payload_tag::counter: return value::counter(0);
        case detail::payload_tag::map: return value{value::map{}};
        case detail::payload_tag::list: return value{value::list{}};
        case detail::payload_tag::text: return value{std::string{}};
    }
    return value{};
}

// Difference of two clamped counter values, without signed overflow:
// the mathematical result always fits in int64 (a single op moves the
// sum by at most its own delta), but the subtraction itself must not
// overflow, so do it in unsigned arithmetic and convert back.
std::int64_t clamped_diff(std::int64_t after, std::int64_t before) noexcept {
    const std::uint64_t diff = static_cast<std::uint64_t>(after) -
                               static_cast<std::uint64_t>(before);
    if (diff == (std::uint64_t{1} << 63))
        return (std::numeric_limits<std::int64_t>::min)();
    if (diff < (std::uint64_t{1} << 63))
        return static_cast<std::int64_t>(diff);
    return -static_cast<std::int64_t>((~diff) + 1);
}

patch_kind put_kind(detail::payload_tag tag) {
    switch (tag) {
        case detail::payload_tag::map: return patch_kind::make_map;
        case detail::payload_tag::list: return patch_kind::make_list;
        case detail::payload_tag::counter: return patch_kind::make_counter;
        case detail::payload_tag::text: return patch_kind::make_text;
        default: return patch_kind::put;
    }
}

patch_kind insert_kind(detail::payload_tag tag) {
    switch (tag) {
        case detail::payload_tag::map: return patch_kind::make_map;
        case detail::payload_tag::list: return patch_kind::make_list;
        case detail::payload_tag::counter: return patch_kind::make_counter;
        case detail::payload_tag::text: return patch_kind::make_text;
        default: return patch_kind::insert;
    }
}

// The node kind a payload tag creates, for container/counter/text
// payloads; false for scalars (no node). Used by the group overlay
// (see doc_core::impl::overlay_add).
bool node_kind_for_tag(detail::payload_tag tag, detail::node::kind& kind) {
    switch (tag) {
        case detail::payload_tag::map: kind = detail::node::kind::map; return true;
        case detail::payload_tag::list: kind = detail::node::kind::list; return true;
        case detail::payload_tag::counter: kind = detail::node::kind::counter; return true;
        case detail::payload_tag::text: kind = detail::node::kind::text; return true;
        default: return false;
    }
}

// The payload tag for a node kind (the reverse of
// node_kind_for_tag). Used by undo: a restore op carries the
// restored child's kind tag.
detail::payload_tag tag_for_node_kind(detail::node::kind kind) {
    switch (kind) {
        case detail::node::kind::map: return detail::payload_tag::map;
        case detail::node::kind::list: return detail::payload_tag::list;
        case detail::node::kind::counter: return detail::payload_tag::counter;
        case detail::node::kind::text: return detail::payload_tag::text;
    }
    return detail::payload_tag::null;
}

// One staged mutation in a transaction: what to do, with the
// arguments as the caller gave them. Totals (counter_inc) and
// target character ids (text_delete) are recomputed at commit time,
// never stored — the doc may have changed between staging and
// commit, so a stored total or target id could be stale. `target`
// is the path argument: the parent for put/insert, the target for
// remove/increment/text.
struct intent {
    enum class kind : std::uint8_t { put, insert, remove, increment, insert_text, delete_text, move };
    kind k = kind::put;
    path target;
    std::string key;  // put family
    std::size_t index = 0;  // insert family / text ops / move: from
    std::size_t to_index = 0;  // move: destination index
    detail::payload data;  // put/insert payload (tag picks counter/map/list/text)
    std::int64_t delta = 0;  // increment
    std::string text;  // insert_text run
    std::size_t length = 0;  // delete_text length
};

std::string quote_string(const std::string& s) {
    static const char* k_hex = "0123456789abcdef";
    std::string out;
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20 || c >= 0x7f) {
                    out += "\\u00";
                    out += k_hex[(c >> 4) & 0xF];
                    out += k_hex[c & 0xF];
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
    return out;
}

std::string canonical(const value& v) {
    switch (v.type()) {
        case value::kind::null: return "null";
        case value::kind::boolean: return std::get<bool>(v.data) ? "true" : "false";
        case value::kind::integer: return std::to_string(std::get<std::int64_t>(v.data));
        case value::kind::real: {
            char buf[64];
            const auto res = std::to_chars(buf, buf + sizeof(buf), std::get<double>(v.data));
            return std::string(buf, res.ptr);
        }
        case value::kind::string: return quote_string(std::get<std::string>(v.data));
        case value::kind::counter:
            return "counter(" + std::to_string(std::get<counter_value>(v.data).value) + ")";
        case value::kind::map: {
            std::string out = "{";
            bool first = true;
            for (const auto& [k, val] : std::get<value::map>(v.data)) {
                if (!first) out += ",";
                first = false;
                out += quote_string(k);
                out += ":";
                out += canonical(val);
            }
            out += "}";
            return out;
        }
        case value::kind::list: {
            std::string out = "[";
            bool first = true;
            for (const value& item : std::get<value::list>(v.data)) {
                if (!first) out += ",";
                first = false;
                out += canonical(item);
            }
            out += "]";
            return out;
        }
    }
    return "null";
}

}  // namespace

namespace detail {

std::int64_t saturating_add(std::int64_t a, std::int64_t b) noexcept {
    if (b > 0 && a > (std::numeric_limits<std::int64_t>::max)() - b) {
        return (std::numeric_limits<std::int64_t>::max)();
    }
    if (b < 0 && a < (std::numeric_limits<std::int64_t>::min)() - b) {
        return (std::numeric_limits<std::int64_t>::min)();
    }
    return a + b;
}

// Clamp the exact 128-bit sum (hi * 2^64 + lo) once to the int64
// range. The clamp happens once, after an exact accumulation, and
// never as a saturating fold: saturating addition is not
// associative, so folding it over the hash table's iteration order
// made the value depend on the order ops were applied — a doc
// loaded from the wire (ops in wire order) and the same doc
// reloaded from its own save (ops in log order, sorted by op id)
// disagreed on a counter whose true sum overflows int64 (found by
// libFuzzer: the true sum is below INT64_MIN, but the fold reported
// INT64_MIN + 5, then INT64_MIN + 3 after a reload). Accumulate
// the exact sum — now incrementally in the node's sum_hi/sum_lo,
// which exact 128-bit addition keeps equal to the iterated sum
// regardless of order — and clamp once at the end.
std::int64_t clamp_128(std::int64_t hi, std::uint64_t lo) noexcept {
    const std::int64_t max = (std::numeric_limits<std::int64_t>::max)();
    const std::int64_t min = (std::numeric_limits<std::int64_t>::min)();
    if (hi > 0) return max;
    if (hi == 0) {
        if (lo > static_cast<std::uint64_t>(max)) return max;
        return static_cast<std::int64_t>(lo);
    }
    if (hi == -1) {
        // value = lo - 2^64: in range exactly when lo >= 2^63.
        if (lo < (std::uint64_t{1} << 63)) return min;
        return static_cast<std::int64_t>(lo);
    }
    return min;  // hi < -1: the sum is below INT64_MIN
}

// Add/subtract a signed 64-bit value to/from the exact 128-bit
// (hi, lo) accumulator. Both are exact — no overflow, no rounding
// — so the running sum in a counter node always equals the sum the
// old slot-iterating counter_value() computed. Portable, no
// __int128, which MSVC lacks.
void add_i64_to_128(std::int64_t& hi, std::uint64_t& lo, std::int64_t v) noexcept {
    const std::uint64_t uv = static_cast<std::uint64_t>(v);
    const std::uint64_t next_lo = lo + uv;
    hi += (v < 0 ? -1 : 0) + (next_lo < lo ? 1 : 0);
    lo = next_lo;
}

void sub_i64_from_128(std::int64_t& hi, std::uint64_t& lo, std::int64_t v) noexcept {
    const std::uint64_t uv = static_cast<std::uint64_t>(v);
    const std::uint64_t next_lo = lo - uv;
    hi -= (v < 0 ? -1 : 0) + (next_lo > lo ? 1 : 0);
    lo = next_lo;
}

std::int64_t node::counter_value() const {
    return clamp_128(sum_hi, sum_lo);
}

}  // namespace detail

struct detail::doc_core::impl {
    std::uint64_t actor_id = 0;
    std::uint64_t clock = 0;
    // Lamport of this actor's most recent op reflected in this
    // doc (issued here, or the snapshot frontier for this actor
    // after a snapshot load). The next locally issued op names
    // it as its chain predecessor.
    std::uint64_t own_last_ = 0;
    // Hash of that same op (0 when there is none, or when it
    // arrived through a pre-hash snapshot frontier).
    std::uint64_t own_last_hash_ = 0;
    // Per-actor chain heads: the latest applied op per actor,
    // seeded from the pruned frontier and advanced by record()
    // for every applied op. This is the state vector, kept
    // incrementally because the chain check consults the head
    // for every op it validates.
    std::map<std::uint64_t, detail::chain_head> heads_;
    // Bulk-allocation hooks (arena + op log). Declared
    // before log_/arena_ so it is initialized first and
    // destroyed last.
    detail::alloc_hooks hooks_;
    // Applied ops, one chain per actor (see op_log.hxx). The
    // merged op-id order save() writes is what makes two
    // replicas' saved bytes identical (the convergence test
    // checks byte identity).
    detail::op_log log_;
    // Bump arena for nodes (and, below, list elements): one 64 KiB
    // block holds ~280 nodes, so node creation is a pointer bump
    // instead of a malloc. Declared first so its destructor runs
    // last; ~impl() below destroys the nodes and clears the arena
    // explicitly. Nodes are destroyed (their members freed) before
    // the arena's blocks are released.
    detail::arena arena_;
    detail::flat_map<detail::op_id, detail::node*, detail::op_id_hash> nodes_;
    std::vector<detail::op> pending_;
    std::unordered_set<detail::op_id, detail::op_id_hash> pending_ids_;
    // Set when ingest or its pending retry drops an op or group
    // as malformed (a forked chain link, a corrupt member):
    // ingest_ops reports it as bad_data so a corrupt stream is
    // visible to the caller instead of silently absorbed.
    bool dropped_malformed_ = false;

    // Groups received in part: group id -> {size, held, satisfied}.
    // A grouped op is buffered in pending_ (never applied alone);
    // when held + satisfied == size the group is complete and
    // retry_pending() applies it atomically. `held` counts the
    // members currently in pending_; `satisfied` lists members
    // counted without buffering because their effect is already
    // in the state (a below-frontier member a snapshot or compact
    // already reflected — see doc_core::load): they complete the group
    // without applying again, and are never recorded. Members
    // enter the log only atomically with the whole group, so an
    // incomplete group has no log members. A member whose group
    // size disagrees with the size already held is malformed and
    // dropped on arrival (see doc_core::load).
    struct group_state {
        std::uint32_t size = 0;
        std::uint32_t held = 0;
        std::vector<detail::op_id> satisfied;
    };
    std::map<detail::op_id, group_state> groups_;

    // The pruned frontier: actor -> chain head whose effects are
    // already reflected in the materialized state (from
    // compact() or a loaded snapshot). Ops at or below it are
    // duplicates when they arrive (see doc_core::load). Empty — all
    // zeros — until the doc is compacted or loaded from a snapshot.
    std::map<std::uint64_t, detail::chain_head> pruned_frontier_;
    // Generation: bumped by compact() and load_snapshot(). The
    // transaction's fast path trusts the staging validation only
    // while the op count AND the generation are unchanged —
    // compact() shrinks the log, so the count alone is no longer a
    // sound "changed" watermark.
    std::uint64_t generation_ = 0;
    // Link epoch: bumped whenever an op breaks or heals an
    // existing holder link (a winning put replacing a child, a
    // remove/restore toggling a link that holds a node, a restore
    // re-homing a node) and by compact(). Holder-chain
    // verification stamps on nodes (see record_patch) are trusted
    // only while they carry the current epoch, so a bump
    // invalidates every stamp at once. Pure creations — a put
    // into a fresh entry, a new list element — break no existing
    // link and do not bump, which is what makes loading a deep
    // nesting chain linear instead of quadratic.
    std::uint64_t link_epoch_ = 1;
    void invalidate_chains() { ++link_epoch_; }
    // Nodes dropped by compact(): tombstoned subtree roots and
    // their descendants, plus nodes an op created into a pruned
    // parent. The node table has no erase, so a dropped node stays
    // in it with its members freed; find_node() treats an id in
    // this set as absent, and validate_op/apply_op take the pruned
    // path for ops acting on one.
    detail::flat_set<detail::op_id, detail::op_id_hash> pruned_nodes_;
    // Every element id present in the state (insert-only:
    // elements outlive their visibility in the node tables,
    // and a stale entry only keeps a crafted reference
    // pending instead of no-oping). Lets is_pruned tell a
    // scalar element's id from a dropped node's id.
    detail::flat_set<detail::op_id, detail::op_id_hash>
        element_ids_;
    // Node ids some holder currently marks as a husk (compact()
    // marked them, or a snapshot carried the marks). A husk's
    // node may come back only through its own holder — its
    // creation op re-delivered there, or a restore naming it —
    // so bad_node_creation consults this set to reject a
    // creation op that reuses a husk id at a different holder.
    // Entries leave the set when the node materializes
    // (create_node); a husk overwritten at its holder keeps its
    // entry, which only makes the rejection more conservative.
    std::unordered_set<detail::op_id, detail::op_id_hash> husk_ids_;
    // For map husks, the holder that marked them: node id ->
    // (parent node id, key). A creation op materializing a
    // husked node links the node's holder here, not at the
    // holder the op claims: the node may have been re-homed
    // by a restore after its creation, and linking it back to
    // the creation holder would rewire the chain its patches
    // resolve through. (List husks need no entry: the element
    // is the holder, and it is found through the parent.)
    std::map<detail::op_id, std::pair<detail::op_id, std::string>>
        husk_holders_;

    // True while a transaction is open on this doc (see
    // doc_core::begin_transaction). The transaction clears it on commit
    // or discard; a second begin while it is set fails.
    bool tx_open_ = false;

    // One undoable local mutation: what to invert, and the pre-image
    // needed to invert it exactly. A step is a vector of members
    // (one per op, in apply order); a committed transaction group is
    // one step. Remote ops never create members: only the *_impl
    // mutation methods append them, and load()/retry_pending() apply
    // ops directly.
    struct undo_member {
        detail::op_id orig{};  // the op being inverted
        detail::op_kind kind = detail::op_kind::map_put;
        detail::op_id parent{};  // parent node id (map/list/text ops)
        std::string key;         // map ops
        detail::op_id target{};  // list ops: element id;
                                 // counter_inc: counter id
        detail::op_id after{};   // list_insert/text_insert anchor;
                                 // list_move: destination anchor
        detail::op_id pre_anchor{};  // list_move: the claim anchor
                                     // before the move (the undo
                                     // moves back behind it)
        detail::payload payload;  // map_put/list_insert value
        detail::op_id node = detail::k_root_id;  // container node the
                                 // op created (put/insert), if any
        // Map pre-image: what the entry held before the op.
        bool pre_absent = true;  // entry was absent or removed
        detail::payload pre_scalar;  // valid when pre is a scalar
        detail::op_id pre_child = detail::k_root_id;  // valid when
                                 // pre is a child node
        // Counter pre/post image: my slot total, and the clamped
        // value, before and after the op.
        std::int64_t pre_total = 0;
        std::int64_t post_total = 0;
        std::int64_t post_value = 0;
        // text_insert: the characters this op created.
        std::uint64_t text_base = 0;
        std::size_t text_n = 0;
        // Copies of this run's characters, made when undoing a
        // delete of them: undoing the delete re-inserts the run
        // as new characters, and undoing the insert must delete
        // those copies too, or they survive as a ghost of the run.
        std::vector<detail::op_id> text_extra;
        // Redo map for a rebuilt text_insert member: each
        // character the redo re-created, from the id it had at
        // undo time to the id the redo gave it. A later redo of
        // a delete of this run resolves its (now dead) targets
        // through this map, so the delete re-applies to the
        // re-created characters instead of being skipped.
        std::vector<std::pair<detail::op_id, detail::op_id>> text_remap;
        // text_delete: the deleted run, in order, with its anchor.
        std::vector<detail::op_id> text_targets;
        std::string text_run;
        detail::op_id text_after = detail::k_root_id;
    };
    using undo_step = std::vector<undo_member>;

    // One character live when a text insert was undone, with the
    // visible character before it: redoing the insert re-inserts
    // exactly these characters, at these places, so a peer's
    // concurrent delete or insert is not undone by the redo. In
    // visible order; consecutive entries whose predecessor is the
    // previous entry form one run at redo time.
    struct text_char_record {
        std::string ch;  // one UTF-8 character
        detail::op_id orig{};  // the character's id at undo time
        detail::op_id pred{};  // visible predecessor then
                              // (k_root_id when first)
    };

    // One member of a redo step: the undo member it re-applies, the
    // inverse op the undo created (the redo guard checks the state
    // still reflects it), and the counter state after the undo.
    struct redo_member {
        undo_member undo;
        detail::op_id inverse{};
        std::int64_t undo_value = 0;  // counter value after the undo
        std::int64_t undo_total = 0;  // my slot total after the undo
        // text_insert redo: the characters live at undo time (see
        // above). Empty when the member predates this recording,
        // or when the insert had no live characters to record.
        std::vector<text_char_record> text_deleted;
    };
    using redo_step = std::vector<redo_member>;

    // The undo and redo stacks. Per-doc-instance and local: never
    // synced, never in a save. load_snapshot() swaps in a fresh
    // impl (empty stacks); compact() clears both (see below).
    std::vector<undo_step> undo_stack_;
    std::vector<redo_step> redo_stack_;
    undo_step pending_undo_;  // members of the step being built

    // Close the step being built (a local mutation created ops) and
    // clear the redo stack: a new local mutation makes the redo
    // stack stale. `before` is the log size before the mutation; a
    // mutation that created no op (an empty insert/delete) clears
    // nothing. Called by the public mutation methods and by
    // transaction::commit, never by the *_impl methods (a
    // transaction's intents must close as ONE step, at commit).
    void note_local_mutation(std::size_t before) {
        if (!pending_undo_.empty()) {
            undo_stack_.push_back(std::move(pending_undo_));
            pending_undo_.clear();
        }
        if (log_.size() > before) redo_stack_.clear();
    }

    // One queued visible-effect patch, in minimal form. The hot
    // path stores ONLY what cannot be recovered at drain time:
    //   - op: the op's id. Its kind, key, payload and parent chain
    //     all come from the op log when take_patches() converts the
    //     record (compact() drops the record before pruning its
    //     op, so the op is always there at drain time).
    //   - list_index: list/text ops only — the element's visible
    //     index at apply time. Indices shift as the list changes,
    //     so they must be captured now.
    //   - extra: ONE 64-bit kind-specific slot, interpreted by the
    //     op kind at drain time (see take_patches):
    //       counter_inc: the change in the clamped counter value
    //         (i64 bits), computed at apply time from the counter's
    //         running sum (O(1)); it cannot be recovered at drain
    //         time without replaying the counter's history.
    //       text_delete: the run length (u32) — the number of
    //         characters this record's run actually tombstoned. A
    //         delete's targets may already be dead (a concurrent
    //         delete got there first), so the count is not
    //         derivable from the op at drain time; it has to be
    //         captured here, per run (see apply_op). The wire
    //         format already caps a delete op at 2^32-1 targets,
    //         so a u32 cannot truncate a legal op.
    //       text_insert: the run's slice of the op's run string —
    //         text_begin in the low 32 bits, text_count in the
    //         high 32. A concurrent insert splits one op's run
    //         into several patches, and each patch's new_value is
    //         only its own slice; the slice is recovered at drain
    //         time from the op's string (see take_patches).
    //       everything else: 0.
    //   - idx_begin/idx_count: the slice of patch_indices_ holding
    //     the apply-time visible indices of the list-held ancestors
    //     of the changed node, bottom-up. Map-held ancestors need
    //     no entry: their keys come from the op log at drain time.
    // The record is 40 bytes and trivially copyable, and it MUST
    // stay that size: growing it to 56 bytes (a separate u64 count
    // plus two u32 text fields) cost MapPutNew 13% (280 -> 316
    // ns/put, reproduced 8/8 alternating runs, fully recovered by
    // shrinking it back to 40) — the mutation hot path pays for
    // every byte of the record. Records live in fixed-size blocks
    // (see patch_blocks_): a record is written once and never
    // moved. A plain vector would reallocate by doubling and
    // move-construct every record on each growth — measured
    // 2026-11-30 at ~190 ns per push for the old 96-byte
    // string/variant record, and still ~2x40 bytes copied per
    // record amortised for a trivially copyable one.
    struct patch_record {
        detail::op_id op;
        std::uint64_t list_index = 0;
        std::uint64_t extra = 0;
        std::uint32_t idx_begin = 0;
        std::uint32_t idx_count = 0;
    };
    static_assert(sizeof(patch_record) == 40,
                  "patch_record must stay 40 bytes: 56 bytes cost "
                  "MapPutNew 13% (see the comment above)");
    static_assert(std::is_trivially_copyable_v<patch_record>,
                  "patch_record must stay trivially copyable: the "
                  "mutation hot path pays for every copy");
    static constexpr std::size_t kPatchBlockSize = 1024;
    std::vector<std::unique_ptr<patch_record[]>> patch_blocks_;
    std::size_t patch_count_ = 0;  // records across all blocks

    std::size_t patch_size() const noexcept { return patch_count_; }

    void patch_push(patch_record rec) {
        // Allocate a block only when the write position runs past
        // the blocks kept by patch_clear(); a cleared queue reuses
        // its blocks from index 0, so the read order in
        // take_patches() always matches the write order.
        const std::size_t block = patch_count_ / kPatchBlockSize;
        if (block >= patch_blocks_.size())
            patch_blocks_.push_back(
                std::make_unique<patch_record[]>(kPatchBlockSize));
        patch_blocks_[block][patch_count_ % kPatchBlockSize] = rec;
        ++patch_count_;
    }

    void patch_clear() noexcept { patch_count_ = 0; }  // blocks kept, as vector::clear keeps capacity
    std::vector<std::uint64_t> patch_indices_;

    // Record one visible-effect patch for a change caused by `o`
    // at `base` (the container/counter the op acted on).
    // `list_index` is the apply-time visible index of the inserted
    // or removed element (list/text ops only, 0 otherwise).
    // `extra` is the kind-specific payload, packed into one u64
    // (see patch_record): the counter delta for counter_inc, the
    // run length for text_delete, text_begin | text_count << 32
    // for text_insert, 0 otherwise.
    //
    // `known_visible` is true only for local ops: every local
    // mutation resolves its target through the visible tree
    // (resolve_node/resolve_target check `removed` and index into
    // `visible_`), so the base node is provably visible and its
    // holder chain is intact. For those ops the walk only has to
    // COLLECT the list indices the drain cannot recover — a
    // map-held ancestor contributes no index (its key comes from
    // the op log at drain time), so map steps are skipped entirely
    // instead of touching the holder's entries table. That touch
    // is the cold cache line a root-level list insert otherwise
    // pays on every op (measured 2026-11-30: ListAppend -23%
    // without it). Remote ops (load, retry_pending) pass false:
    // their target may sit in an orphaned subtree, so the walk
    // verifies every link against the holder's current state and
    // records nothing when the effect is not visible.
    //
    // One delete op produces one record per contiguous run (see
    // apply_op), because a concurrent insert inside the deleted
    // range splits it — a single (index, length) cannot describe
    // a split range. One insert op also produces
    // one record per run, and each record's patch carries only its
    // own slice as new_value.
    // Stamp every node in `visited` (bottom-up, base first) as
    // chain-verified at the current epoch. `above_list` says
    // whether the chain above the topmost visited node passes
    // through a list holder.
    void stamp_chain(const std::vector<detail::node*>& visited,
                     bool above_list) const {
        bool list_above = above_list;
        for (auto it = visited.rbegin(); it != visited.rend(); ++it) {
            detail::node* n = *it;
            if (n->holder_node != nullptr &&
                n->holder_node->type == detail::node::kind::list)
                list_above = true;
            n->chain_list_above = list_above;
            n->chain_epoch = link_epoch_;
        }
    }

    // Collect the apply-time indices of the list holders on the
    // chain from `cur` (exclusive of cur's own holder step, which
    // the caller already collected) up to the root. Used when the
    // walk stops at a stamped node: the chain above it is
    // verified, but its list indices are apply-time values that
    // still have to be recorded.
    void collect_indices_above(detail::node* cur) {
        while (cur->holder_node != nullptr) {
            detail::node* holder = cur->holder_node;
            if (holder->type == detail::node::kind::list) {
                detail::node::list_element* el = cur->holder_element;
                patch_indices_.push_back(visible_index(
                    holder, el->parent, el->claim_stamp, el->id));
            }
            cur = holder;
        }
    }

    void record_patch(detail::node* base, const detail::op& o,
                      std::uint64_t list_index, bool known_visible,
                      std::uint64_t extra = 0) {
        const std::uint32_t begin =
            static_cast<std::uint32_t>(patch_indices_.size());
        bool visible = true;
        detail::node* cur = base;
        // Nodes verified by this walk, base first; stamped on
        // success so the next op into this chain stops at the
        // first stamped node instead of re-walking to the root.
        // Without the stamps, loading a log that nests N deep
        // costs O(N^2) holder-chain walks (measured: depth
        // 16000 loaded in 2.0 s, quadrupling per doubling).
        std::vector<detail::node*> visited;
        // The root is the only node with no holder; the loop ends
        // there without a root() lookup on the hot path.
        while (visible && cur->holder_node != nullptr) {
            if (!known_visible && cur->chain_epoch == link_epoch_) {
                // The chain above cur was verified at the current
                // epoch and no link has broken or healed since.
                // Only its list indices remain to collect.
                if (cur->chain_list_above) collect_indices_above(cur);
                break;
            }
            detail::node* holder = cur->holder_node;
            if (holder->type == detail::node::kind::map) {
                if (!known_visible) {
                    const auto* entry =
                        holder->entries.find(cur->holder_key);
                    if (entry == nullptr || entry->removed ||
                        entry->child != cur)
                        visible = false;
                }
            } else if (holder->type == detail::node::kind::list) {
                detail::node::list_element* el = cur->holder_element;
                if (el == nullptr) {
                    visible = false;
                } else if (!known_visible &&
                           (el->child != cur || el->tombstoned)) {
                    visible = false;
                } else {
                    patch_indices_.push_back(visible_index(
                        holder, el->parent, el->claim_stamp, el->id));
                }
            } else {
                visible = false;  // a counter or text node holds no node
            }
            if (visible) {
                visited.push_back(cur);
                cur = holder;
            }
        }
        if (!visible) {
            patch_indices_.resize(begin);  // drop the partial indices
            return;
        }
        stamp_chain(visited,
                    cur->holder_node != nullptr && cur->chain_list_above);
        const std::uint32_t count32 = static_cast<std::uint32_t>(
            patch_indices_.size() - begin);
        patch_push(patch_record{o.id, list_index, extra, begin,
                                count32});
    }

    explicit impl(detail::alloc_hooks hooks)
        : hooks_(hooks), log_(hooks), arena_(hooks) {
        auto* root = new (arena_.allocate(sizeof(detail::node),
                                         alignof(detail::node)))
            detail::node();
        root->type = detail::node::kind::map;
        root->id = detail::k_root_id;
        nodes_.insert(detail::k_root_id, root);
    }

    void set_hooks(detail::alloc_hooks hooks) noexcept {
        hooks_ = hooks;
        log_.set_hooks(hooks);
        arena_.set_hooks(hooks);
    }

    ~impl() {
        // Destroy the nodes (freeing their members' heap storage:
        // the entries/slots tables, the elements map, the visible
        // lists) before releasing the arena blocks the nodes
        // themselves sit in.
        for (auto& [id, n] : nodes_) {
            (void)id;
            n->~node();
        }
        arena_.clear();
    }

    // True when the node is gone for good: dropped by
    // compact() (see pruned_nodes_), even though its (emptied)
    // entry still sits in the node table — or absent at or
    // below the pruned frontier with no husk proof. The state
    // at the frontier is authoritative for that range (a
    // snapshot carries it, compact() computed it): a node the
    // state does not hold and no holder marks as a husk was
    // dropped, and ops acting on it no-op exactly as they do
    // on the doc that dropped it. Without this, a
    // snapshot-loaded doc pends such ops forever waiting for
    // a creation op every log has pruned.
    bool is_pruned(const detail::op_id& id) const {
        if (pruned_nodes_.contains(id)) return true;
        if (!below_frontier(id)) return false;
        if (husk_ids_.find(id) != husk_ids_.end()) return false;
        // Element ids share the id space with node ids (a
        // container element's id is its node's id); a scalar
        // element's id names no node, and ops acting on it
        // must pend as not_found, not no-op as pruned.
        if (element_ids_.contains(id)) return false;
        const auto* found = nodes_.find(id);
        return found == nullptr;
    }

    // The set-only half of is_pruned: the node was dropped by
    // this doc's own compact(). Creation-op checks use this
    // form: a creation op delivered for an absent
    // below-frontier node must still apply (it carries its
    // holder entry's LWW update), even though ops acting on
    // the node treat it as pruned until it materializes.
    bool is_pruned_node(const detail::op_id& id) const noexcept {
        return pruned_nodes_.contains(id);
    }

    detail::node* find_node(const detail::op_id& id) {
        if (is_pruned(id)) return nullptr;
        auto* found = nodes_.find(id);
        if (found == nullptr || (*found)->dropped_husk) return nullptr;
        return *found;
    }

    // find_node for op application: a retained husk subtree is
    // absent from the visible tree, but its contents are real
    // state — an op acting on it (a put into the husked map,
    // an increment of the husked counter) applies to those
    // contents exactly as it would on a doc that never
    // compacted, where the node sits present as an orphan.
    // Buffering such ops until a restore instead would stall
    // their actor's whole chain behind a materialization that
    // may never come, while uncompacted replicas apply them
    // at once. Visibility (dump, paths, patches) keeps using
    // find_node: the husk stays invisible until a restore or
    // duplicate creation op materializes it.
    detail::node* find_node_any(const detail::op_id& id) {
        if (is_pruned(id)) return nullptr;
        auto* found = nodes_.find(id);
        if (found == nullptr) return nullptr;
        return *found;
    }

    detail::node* root() { return nodes_.at(detail::k_root_id); }

    detail::node* create_node(const detail::op_id& id, detail::node::kind kind) {
        if (detail::node* existing = find_node(id)) return existing;
        husk_ids_.erase(id);  // materializing: no longer a husk
        husk_holders_.erase(id);
        // A retained husk subtree is reused as-is: clearing the
        // flag brings the node back with its contents.
        if (auto* found = nodes_.find(id);
            found != nullptr && (*found)->dropped_husk) {
            detail::node* n = *found;
            n->dropped_husk = false;
            n->type = kind;
            return n;
        }
        auto* n = new (arena_.allocate(sizeof(detail::node),
                                       alignof(detail::node)))
            detail::node();
        n->type = kind;
        n->id = id;
        nodes_.insert(id, n);
        return n;
    }

    std::uint64_t next_lamport() { return ++clock; }

    detail::op new_op(detail::op_kind kind) {
        detail::op o;
        o.kind = kind;
        o.id = {next_lamport(), actor_id};
        o.prev_lamport = own_last_;
        o.prev_hash = own_last_hash_;
        return o;
    }

    void record(detail::op&& o) {
        // The op is moved, never copied: its key string and payload
        // string (when heap-allocated) transfer into the log.
        // Callers apply first, then record, and never read the op
        // again, so the move is safe everywhere. A wire op
        // arrives with its hash already verified (or computed at
        // decode for pre-hash formats) and its fields unchanged
        // since, so only a locally built op — hash still 0 —
        // is sealed here. tag_group re-seals the members it
        // rewrites.
        if (!o.has_prev_hash && o.prev_lamport != 0) {
            // A version-2 op whose predecessor landed after
            // the ingest normalization ran: complete its
            // chain link from the head it is about to extend.
            const detail::chain_head head = chain_head_for(o.id.actor);
            if (head.lamport == o.prev_lamport && head.hash != 0) {
                o.prev_hash = head.hash;
                o.has_prev_hash = true;
                o.hash = 0;
            }
        }
        if (o.hash == 0) o.hash = detail::compute_op_hash(o);
        const detail::op_id id = o.id;
        const std::uint64_t hash = o.hash;
        log_.insert(std::move(o));
        if (id.lamport > clock) clock = id.lamport;
        detail::chain_head& head = heads_[id.actor];
        if (id.lamport > head.lamport) head = {id.lamport, hash};
        if (id.actor == actor_id && id.lamport > own_last_) {
            own_last_ = id.lamport;
            own_last_hash_ = hash;
        }
    }

    // The chain head an op from `actor` must build on: the
    // actor's latest applied op, or {0, 0} for an actor this
    // doc has never applied an op from.
    detail::chain_head chain_head_for(std::uint64_t actor) const {
        const auto it = heads_.find(actor);
        return it == heads_.end() ? detail::chain_head{} : it->second;
    }

    // Encode the whole op log (see doc_core::save). The transaction's
    // scratch docs are built from this.
    std::error_code save_to(std::vector<std::uint8_t>& out) const {
        detail::stream_encoder enc;
        enc.begin(static_cast<std::uint32_t>(log_.size()));
        log_.for_each([&](const detail::op& o) { enc.push(o); });
        out = enc.finish();
        return std::error_code{};
    }

    // Visible count of an element's subtree (itself, if live, plus
    // visible descendants), memoized per list version. Computed
    // iteratively (post-order over an explicit stack, so a 100k-deep
    // chain cannot overflow the call stack) and cached: within one
    // version each element's count is computed at most once, and a
    // chain's counts are never read at all (see visible_index), so
    // this costs nothing on append workloads.
    std::vector<detail::node::list_element*> count_scratch_;
    std::size_t subtree_count(detail::node* list, detail::node::list_element* el) {
        if (el->count_version == list->version) return el->count_cache;
        count_scratch_.clear();
        count_scratch_.push_back(el);
        for (std::size_t head = 0; head < count_scratch_.size(); ++head) {
            detail::node::list_element* cur = count_scratch_[head];
            for (detail::node::list_element* c : cur->children) {
                if (c->count_version != list->version) count_scratch_.push_back(c);
            }
        }
        // Pre-order above, so reverse is children-before-parents.
        for (auto it = count_scratch_.rbegin(); it != count_scratch_.rend(); ++it) {
            detail::node::list_element* cur = *it;
            if (cur->count_version == list->version) continue;
            std::size_t n = cur->tombstoned ? 0 : 1;
            for (detail::node::list_element* c : cur->children) n += c->count_cache;
            cur->count_cache = n;
            cur->count_version = list->version;
        }
        return el->count_cache;
    }

    // Sibling order key: descending by (claim stamp, element id).
    // True when `s` sorts before an element carrying the given
    // stamp/id pair. Stamps are op ids of the winning move (or
    // the element's own id before any move), so they are unique
    // per list and the order is total; the id tie-break only
    // keeps the comparison strict.
    static bool claim_key_before(const detail::node::list_element* s,
                                 const detail::op_id& stamp,
                                 const detail::op_id& id) noexcept {
        return stamp < s->claim_stamp ||
               (s->claim_stamp == stamp && id < s->id);
    }

    // Visible index of a child under `parent`: the position in the
    // list's visible sequence where an element with the given
    // claim stamp/id, placed under `parent`, belongs (for a new
    // element) or sits (for an existing one). RGA order is a
    // pre-order traversal with siblings by claim stamp descending,
    // so the index is the count of visible elements that precede
    // it: at each level, the visible subtrees of earlier-sorting
    // siblings plus 1 for each visible ancestor. The walk chases
    // parent pointers (O(depth), no map lookups) and reads a
    // subtree count only at a branch point: a chain's single
    // child is always the child on the path, so the scan breaks
    // before summing anything.
    std::size_t visible_index(detail::node* list, detail::node::list_element* parent,
                              const detail::op_id& stamp,
                              const detail::op_id& id) {
        std::size_t index = 0;
        detail::op_id cur_stamp = stamp;
        detail::op_id cur_id = id;
        detail::node::list_element* cur = parent;
        while (true) {
            const std::vector<detail::node::list_element*>* siblings =
                cur == nullptr ? &list->root_children : &cur->children;
            for (detail::node::list_element* s : *siblings) {
                if (!claim_key_before(s, cur_stamp, cur_id)) break;
                index += subtree_count(list, s);
            }
            if (cur == nullptr) break;
            if (!cur->tombstoned) index += 1;
            cur_stamp = cur->claim_stamp;
            cur_id = cur->id;
            cur = cur->parent;
        }
        return index;
    }

    // The element a claim names as parent (nullptr for the head).
    // The anchor element always exists — validation requires it
    // before a move applies, and elements are never erased from
    // the table — so a miss is defensive only.
    detail::node::list_element* claimed_parent(
        detail::node* list, const detail::node::list_element* el) {
        if (el->claim_anchor == detail::k_root_id) return nullptr;
        auto* found = list->elements.find(el->claim_anchor);
        return found == nullptr ? nullptr : *found;
    }

    // Rebuild one list's order from its claims, from scratch:
    // effective parents (a cycle in the claimed parents breaks
    // at its smallest-stamp member, which becomes a root child),
    // children vectors sorted by claim stamp descending, and
    // the visible sequence as their pre-order traversal. The
    // result depends only on the claim set, never on iteration
    // order, so every replica holding the same claims rebuilds
    // the same order. Used by snapshot loads and by moves that
    // form or break a cycle; plain inserts and acyclic moves
    // maintain the order incrementally instead.
    void rebuild_list_order(detail::node* list) {
        using element = detail::node::list_element;
        // Find the cycle victims: walk each element's claimed
        // parent chain; a chain that revisits a member of its
        // own walk is a cycle, and its smallest (stamp, id)
        // member is the victim whose effective parent is the
        // root. Every other member keeps its claimed parent, so
        // the cycle becomes a chain hanging off the victim.
        std::unordered_set<element*> victims;
        std::unordered_map<element*, std::uint8_t> state;
        std::vector<element*> walk;
        for (auto& [id, el] : list->elements) {
            (void)id;
            if (state.find(el) != state.end()) continue;
            walk.clear();
            element* cur = el;
            while (cur != nullptr && state.find(cur) == state.end()) {
                state.emplace(cur, std::uint8_t{1});
                walk.push_back(cur);
                cur = claimed_parent(list, cur);
            }
            if (cur != nullptr) {
                const auto mark = state.find(cur);
                if (mark != state.end() && mark->second == 1) {
                    // `cur` is on this walk's path: the cycle is
                    // the path segment starting at `cur`. The
                    // victim is its smallest (stamp, id): every
                    // other member sorts before it.
                    element* victim = cur;
                    bool in_cycle = false;
                    for (element* p : walk) {
                        if (p == cur) in_cycle = true;
                        if (in_cycle &&
                            claim_key_before(victim, p->claim_stamp,
                                             p->id))
                            victim = p;
                    }
                    victims.insert(victim);
                }
            }
            for (element* p : walk) state[p] = 2;
        }
        list->root_children.clear();
        for (auto& [id, el] : list->elements) {
            (void)id;
            el->children.clear();
        }
        for (auto& [id, el] : list->elements) {
            (void)id;
            el->parent = victims.find(el) != victims.end()
                             ? nullptr
                             : claimed_parent(list, el);
            std::vector<element*>* siblings =
                el->parent == nullptr ? &list->root_children
                                      : &el->parent->children;
            siblings->push_back(el);
        }
        const auto by_claim = [](const element* a, const element* b) {
            return claim_key_before(a, b->claim_stamp, b->id);
        };
        std::sort(list->root_children.begin(), list->root_children.end(),
                  by_claim);
        for (auto& [id, el] : list->elements) {
            (void)id;
            std::sort(el->children.begin(), el->children.end(), by_claim);
        }
        // The visible sequence: pre-order traversal, tombstoned
        // elements skipped but their children still traversed.
        list->visible_.clear();
        std::vector<element*> stack;
        for (auto it = list->root_children.rbegin();
             it != list->root_children.rend(); ++it)
            stack.push_back(*it);
        while (!stack.empty()) {
            element* el = stack.back();
            stack.pop_back();
            if (!el->tombstoned) list->visible_.push_back(el);
            for (auto it = el->children.rbegin();
                 it != el->children.rend(); ++it)
                stack.push_back(*it);
        }
        ++list->version;
    }

    // True when `el` sits on a cycle of claimed parents (its
    // claim chain leads back to itself).
    bool in_claimed_cycle(detail::node* list,
                          detail::node::list_element* el) {
        std::unordered_set<detail::node::list_element*> seen;
        detail::node::list_element* cur = el;
        while (true) {
            cur = claimed_parent(list, cur);
            if (cur == el) return true;
            if (cur == nullptr || !seen.insert(cur).second) return false;
        }
    }

    // True when following claimed parents from `from` reaches
    // `target` (so claiming `from` as target's parent would
    // close a cycle).
    bool claimed_chain_reaches(detail::node* list,
                               detail::node::list_element* from,
                               const detail::node::list_element* sought) {
        std::unordered_set<detail::node::list_element*> seen;
        detail::node::list_element* cur = from;
        while (cur != nullptr) {
            if (cur == sought) return true;
            if (!seen.insert(cur).second) return false;
            cur = claimed_parent(list, cur);
        }
        return false;
    }

    // Apply a winning list_move: install the new claim and put
    // the visible sequence back in claim order, recording the
    // move patches that transform the old sequence into the
    // new one. The common case touches no cycle: the element's
    // visible subtree is one contiguous segment of the
    // sequence, and the move relocates that segment (treap
    // split/merge). When the move forms, breaks, or reshapes a
    // cycle, another element's effective parent can change
    // with it (the cycle victim), so the whole list order is
    // rebuilt from the claims and the patch stream is the
    // segment-by-segment transform between the two sequences.
    void apply_move(detail::node* list, const detail::op& o,
                    detail::node::list_element* el, bool known_visible) {
        using element = detail::node::list_element;
        element* anchor_el =
            o.after == detail::k_root_id
                ? nullptr
                : *list->elements.find(o.after);
        const bool cycle =
            in_claimed_cycle(list, el) ||
            claimed_chain_reaches(list, anchor_el, el);
        if (cycle) {
            std::vector<element*> before;
            before.reserve(list->visible_.size());
            for (element* e : list->visible_) before.push_back(e);
            el->claim_stamp = o.id;
            el->claim_anchor = o.after;
            rebuild_list_order(list);
            // Transform `before` into the new sequence with
            // single-element moves: at each position, bring
            // the wanted element forward. The mirror applies
            // the patches in order, so each patch's indices
            // are in the coordinates of the sequence as the
            // previous patches left it.
            std::unordered_map<element*, std::size_t> pos;
            pos.reserve(before.size());
            for (std::size_t i = 0; i < before.size(); ++i)
                pos.emplace(before[i], i);
            std::size_t i = 0;
            for (element* want : list->visible_) {
                if (before[i] != want) {
                    const std::size_t j = pos[want];
                    record_patch(list, o, static_cast<std::uint64_t>(j),
                                 known_visible,
                                 static_cast<std::uint64_t>(i));
                    element* moved = before[j];
                    before.erase(before.begin() +
                                 static_cast<std::ptrdiff_t>(j));
                    before.insert(before.begin() +
                                      static_cast<std::ptrdiff_t>(i),
                                  moved);
                    for (std::size_t k = i; k <= j; ++k) pos[before[k]] = k;
                }
                ++i;
            }
            return;
        }
        // Acyclic: detach the element's visible segment, relink
        // the element under its new anchor, and merge the
        // segment back at its new position. The segment's
        // internal order cannot change (no descendant's claim
        // moved), and neither can the relative order of the
        // elements outside it.
        const std::size_t seg_pos =
            visible_index(list, el->parent, el->claim_stamp, el->id);
        const std::size_t seg_len = subtree_count(list, el);
        using seq = detail::node::visible_seq;
        element* head = nullptr;
        element* rest = nullptr;
        element* segment = nullptr;
        element* tail = nullptr;
        seq::split(list->visible_.root, seg_pos, head, rest);
        seq::split(rest, seg_len, segment, tail);
        std::vector<element*>* old_siblings =
            el->parent == nullptr ? &list->root_children
                                  : &el->parent->children;
        const auto at = std::find(old_siblings->begin(),
                                  old_siblings->end(), el);
        if (at != old_siblings->end()) old_siblings->erase(at);
        el->claim_stamp = o.id;
        el->claim_anchor = o.after;
        el->parent = anchor_el;
        std::vector<element*>* new_siblings =
            anchor_el == nullptr ? &list->root_children
                                 : &anchor_el->children;
        std::size_t lo = 0, hi = new_siblings->size();
        while (lo < hi) {
            const std::size_t mid = (lo + hi) / 2;
            if (claim_key_before((*new_siblings)[mid], el->claim_stamp,
                                 el->id)) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        new_siblings->insert(new_siblings->begin() +
                                 static_cast<std::ptrdiff_t>(lo),
                             el);
        ++list->version;
        const std::size_t new_pos =
            visible_index(list, el->parent, el->claim_stamp, el->id);
        element* joined = seq::merge(head, tail);
        element* left = nullptr;
        element* right = nullptr;
        seq::split(joined, new_pos, left, right);
        list->visible_.root = seq::merge(seq::merge(left, segment), right);
        if (seg_len == 0 || new_pos == seg_pos) return;
        // One patch per visible element of the segment, each
        // moving it to its final place: rightward, every
        // element moves from the segment's start to its end
        // slot; leftward, element k moves from seg_pos + k to
        // new_pos + k. Either way the elements land in segment
        // order and the rest of the sequence is untouched.
        if (new_pos > seg_pos) {
            for (std::size_t k = 0; k < seg_len; ++k)
                record_patch(list, o, static_cast<std::uint64_t>(seg_pos),
                             known_visible,
                             static_cast<std::uint64_t>(new_pos + seg_len -
                                                         1));
        } else {
            for (std::size_t k = 0; k < seg_len; ++k)
                record_patch(list, o,
                             static_cast<std::uint64_t>(seg_pos + k),
                             known_visible,
                             static_cast<std::uint64_t>(new_pos + k));
        }
    }

    // Link a freshly created element into the RGA order at a
    // PRECOMPUTED visible index: sorted children of its parent, an
    // insert into the cached visible sequence, and a version bump
    // (which invalidates the lazy subtree-count caches). The caller
    // guarantees `index` is the element's visible index in the
    // current sequence. text_insert uses this directly: it inserts
    // a run of characters one by one, each right after the previous
    // one, so recomputing the index per character would walk the
    // ancestor chain N times for one op (O(N^2) on a long paste).
    void link_element(detail::node* list, detail::node::list_element* el,
                      std::size_t index) {
        std::vector<detail::node::list_element*>* siblings =
            el->parent == nullptr ? &list->root_children : &el->parent->children;
        std::size_t lo = 0, hi = siblings->size();
        while (lo < hi) {  // binary search, siblings by claim stamp desc
            const std::size_t mid = (lo + hi) / 2;
            if (claim_key_before((*siblings)[mid], el->claim_stamp,
                                 el->id)) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        siblings->insert(siblings->begin() + static_cast<std::ptrdiff_t>(lo), el);
        list->visible_.insert(index, el);
        ++list->version;
    }

    // Link a freshly created element into the RGA order: sorted
    // children of its parent, an insert into the cached visible
    // sequence, and a version bump (which invalidates the lazy
    // subtree-count caches). The index is computed before linking,
    // so the walk never sees the new element itself. Fast path: when
    // the parent is the last visible element, the new element goes
    // at the end — the parent has no visible descendants (any would
    // come after it), and no visible child of the parent can precede
    // it (a visible child would be such a descendant) — so no walk.
    // Returns the element's visible index after linking (for the
    // patch record: the index is only correct at apply time).
    std::size_t add_visible(detail::node* list, detail::node::list_element* el) {
        std::size_t index = 0;
        if (el->parent != nullptr && !list->visible_.empty() &&
            el->parent == list->visible_.back()) {
            index = list->visible_.size();
        } else {
            index =
                visible_index(list, el->parent, el->claim_stamp, el->id);
        }
        link_element(list, el, index);
        return index;
    }

    // Tombstone a visible element: drop it from the cached visible
    // sequence and bump the version (lazy counts go stale).
    // The element itself keeps its subtree (its children stay live).
    // Returns the element's visible index before removal. The index
    // comes from the sequence itself (a rank query on the treap),
    // not from the ancestor walk: the walk is O(depth) and the
    // vector erase O(n), so removing N elements cost O(N^2).
    std::size_t remove_visible(detail::node* list, detail::node::list_element* el) {
        const std::size_t index = list->visible_.rank(el);
        list->visible_.erase(index);
        el->tombstoned = true;
        ++list->version;
        return index;
    }

    // Re-add a tombstoned element to the visible sequence (the
    // inverse of remove_visible). The element is already in its
    // parent's children list (a remove only drops it from the
    // visible sequence), so only the visible sequence changes.
    // Returns the element's visible index after restoration.
    std::size_t restore_visible(detail::node* list, detail::node::list_element* el) {
        el->tombstoned = false;
        const std::size_t index =
            visible_index(list, el->parent, el->claim_stamp, el->id);
        list->visible_.insert(index, el);
        ++list->version;
        return index;
    }

    // Resolve a path to a container node. Empty path = root.
    std::error_code resolve_node(const path& p, detail::node*& out) {
        return resolve_node(p.data(), p.data() + p.size(), out);
    }

    // Walk a segment range without materializing a path:
    // resolve_target resolves the parent prefix in place
    // instead of copying it.
    std::error_code resolve_node(const path_segment* first,
                                 const path_segment* last,
                                 detail::node*& out) {
        detail::node* cur = root();
        for (const path_segment* it = first; it != last; ++it) {
            const path_segment& seg = *it;
            if (!seg.is_index) {
                if (cur->type != detail::node::kind::map)
                    return make_error_code(errc::type_mismatch);
                const auto* entry = cur->entries.find_hashed(seg.key, seg.key_hash);
                if (entry == nullptr || entry->removed)
                    return make_error_code(errc::not_found);
                if (entry->child == nullptr)
                    return make_error_code(errc::type_mismatch);
                cur = entry->child;
            } else {
                if (cur->type != detail::node::kind::list)
                    return make_error_code(errc::type_mismatch);
                if (seg.index >= cur->visible_.size()) return make_error_code(errc::not_found);
                if (cur->visible_[seg.index]->child == nullptr)
                    return make_error_code(errc::type_mismatch);
                cur = cur->visible_[seg.index]->child;
            }
        }
        out = cur;
        return std::error_code{};
    }

    struct target {
        detail::node* parent = nullptr;
        bool is_key = false;
        std::string key;
        detail::node::list_element* element = nullptr;
        detail::node::map_entry* entry = nullptr;
    };

    // Resolve a non-empty path to its target location.
    std::error_code resolve_target(const path& p, target& out) {
        if (p.empty()) return make_error_code(errc::invalid_argument);
        detail::node* parent = nullptr;
        if (const std::error_code ec =
                resolve_node(p.data(), p.data() + p.size() - 1, parent);
            ec)
            return ec;
        const path_segment& last = p.back();
        out.parent = parent;
        if (!last.is_index) {
            if (parent->type != detail::node::kind::map)
                return make_error_code(errc::type_mismatch);
            auto* entry = parent->entries.find_hashed(last.key, last.key_hash);
            if (entry == nullptr || entry->removed)
                return make_error_code(errc::not_found);
            out.is_key = true;
            out.key = last.key;
            out.entry = entry;
            return std::error_code{};
        }
        if (parent->type != detail::node::kind::list)
            return make_error_code(errc::type_mismatch);
        if (last.index >= parent->visible_.size()) return make_error_code(errc::not_found);
        out.is_key = false;
        out.element = parent->visible_[last.index];
        return std::error_code{};
    }

    value snapshot(detail::node* n) {
        switch (n->type) {
            case detail::node::kind::map: {
                value::map m;
                for (auto& [k, e] : n->entries) {
                    if (e.removed) continue;
                    m.emplace(k, e.child ? snapshot(e.child) : value_from_payload(e.scalar));
                }
                return value{std::move(m)};
            }
            case detail::node::kind::list: {
                value::list l;
                for (detail::node::list_element* el : n->visible_) {
                    l.push_back(el->child ? snapshot(el->child)
                                          : value_from_payload(el->scalar));
                }
                return value{std::move(l)};
            }
            case detail::node::kind::counter:
                return value::counter(n->counter_value());
            case detail::node::kind::text: {
                // A text node reads back as one plain string: the
                // live characters concatenated, in RGA order. It is
                // NOT a value kind — get()/dump() see a string.
                std::string out;
                for (detail::node::list_element* el : n->visible_) {
                    out += std::get<std::string>(el->scalar.scalar);
                }
                return value{std::move(out)};
            }
        }
        return value{};
    }

    // Resolve a path to a text node. Empty path = root (a map, so
    // never text). resolve_node does the walk; this only adds the
    // kind check, so the two stay consistent about what resolves.
    std::error_code resolve_text(const path& p, detail::node*& out) {
        detail::node* node = nullptr;
        if (const std::error_code ec = resolve_node(p, node); ec) return ec;
        if (node->type != detail::node::kind::text)
            return make_error_code(errc::type_mismatch);
        out = node;
        return std::error_code{};
    }

    // What earlier members of a group being validated have created:
    // the nodes they created (id -> kind) and the list/text elements
    // they created (parent id -> element ids). validate_op consults
    // it after the real tables, so a member may reference a node or
    // an element an earlier member creates. It is validation-only
    // state: it never feeds the mutation, which re-resolves
    // everything against the real tables at apply time.
    struct group_overlay {
        detail::flat_map<detail::op_id, detail::node::kind, detail::op_id_hash> nodes;
        detail::flat_map<detail::op_id,
                         std::unordered_set<detail::op_id, detail::op_id_hash>,
                         detail::op_id_hash>
            elements;
        // Head of the last member validated into the overlay:
        // a member's chain predecessor is the previous member,
        // so the chain check builds on exactly this head.
        std::uint64_t chain_lamport = 0;
        std::uint64_t chain_hash = 0;
    };

    // Resolves a node's kind and (when it lives in the real table)
    // the node itself. Returns false when the node exists nowhere.
    // When the node exists only in the group overlay, kind is set
    // but *node is null (there is no real node yet — an earlier
    // group member will create it). The caller resolves once and
    // reuses the node for the kind check, the element checks, and
    // (in apply_op) the mutation, instead of looking it up three
    // times per op.
    bool resolve_node(const detail::op_id& id, const group_overlay* ov,
                      detail::node::kind& kind, detail::node** node) {
        if (detail::node* n = find_node(id)) {
            kind = n->type;
            *node = n;
            return true;
        }
        if (ov != nullptr) {
            const auto* found = ov->nodes.find(id);
            if (found != nullptr) {
                kind = *found;
                *node = nullptr;
                return true;
            }
        }
        return false;
    }

    // resolve_node for the node an op acts on: a retained husk
    // subtree counts as present (see find_node_any), so ops
    // into it apply instead of buffering behind a restore.
    bool resolve_acted(const detail::op_id& id, const group_overlay* ov,
                       detail::node::kind& kind, detail::node** node) {
        if (detail::node* n = find_node_any(id)) {
            kind = n->type;
            *node = n;
            return true;
        }
        if (ov != nullptr) {
            const auto* found = ov->nodes.find(id);
            if (found != nullptr) {
                kind = *found;
                *node = nullptr;
                return true;
            }
        }
        return false;
    }

    // True when the element exists in the parent's real elements or
    // in the group overlay (created by an earlier member). `parent`
    // is the node resolve_node returned (null when the parent exists
    // only in the overlay); `parent_id` is used for the overlay
    // lookup. A tombstoned element dropped by compact() stays in
    // the table as a husk (see compact), so it is found here and a
    // late op referencing it applies instead of waiting forever.
    bool element_exists(detail::node* parent, const detail::op_id& parent_id,
                        const detail::op_id& el, const group_overlay* ov) {
        if (parent != nullptr) {
            if (parent->elements.find(el) != nullptr) return true;
        }
        if (ov != nullptr) {
            const auto* set = ov->elements.find(parent_id);
            if (set != nullptr && set->find(el) != set->end()) return true;
        }
        return false;
    }

    // True when `o` (a map_put or list_insert with a container
    // tag) must not create its node: the id names a node compact()
    // dropped — recreating it leaves a node the table treats as
    // pruned (invisible to later ops, missing from snapshots, so
    // the doc's own snapshot stops loading) — or a node of
    // another kind (a snapshot's node, met through a
    // below-frontier op; reusing it would change the node's type
    // under a peer that never saw the snapshot).
    bool bad_node_creation(const detail::op& o) {
        detail::node::kind want;
        if (!node_kind_for_tag(o.data.tag, want)) return false;
        if (is_pruned_node(o.id)) return true;
        detail::node* existing = find_node(o.id);
        if (existing != nullptr) return existing->type != want;
        // The node is absent. When its id is a husk, only its own
        // creation op at the husk's holder may materialize it (a
        // restore materializes through its own path, not this
        // one). A creation op naming a different holder reuses
        // the husk's id for a different op — smuggled — and is
        // rejected, so a compacted doc drops it the way a doc
        // that never compacted drops the duplicate id.
        if (husk_ids_.find(o.id) == husk_ids_.end()) return false;
        detail::node* parent = find_node(o.parent);
        if (parent == nullptr) return false;  // unresolved: not_found decides
        if (o.kind == detail::op_kind::map_put) {
            const auto* entry = parent->entries.find(o.key);
            if (entry == nullptr) return true;
            if (entry->husk) return entry->husk_id != o.id;
            // The claimed holder is the node's original one when
            // its entry still points at the node (a restore
            // re-homed the node and compact husked it at the
            // new holder, leaving this entry's child pointer
            // stale): the creation op is honest, and apply
            // links the node at its husk holder instead.
            return entry->child == nullptr || entry->child->id != o.id;
        }
        auto* found = parent->elements.find(o.id);
        return found == nullptr || !(*found)->husk;
    }

    // Pure validation: the exact checks apply_op performs before its
    // first mutation, for one op. `ov` overlays the nodes and
    // elements created by earlier members of the group being
    // validated (null for a plain apply). Returns ok when the op
    // would apply (or is a no-op), not_found when a dependency is
    // missing, invalid_argument when the op is malformed. This is
    // the ONLY check implementation: apply_op calls it first, and
    // group validation calls it per member, so a group and a single
    // op can never disagree about whether an op is valid. The node
    // the op acts on (the parent, or the counter itself for
    // counter_inc) is resolved ONCE here and handed back in
    // `resolved` when requested, so the kind check, the element
    // checks, and apply_op's mutation all share one lookup instead
    // of three. `resolved` is null only when the node exists solely
    // in the overlay (a group member referencing a node an earlier
    // member creates); with ov == nullptr a successful validation
    // always returns a real node.
    std::error_code validate_op(const detail::op& o, const group_overlay* ov,
                                detail::node** resolved = nullptr) {
        // Builds without text/counter reject those ops here
        // too (the wire decoder already refuses them; this
        // keeps every entry path consistent).
#ifdef CRDTCXX_NO_TEXT
        if (o.kind == detail::op_kind::text_insert ||
            o.kind == detail::op_kind::text_delete ||
            o.data.tag == detail::payload_tag::text)
            return make_error_code(errc::bad_data);
#endif
#ifdef CRDTCXX_NO_COUNTER
        if (o.kind == detail::op_kind::counter_inc ||
            o.data.tag == detail::payload_tag::counter)
            return make_error_code(errc::bad_data);
#endif
        // The node this op acts on: the parent for map/list/text
        // ops, the counter itself for counter_inc.
        const detail::op_id& acted =
            o.kind == detail::op_kind::counter_inc ? o.target : o.parent;
        // The chain check comes first, even for ops into pruned
        // nodes: recording an op anywhere but on top of its
        // actor's chain head would break the chain-prefix
        // property the state vector relies on. The predecessor
        // must be the head exactly — lamport and, when the
        // head's hash is known and the op carries one, hash. A
        // predecessor above the head is a missing dependency
        // (the op buffers); a predecessor below the head, or at
        // the head's lamport with a different (or unnamed, on a
        // hash-carrying record) hash, is a fork: the stream
        // already passed that point with a different op, so
        // this op can never apply and is malformed. A chained
        // op naming no predecessor is an actor's first op and
        // applies only when the actor is unseen (head lamport
        // 0): above a nonzero head it would jump the watermark
        // over ops this doc never applied, and the state vector
        // would claim coverage the state does not have — two
        // docs that both took the jump would report equal
        // vectors over different states. Unchained legacy
        // ops (version 1 logs carry no predecessor) skip the
        // check entirely: they have no chain position to verify,
        // and every replica treats the same legacy stream the
        // same way, so convergence is preserved.
        // Ops at or below the pruned frontier skip the check:
        // their chain position is spent (the frontier certifies
        // the prefix was applied where the frontier state was
        // built), and ingest treats them as absorbed except the
        // two exempt shapes that must still apply — an op acting
        // on a pruned node (a state no-op) and a creation op for
        // a husked node (materializes it at its husk holder;
        // bad_node_creation below verifies the holder, so a
        // forged creator naming a live holder is still rejected
        // there). See below_frontier_exempt.
        {
            const auto fit = pruned_frontier_.find(o.id.actor);
            const std::uint64_t frontier =
                fit == pruned_frontier_.end() ? 0 : fit->second.lamport;
            const bool absorbed = o.id.lamport <= frontier;
            if (!absorbed && o.chained) {
                detail::chain_head head = chain_head_for(o.id.actor);
                if (ov != nullptr && ov->chain_lamport != 0)
                    head = {ov->chain_lamport, ov->chain_hash};
                if (o.prev_lamport == 0) {
                    if (head.lamport != 0)
                        return make_error_code(errc::invalid_argument);
                } else if (o.prev_lamport > head.lamport) {
                    return make_error_code(errc::not_found);
                } else if (o.prev_lamport < head.lamport ||
                           o.id.lamport <= head.lamport) {
                    return make_error_code(errc::invalid_argument);
                } else if (o.has_prev_hash && head.hash != 0 &&
                           o.prev_hash != head.hash) {
                    return make_error_code(errc::invalid_argument);
                }
            }
        }
        // A pruned node is gone: the op's effect is invisible, so
        // it validates as a no-op. Only the checks that do not need
        // the node's contents still apply — a text_insert must
        // carry a valid UTF-8 run whose lamports cover it, and a
        // text_delete must name targets. The character-overlap
        // check is skipped: the pruned characters are gone, and a
        // well-formed op cannot overlap them (one actor's
        // reservations are disjoint by construction), so there is
        // nothing to overlap against.
        if (is_pruned(acted)) {
            if (resolved != nullptr) *resolved = nullptr;
            if (o.kind == detail::op_kind::text_insert) {
                if (o.data.tag != detail::payload_tag::string)
                    return make_error_code(errc::invalid_argument);
                const std::string& run =
                    std::get<std::string>(o.data.scalar);
                if (!detail::utf8_valid(run))
                    return make_error_code(errc::invalid_argument);
                const std::size_t n = detail::utf8_count(run);
                if (n != 0 && o.id.lamport < n)
                    return make_error_code(errc::invalid_argument);
                return std::error_code{};
            }
            if (o.kind == detail::op_kind::text_delete) {
                if (o.targets == nullptr || o.targets->empty())
                    return make_error_code(errc::invalid_argument);
                return std::error_code{};
            }
            return std::error_code{};
        }
        detail::node::kind kind;
        detail::node* node = nullptr;
        if (!resolve_acted(acted, ov, kind, &node))
            return make_error_code(errc::not_found);
        if (resolved != nullptr) *resolved = node;
        switch (o.kind) {
            case detail::op_kind::map_put:
            case detail::op_kind::map_remove: {
                if (kind != detail::node::kind::map)
                    return make_error_code(errc::invalid_argument);
                if (o.kind == detail::op_kind::map_put &&
                    bad_node_creation(o))
                    return make_error_code(errc::invalid_argument);
                return std::error_code{};
            }
            case detail::op_kind::list_insert: {
                if (kind != detail::node::kind::list)
                    return make_error_code(errc::invalid_argument);
                if (bad_node_creation(o))
                    return make_error_code(errc::invalid_argument);
                // A duplicate insert for an element that is already
                // here may only materialize a node when the element
                // is a husk (see map_entry::husk): a live scalar
                // element also has no child, and a null scalar is
                // indistinguishable from a husk by value, so the
                // tag alone cannot tell them apart. When the husk
                // still knows its kind, the op's tag must match it.
                // (When the parent exists only in the overlay, node
                // is null and this is skipped — the member's
                // apply-time re-validation sees the real parent
                // and runs it.)
                if (node != nullptr) {
                    auto* found = node->elements.find(o.id);
                    if (found != nullptr) {
                        detail::node::list_element* el = *found;
                        if (el->child == nullptr) {
                            detail::node::kind tag_kind;
                            if (el->husk) {
                                if (!node_kind_for_tag(o.data.tag, tag_kind))
                                    return make_error_code(
                                        errc::invalid_argument);
                                if (el->scalar.tag !=
                                        detail::payload_tag::null &&
                                    el->scalar.tag != o.data.tag)
                                    return make_error_code(
                                        errc::invalid_argument);
                            } else if (node_kind_for_tag(o.data.tag,
                                                         tag_kind)) {
                                return make_error_code(
                                    errc::invalid_argument);
                            }
                        }
                    }
                }
                if (o.after != detail::k_root_id &&
                    !element_exists(node, o.parent, o.after, ov))
                    return make_error_code(errc::not_found);
                return std::error_code{};
            }
            case detail::op_kind::list_remove: {
                if (kind != detail::node::kind::list)
                    return make_error_code(errc::invalid_argument);
                if (!element_exists(node, o.parent, o.target, ov))
                    return make_error_code(errc::not_found);
                return std::error_code{};
            }
            case detail::op_kind::list_move: {
                if (kind != detail::node::kind::list)
                    return make_error_code(errc::invalid_argument);
                // Both the moved element and its anchor must be
                // elements of THIS list (an element of another
                // list is simply not here, exactly as a remove
                // naming it is not_found): the op pends until
                // they arrive.
                if (!element_exists(node, o.parent, o.target, ov))
                    return make_error_code(errc::not_found);
                if (o.after != detail::k_root_id &&
                    !element_exists(node, o.parent, o.after, ov))
                    return make_error_code(errc::not_found);
                return std::error_code{};
            }
            case detail::op_kind::counter_inc: {
                if (kind != detail::node::kind::counter)
                    return make_error_code(errc::invalid_argument);
                return std::error_code{};
            }
            case detail::op_kind::text_insert: {
                if (kind != detail::node::kind::text)
                    return make_error_code(errc::invalid_argument);
                if (o.data.tag != detail::payload_tag::string)
                    return make_error_code(errc::invalid_argument);
                const std::string& run =
                    std::get<std::string>(o.data.scalar);
                if (!detail::utf8_valid(run))
                    return make_error_code(errc::invalid_argument);
                const std::size_t n = detail::utf8_count(run);
                if (n == 0) return std::error_code{};
                // The run's characters own the lamports (base,
                // base+n], and the op's own id is the last
                // character's. An op whose lamport cannot cover its
                // run is malformed (hand-crafted bytes).
                if (o.id.lamport < n)
                    return make_error_code(errc::invalid_argument);
                const std::uint64_t base = o.id.lamport - n;
                if (o.after != detail::k_root_id &&
                    !element_exists(node, o.parent, o.after, ov))
                    return make_error_code(errc::not_found);
                // Overlapping lamport reservation (two ops claiming
                // the same character ids) is malformed: legitimate
                // duplicates are filtered by the log before apply.
                for (std::size_t i = 0; i < n; ++i) {
                    if (element_exists(node, o.parent,
                                       {base + 1 + i, o.id.actor}, ov))
                        return make_error_code(errc::invalid_argument);
                }
                return std::error_code{};
            }
            case detail::op_kind::text_delete: {
                if (kind != detail::node::kind::text)
                    return make_error_code(errc::invalid_argument);
                if (o.targets == nullptr || o.targets->empty())
                    return make_error_code(errc::invalid_argument);
                for (const detail::op_id& id : *o.targets) {
                    if (!element_exists(node, o.parent, id, ov))
                        return make_error_code(errc::not_found);
                }
                return std::error_code{};
            }
            case detail::op_kind::list_restore: {
                if (kind != detail::node::kind::list)
                    return make_error_code(errc::invalid_argument);
                if (!element_exists(node, o.parent, o.target, ov))
                    return make_error_code(errc::not_found);
                // The payload must match the element it names: the
                // element's scalar, or its kind tag when it holds
                // a node. An element whose create op is at or below
                // the pruned frontier may have been husk-dropped
                // by compact() (its scalar freed), so the check is
                // skipped there — the payload is then the only
                // source of the value, and apply restores it from
                // the op (see apply_op).
                if (node != nullptr) {
                    auto* found = node->elements.find(o.target);
                    if (found != nullptr) {
                        detail::node::list_element* el = *found;
                        detail::node::kind tag_kind;
                        if (el->child == nullptr && el->husk) {
                            // A husk restores as the container it
                            // was: the payload must carry a
                            // container tag, matching the kind the
                            // husk still knows when it knows it.
                            if (!node_kind_for_tag(o.data.tag, tag_kind))
                                return make_error_code(
                                    errc::invalid_argument);
                            if (el->scalar.tag !=
                                    detail::payload_tag::null &&
                                el->scalar.tag != o.data.tag)
                                return make_error_code(
                                    errc::invalid_argument);
                        } else if (el->child == nullptr &&
                                   node_kind_for_tag(o.data.tag, tag_kind)) {
                            // A scalar element, not a husk: a
                            // container tag would attach a child
                            // node to the scalar.
                            return make_error_code(
                                errc::invalid_argument);
                        } else {
                            const auto fit =
                                pruned_frontier_.find(el->id.actor);
                            const std::uint64_t frontier =
                                fit == pruned_frontier_.end()
                                    ? 0
                                    : fit->second.lamport;
                            if (el->id.lamport > frontier &&
                                !detail::payload_equal(o.data, el->scalar))
                                return make_error_code(
                                    errc::invalid_argument);
                        }
                    }
                }
                return std::error_code{};
            }
            case detail::op_kind::map_restore: {
                if (kind != detail::node::kind::map)
                    return make_error_code(errc::invalid_argument);
                // A pruned child is gone: the restore has no visible
                // effect, so it validates as a no-op.
                if (is_pruned(o.target)) return std::error_code{};
                // Or the child is a husk: its entry is still here
                // (removed, no child — the node was dropped by
                // compact or never materialized after a snapshot),
                // so the restore brings the node back empty and
                // later ops fill it. The husk mark is the proof
                // the node was real: a removed null-valued entry
                // satisfies every value check (removed, no child,
                // null scalar) without ever having held a node,
                // so the mark — not the values — decides. The
                // restore must also name the husked node's id and
                // carry its kind tag when the husk still knows it.
                // (When the parent exists only in the overlay,
                // node is null and this is skipped — the member's
                // apply-time re-validation sees the real parent
                // and runs it.)
                if (node != nullptr) {
                    const auto* entry = node->entries.find(o.key);
                    if (entry != nullptr && entry->removed &&
                        entry->child == nullptr && entry->husk &&
                        o.target == entry->husk_id) {
                        detail::node::kind husk_kind;
                        if (!node_kind_for_tag(o.data.tag, husk_kind) ||
                            (entry->scalar.tag !=
                                 detail::payload_tag::null &&
                             entry->scalar.tag != o.data.tag))
                            return make_error_code(
                                errc::invalid_argument);
                        return std::error_code{};
                    }
                    // A husk naming a different node is local
                    // compact() state, not a verdict on this
                    // restore: fall through to the general
                    // checks, which reach the same answer on
                    // peers that never compacted.
                }
                // The child must exist (in the real table or the
                // overlay): a restore names a node an earlier op
                // created. The payload tag must be the child's kind.
                detail::node::kind child_kind;
                detail::node* child = nullptr;
                if (!resolve_node(o.target, ov, child_kind, &child))
                    return make_error_code(errc::not_found);
                if (o.data.tag != tag_for_node_kind(child_kind))
                    return make_error_code(errc::invalid_argument);
                // A restore must not create a holder cycle: the
                // target cannot be the acted node or any of its
                // ancestors, or the restored node would contain
                // itself — the root included, since no op ever
                // creates it. (A restore naming the root makes
                // the root its own holder, and record_patch walks
                // that chain forever.) The walk always ends at
                // the root: every holder was set to an
                // already-existing node, so a valid doc has no
                // holder cycle. When the acted node exists only
                // in the overlay (a group member), node is null
                // and the check is skipped here — the member's
                // apply-time re-validation sees the real parent
                // and runs it.
                for (detail::node* n = node; n != nullptr;
                     n = n->holder_node) {
                    if (n->id == o.target) {
                        // Restoring a node into itself or
                        // restoring the root can never apply.
                        // A strict ancestor may stop being one
                        // when a later restore rewires a holder
                        // on the chain, so that case buffers
                        // instead of dropping: every peer
                        // reaches the same verdict once the
                        // same ops have applied.
                        if (o.target == node->id ||
                            o.target == detail::k_root_id)
                            return make_error_code(
                                errc::invalid_argument);
                        return make_error_code(errc::not_found);
                    }
                }
                // A restore must not steal a node another holder
                // still points at: the node would render under
                // both holders. The only holder that may still
                // point at it is the restore's own (parent, key)
                // — the entry it restores into. A removed map
                // entry or a tombstoned list element still points
                // at its node, so those count too: the element
                // may be restored later. When the target exists
                // only in the overlay (a group member), child is
                // null and the check is skipped here — the
                // member's apply-time re-validation runs it.
                if (child != nullptr && child->holder_node != nullptr) {
                    detail::node* old = child->holder_node;
                    if (old->type == detail::node::kind::map) {
                        const auto* entry =
                            old->entries.find(child->holder_key);
                        if (entry != nullptr && entry->child == child &&
                            !(old == node &&
                              child->holder_key == o.key))
                            // Still held elsewhere: the op that
                            // displaces it may not have applied
                            // yet, so buffer rather than drop —
                            // dropping here made the verdict
                            // depend on delivery order.
                            return make_error_code(errc::not_found);
                    } else if (old->type == detail::node::kind::list ||
                               old->type == detail::node::kind::text) {
                        detail::node::list_element* el =
                            child->holder_element;
                        if (el != nullptr && el->child == child)
                            return make_error_code(errc::not_found);
                    }
                }
                return std::error_code{};
            }
        }
        return make_error_code(errc::invalid_argument);
    }

    // Record what `o` creates into the overlay, after it validated:
    // the nodes a map_put/list_insert creates, the list elements a
    // list_insert creates, the character ids a text_insert
    // reserves, and the node a restore materializes (a husk's
    // node comes back when the restore applies, so a later member
    // may write into it). Later members validate against it.
    void overlay_add(group_overlay& ov, const detail::op& o) {
        ov.chain_lamport = o.id.lamport;
        ov.chain_hash = o.hash;
        switch (o.kind) {
            case detail::op_kind::map_put: {
                detail::node::kind kind;
                if (node_kind_for_tag(o.data.tag, kind)) ov.nodes[o.id] = kind;
                break;
            }
            case detail::op_kind::map_restore:
            case detail::op_kind::list_restore: {
                detail::node::kind kind;
                if (node_kind_for_tag(o.data.tag, kind))
                    ov.nodes[o.target] = kind;
                break;
            }
            case detail::op_kind::list_insert: {
                detail::node::kind kind;
                if (node_kind_for_tag(o.data.tag, kind)) ov.nodes[o.id] = kind;
                ov.elements[o.parent].insert(o.id);
                break;
            }
            case detail::op_kind::text_insert: {
                const std::string& run =
                    std::get<std::string>(o.data.scalar);
                const std::size_t n = detail::utf8_count(run);
                if (n == 0) break;
                const std::uint64_t base = o.id.lamport - n;
                for (std::size_t i = 0; i < n; ++i)
                    ov.elements[o.parent].insert({base + 1 + i, o.id.actor});
                break;
            }
            default:
                break;
        }
    }

    // Apply one op. ok = applied; not_found = a dependency is missing
    // (caller buffers the op); invalid_argument = malformed op (caller
    // drops it). The op is NOT recorded in the log here; the caller does
    // that after a successful apply. `known_visible` is true only when
    // the caller resolved the op's target through the visible tree
    // (local mutations); see record_patch.
    std::error_code apply_op(const detail::op& o, bool known_visible = false) {
        // validate_op resolves the acted node once; the cases below
        // reuse it instead of looking it up again (with ov ==
        // nullptr a successful validation always returns a real
        // node, never an overlay-only one).
        detail::node* resolved = nullptr;
        if (const std::error_code ec = validate_op(o, nullptr, &resolved); ec)
            return ec;
        // An op into a pruned node has no visible effect: its
        // parent is gone, so nothing it does can be seen. Apply it
        // as a no-op. A node it creates is pruned too — it can
        // never become visible, its parent being gone — so its id
        // is recorded here and no node is materialized for it.
        const detail::op_id& acted =
            o.kind == detail::op_kind::counter_inc ? o.target : o.parent;
        if (is_pruned(acted)) {
            detail::node::kind kind;
            if ((o.kind == detail::op_kind::map_put ||
                 o.kind == detail::op_kind::list_insert) &&
                node_kind_for_tag(o.data.tag, kind))
                pruned_nodes_.insert(o.id);
            return std::error_code{};
        }
        switch (o.kind) {
            case detail::op_kind::map_put: {
                detail::node* parent = resolved;
                // The node exists in the document's history even when this
                // put loses the LWW race for the visible entry: later ops
                // may reference it (e.g. inserts into a list this put
                // created), so it must be materialised unconditionally.
                // Only the visible entry follows the LWW winner; a losing
                // node is an orphaned subtree that stays addressable in
                // the node table.
                detail::node* child = nullptr;
                // A node with this id can already exist when an
                // earlier op materialized it from a husk; linking
                // it here then reroutes chains through it.
                const bool child_existed = find_node(o.id) != nullptr;
                // When this op materializes a husked node, the
                // node's holder is the husk's holder, not the
                // holder this op claims: a restore may have
                // re-homed the node after its creation, and
                // linking it back here would rewire the chain
                // its patches resolve through. (create_node
                // erases the index entry, so capture it first.)
                detail::node* husk_holder_node = nullptr;
                std::string husk_holder_key;
                if (!child_existed) {
                    if (auto hit = husk_holders_.find(o.id);
                        hit != husk_holders_.end()) {
                        husk_holder_node = find_node(hit->second.first);
                        husk_holder_key = hit->second.second;
                    }
                }
                if (o.data.tag == detail::payload_tag::map) {
                    child = create_node(o.id, detail::node::kind::map);
                } else if (o.data.tag == detail::payload_tag::list) {
                    child = create_node(o.id, detail::node::kind::list);
                } else if (o.data.tag == detail::payload_tag::counter) {
                    child = create_node(o.id, detail::node::kind::counter);
                } else if (o.data.tag == detail::payload_tag::text) {
                    child = create_node(o.id, detail::node::kind::text);
                }
                detail::node::map_entry& entry = parent->entries[o.key];
                if (child != nullptr) {
                    // Link the node at its holder only when this
                    // op creates it or wins the entry. A
                    // re-delivered creation op for a node a
                    // restore re-homed loses the entry (the
                    // restore's id is newer), and linking it
                    // back here would rewire the chain its
                    // patches resolve through; record_patch
                    // verifies links, but the verified chain
                    // must be the node's real one.
                    if (child_existed) invalidate_chains();
                    if (!child_existed || entry.last_op < o.id) {
                        if (husk_holder_node != nullptr) {
                            child->holder_node = husk_holder_node;
                            child->holder_key = husk_holder_key;
                        } else {
                            child->holder_node = parent;
                            child->holder_key = o.key;
                        }
                        child->holder_element = nullptr;
                    }
                }
                if (entry.last_op < o.id) {
                    // Capture the visible "before" state: a winning
                    // put carrying a scalar identical to the one
                    // already visible changes nothing.
                    const bool was_visible =
                        entry.last_op.lamport != 0 && !entry.removed;
                    const bool same_scalar =
                        was_visible && child == nullptr &&
                        entry.child == nullptr &&
                        detail::payload_equal(entry.scalar, o.data);
                    // Replacing or healing a link that held a node
                    // breaks that node's verified chain; a put
                    // into a fresh or scalar entry breaks nothing.
                    if (entry.child != nullptr && entry.child != child)
                        invalidate_chains();
                    if (entry.husk && entry.child == nullptr) {
                        // Winning over a husk erases its proof
                        // below. Bring the husked node back as an
                        // orphan first — empty, holder-linked
                        // here — the state a doc that never
                        // compacted is in (its node survived the
                        // overwrite). Otherwise a later restore
                        // of the node finds neither node nor husk
                        // proof and pends forever. The husk's
                        // scalar tag carries the node's kind.
                        detail::node::kind husk_kind;
                        if (node_kind_for_tag(entry.scalar.tag, husk_kind)) {
                            detail::node* orphan =
                                create_node(entry.husk_id, husk_kind);
                            orphan->holder_node = parent;
                            orphan->holder_key = o.key;
                            orphan->holder_element = nullptr;
                        }
                    }
                    entry.last_op = o.id;
                    entry.removed = false;
                    entry.child = child;
                    // A winning put replaces whatever the entry
                    // held — including a husk.
                    entry.husk = false;
                    entry.husk_id = {};
                    if (child == nullptr) entry.scalar = o.data;
                    if (!same_scalar) record_patch(parent, o, 0, known_visible);
                }
                return std::error_code{};
            }
            case detail::op_kind::map_remove: {
                detail::node* parent = resolved;
                detail::node::map_entry& entry = parent->entries[o.key];
                if (entry.last_op < o.id) {
                    // A remove only changes the visible tree when the
                    // key was visible: removing a never-set or
                    // already-removed key is a no-op (the entry is
                    // default-constructed with last_op {0,0}).
                    const bool was_visible =
                        entry.last_op.lamport != 0 && !entry.removed;
                    if (was_visible && entry.child != nullptr)
                        invalidate_chains();
                    entry.last_op = o.id;
                    entry.removed = true;
                    if (was_visible) record_patch(parent, o, 0, known_visible);
                }
                return std::error_code{};
            }
            case detail::op_kind::list_insert: {
                detail::node* parent = resolved;
                if (parent->elements.find(o.id) != nullptr) {
                    // The element is already here: a duplicate
                    // insert is a no-op — except when it is a husk
                    // whose child was dropped (by compact, or
                    // never materialized after a snapshot) and this
                    // op creates that child. The node must be
                    // materialized, or an op into it (a pending
                    // put, say) can never apply. The element
                    // itself stays as it is: a tombstoned husk is
                    // not restored by an older insert. Only a
                    // marked husk materializes: a live scalar
                    // element also has no child, and a null scalar
                    // is indistinguishable from a husk by value.
                    detail::node::list_element* el =
                        *parent->elements.find(o.id);
                    detail::node::kind kind;
                    // A husk carries its kind in its scalar when
                    // it still knows it (see map_entry::husk), so
                    // the op's tag must match it; when the kind
                    // was freed, the op's tag is the only source
                    // for the node.
                    if (el->child == nullptr && el->husk &&
                        node_kind_for_tag(o.data.tag, kind) &&
                        (el->scalar.tag == detail::payload_tag::null ||
                         el->scalar.tag == o.data.tag)) {
                        if (find_node(o.id) != nullptr)
                            invalidate_chains();
                        el->child = create_node(o.id, kind);
                        el->child->holder_node = parent;
                        el->child->holder_element = el;
                        el->husk = false;
                    }
                    return std::error_code{};
                }
                detail::node::list_element el;
                el.id = o.id;
                el.after = o.after;
                el.removed_by = o.id;
                el.claim_stamp = o.id;
                el.claim_anchor = o.after;
                el.scalar = o.data;
                if (o.data.tag == detail::payload_tag::map) {
                    el.child = create_node(o.id, detail::node::kind::map);
                } else if (o.data.tag == detail::payload_tag::list) {
                    el.child = create_node(o.id, detail::node::kind::list);
                } else if (o.data.tag == detail::payload_tag::counter) {
                    el.child = create_node(o.id, detail::node::kind::counter);
                } else if (o.data.tag == detail::payload_tag::text) {
                    el.child = create_node(o.id, detail::node::kind::text);
                }
                // Move-constructed into the arena (the move is
                // noexcept: payload string moves and vector moves
                // never throw), so a failed arena allocation leaves
                // the stack local `el` to clean itself up.
                auto* stored = new (arena_.allocate(
                    sizeof(detail::node::list_element),
                    alignof(detail::node::list_element)))
                    detail::node::list_element(std::move(el));
                parent->elements.insert(o.id, stored);
                element_ids_.insert(o.id);
                stored->parent = o.after == detail::k_root_id
                                     ? nullptr
                                     : *parent->elements.find(o.after);
                if (stored->child != nullptr) {
                    stored->child->holder_node = parent;
                    stored->child->holder_element = stored;
                }
                const std::size_t index = add_visible(parent, stored);
                record_patch(parent, o, static_cast<std::uint64_t>(index),
                             known_visible);
                return std::error_code{};
            }
            case detail::op_kind::list_remove: {
                detail::node* parent = resolved;
                auto* found = parent->elements.find(o.target);
                detail::node::list_element* el = *found;
                // The tombstone state is last-writer-wins on the
                // op id: an older remove arriving after a newer
                // restore must not re-hide the element.
                if (!(el->removed_by < o.id)) return std::error_code{};
                el->removed_by = o.id;
                if (!el->tombstoned) {
                    if (el->child != nullptr) invalidate_chains();
                    const std::size_t index = remove_visible(parent, el);
                    record_patch(parent, o, static_cast<std::uint64_t>(index),
                                 known_visible);
                }
                return std::error_code{};
            }
            case detail::op_kind::list_move: {
                detail::node* parent = resolved;
                auto* found = parent->elements.find(o.target);
                detail::node::list_element* el = *found;
                // The position claim is last-writer-wins on the
                // op id: a move that does not beat the current
                // claim stamp changes nothing (and records no
                // patch). A winning move on a tombstoned element
                // still updates the claim — delete wins for
                // visibility, and the element's children keep
                // ordering through its position.
                if (!(el->claim_stamp < o.id)) return std::error_code{};
                apply_move(parent, o, el, known_visible);
                return std::error_code{};
            }
            case detail::op_kind::list_restore: {
                detail::node* parent = resolved;
                auto* found = parent->elements.find(o.target);
                detail::node::list_element* el = *found;
                // The tombstone state is last-writer-wins on the
                // op id: an older restore arriving after a newer
                // remove must not re-show the element.
                if (!(el->removed_by < o.id)) return std::error_code{};
                el->removed_by = o.id;
                if (!el->tombstoned) return std::error_code{};
                // Healing the element's link revalidates the
                // chain of a pre-existing child; a child
                // materialized below is new and breaks nothing.
                if (el->child != nullptr) invalidate_chains();
                // An element compact() husk-dropped (its scalar
                // freed) comes back with the value the op carries;
                // an intact element's scalar is the same value, so
                // this is a no-op there. A container element keeps
                // its child (and its tag scalar) untouched — unless
                // it is a marked husk (see map_entry::husk), in
                // which case the node comes back empty from the
                // op's tag. A scalar element never gains a child
                // here, whatever tag the op carries.
                if (el->child == nullptr) {
                    detail::node::kind kind;
                    if (el->husk && node_kind_for_tag(o.data.tag, kind) &&
                        (el->scalar.tag == detail::payload_tag::null ||
                         el->scalar.tag == o.data.tag)) {
                        if (find_node(o.target) != nullptr)
                            invalidate_chains();
                        el->child = create_node(o.target, kind);
                        el->child->holder_node = parent;
                        el->child->holder_element = el;
                        el->husk = false;
                    } else if (!el->husk) {
                        const auto fit =
                            pruned_frontier_.find(el->id.actor);
                        const std::uint64_t frontier =
                            fit == pruned_frontier_.end() ? 0 : fit->second.lamport;
                        if (el->id.lamport <= frontier) el->scalar = o.data;
                    }
                    // A husk with a non-container tag cannot reach
                    // here: validate rejects it.
                }
                const std::size_t index = restore_visible(parent, el);
                record_patch(parent, o, static_cast<std::uint64_t>(index),
                             known_visible);
                return std::error_code{};
            }
            case detail::op_kind::map_restore: {
                detail::node* parent = resolved;
                detail::node* child = find_node(o.target);
                const bool child_existed = child != nullptr;
                if (child == nullptr) {
                    // Pruned: no-op. Otherwise the entry is a husk
                    // (validate accepted it): bring the node back
                    // empty from the op's tag; later ops fill it.
                    // Only a marked husk materializes here — a
                    // removed null-valued entry is not one.
                    if (is_pruned(o.target)) return std::error_code{};
                    const auto* entry = parent->entries.find(o.key);
                    detail::node::kind kind;
                    if (entry == nullptr || !entry->husk ||
                        entry->husk_id != o.target ||
                        !node_kind_for_tag(o.data.tag, kind) ||
                        (entry->scalar.tag !=
                             detail::payload_tag::null &&
                         entry->scalar.tag != o.data.tag))
                        return std::error_code{};
                    child = create_node(o.target, kind);
                }
                // Link the node at this holder only when the
                // restore creates it or wins the entry: a
                // re-delivered restore that loses (a newer op
                // re-homed the node) must not rewire the chain
                // its patches resolve through. Re-homing a
                // pre-existing node reroutes every chain through
                // it, so its stamps (and its descendants') stop
                // being trustworthy.
                detail::node::map_entry& entry = parent->entries[o.key];
                if (child_existed) invalidate_chains();
                if (!child_existed || entry.last_op < o.id) {
                    child->holder_node = parent;
                    child->holder_key = o.key;
                    child->holder_element = nullptr;
                }
                if (entry.last_op < o.id) {
                    // A restore only changes the visible tree when
                    // the entry does not already hold this child.
                    const bool same_child =
                        !entry.removed && entry.child == child;
                    entry.last_op = o.id;
                    entry.removed = false;
                    entry.child = child;
                    // The entry holds a node again: it is no
                    // longer a husk.
                    entry.husk = false;
                    entry.husk_id = {};
                    if (!same_child)
                        record_patch(parent, o, 0, known_visible);
                }
                return std::error_code{};
            }
            case detail::op_kind::counter_inc: {
                detail::node* node = resolved;
                auto& slot = node->slots[o.id.actor];
                if (o.id.lamport > slot.first) {
                    // The visible change is the change in the clamped
                    // value, not the op's delta: an older total for
                    // this actor, or a saturating total, may leave
                    // the visible value unchanged. Both clamps read
                    // the counter's running sum (O(1)): no slot
                    // iteration on the hot path.
                    const std::int64_t before = node->counter_value();
                    const std::int64_t old_total = slot.second;
                    slot = {o.id.lamport, o.total};
                    detail::sub_i64_from_128(node->sum_hi, node->sum_lo, old_total);
                    detail::add_i64_to_128(node->sum_hi, node->sum_lo, o.total);
                    const std::int64_t after = node->counter_value();
                    const std::int64_t d = clamped_diff(after, before);
                    if (d != 0)
                        record_patch(
                            node, o, 0, known_visible,
                            static_cast<std::uint64_t>(d));
                }
                return std::error_code{};
            }
            case detail::op_kind::text_insert: {
                detail::node* parent = resolved;
                const std::string& run =
                    std::get<std::string>(o.data.scalar);
                const std::size_t n = detail::utf8_count(run);
                if (n == 0) return std::error_code{};
                // The run's characters own the lamports (base,
                // base+n], and the op's own id is the last
                // character's. The reservation is what makes the
                // character ids derivable on every replica without
                // sending them: character i has id (base + 1 + i,
                // actor). (validate_op already checked the lamport
                // covers the run, the after element exists, and no
                // character id overlaps.)
                const std::uint64_t base = o.id.lamport - n;
                // Link the characters one by one, each right after
                // the previous one. The first character's index is
                // computed once (add_visible); the rest follow at
                // +1 each — recomputing per character would walk
                // the ancestor chain N times for one op.
                detail::node::list_element* after_el =
                    o.after == detail::k_root_id
                        ? nullptr
                        : *parent->elements.find(o.after);
                std::size_t first_index = 0;
                std::size_t pos = 0;  // byte offset of the next char
                detail::node::list_element* prev = after_el;
                for (std::size_t i = 0; i < n; ++i) {
                    const std::size_t len = detail::utf8_cp_len(
                        static_cast<unsigned char>(run[pos]));
                    detail::node::list_element el;
                    el.id = {base + 1 + i, o.id.actor};
                    el.removed_by = el.id;
                    el.after = prev == nullptr ? detail::k_root_id
                                               : prev->id;
                    el.claim_stamp = el.id;
                    el.claim_anchor = el.after;
                    el.scalar.tag = detail::payload_tag::string;
                    el.scalar.scalar = run.substr(pos, len);
                    auto* stored = new (arena_.allocate(
                        sizeof(detail::node::list_element),
                        alignof(detail::node::list_element)))
                        detail::node::list_element(std::move(el));
                    parent->elements.insert(stored->id, stored);
                    element_ids_.insert(stored->id);
                    stored->parent = prev;
                    if (i == 0) {
                        first_index = add_visible(parent, stored);
                    } else {
                        link_element(parent, stored, first_index + i);
                    }
                    prev = stored;
                    pos += len;
                }
                // Record one patch per contiguous run of this op's
                // characters in the final visible sequence. A
                // concurrent insert that was already here interleaves
                // inside the run (its id sorts between two of our
                // characters), splitting it; the mirror applies the
                // run patches in order, so each run's index is its
                // position in the final sequence — the same argument
                // as the list patches. In the common case (no
                // interleaving) this is exactly one patch.
                std::size_t found = 0;
                std::size_t scan = first_index;
                auto it = parent->visible_.seek(first_index);
                bool in_run = false;
                std::size_t run_start = 0;
                std::size_t run_first = 0;  // first char's offset in the run
                std::size_t run_len = 0;
                const auto flush_run = [&](std::size_t start,
                                           std::size_t first_char,
                                           std::size_t chars) {
                    record_patch(parent, o,
                                 static_cast<std::uint64_t>(start),
                                 known_visible,
                                 static_cast<std::uint64_t>(first_char) |
                                     (static_cast<std::uint64_t>(chars)
                                      << 32));
                };
                while (found < n && it != parent->visible_.end()) {
                    detail::node::list_element* el = *it;
                    const bool mine =
                        el->id.actor == o.id.actor &&
                        el->id.lamport > base &&
                        el->id.lamport <= o.id.lamport;
                    if (mine) {
                        ++found;
                        if (in_run && scan == run_start + run_len) {
                            ++run_len;
                        } else {
                            if (in_run)
                                flush_run(run_start, run_first, run_len);
                            in_run = true;
                            run_start = scan;
                            run_first = static_cast<std::size_t>(
                                el->id.lamport - base - 1);
                            run_len = 1;
                        }
                    } else if (in_run) {
                        flush_run(run_start, run_first, run_len);
                        in_run = false;
                    }
                    ++it;
                    ++scan;
                }
                if (in_run) flush_run(run_start, run_first, run_len);
                return std::error_code{};
            }
            case detail::op_kind::text_delete: {
                detail::node* parent = resolved;
                // Atomicity: validate_op already checked every
                // target exists before anything is tombstoned, so
                // a retry after a partial arrival applies cleanly
                // and the tombstoning below cannot fail part-way.
                // Group the live targets into runs of consecutive
                // visible indices. A concurrent insert inside the
                // range splits the runs; already-dead targets
                // contribute nothing (they are not in the visible
                // sequence at all). The indices are all computed
                // BEFORE anything is tombstoned — they must be in
                // one coordinate system, or the grouping compares
                // apples to oranges. Each run becomes one patch,
                // recorded before the run is tombstoned, with its
                // index adjusted for the runs already gone —
                // exactly the coordinates the mirror is in when it
                // applies that patch.
                //
                // The indices come from ONE scan of the visible
                // sequence: a visible_index call per target would
                // walk each target's ancestor chain (O(depth)),
                // which is O(N^2) for a range deep in a long text
                // — a text is a chain, so depth == position, and
                // deleting from the head repeatedly left the tail
                // 10,000 deep: 100 deletes of 100 chars took
                // 472 ms, the last one 10.5 ms alone. The target
                // ids are sorted once for binary search; the scan
                // picks out the live targets in visible order.
                // (A forged op repeating a target id is also
                // harmless here: each element appears at most once
                // in the scan, where the old per-target walk would
                // have removed a neighbouring element twice.)
                std::vector<detail::op_id> sorted_targets = *o.targets;
                std::sort(sorted_targets.begin(), sorted_targets.end());
                std::vector<std::pair<detail::node::list_element*,
                                      std::size_t>> live;
                live.reserve(o.targets->size());
                // One in-order traversal (not an index lookup per
                // element: select is O(log n), so indexing the
                // sequence per element would make the scan O(n log n)
                // with a pointer chase per step).
                std::size_t idx = 0;
                for (detail::node::list_element* el : parent->visible_) {
                    if (std::binary_search(sorted_targets.begin(),
                                           sorted_targets.end(), el->id))
                        live.emplace_back(el, idx);
                    ++idx;
                }
                std::size_t tombstoned = 0;
                std::size_t i = 0;
                while (i < live.size()) {
                    std::size_t j = i + 1;
                    while (j < live.size() &&
                           live[j].second == live[j - 1].second + 1)
                        ++j;
                    const std::size_t run_start = live[i].second;
                    const std::size_t run_len = j - i;
                    record_patch(parent, o,
                                 static_cast<std::uint64_t>(run_start -
                                                            tombstoned),
                                 known_visible,
                                 static_cast<std::uint64_t>(run_len));
                    // Tombstone the run, then drop it from the
                    // visible sequence in one erase: erasing per
                    // element would memmove the tail once per
                    // character. One version bump per run: the
                    // lazy subtree counts go stale on any change.
                    for (std::size_t k = i; k < j; ++k)
                        live[k].first->tombstoned = true;
                    parent->visible_.erase_range(run_start - tombstoned,
                                                 run_start - tombstoned + run_len);
                    ++parent->version;
                    tombstoned += run_len;
                    i = j;
                }
                return std::error_code{};
            }
        }
        return make_error_code(errc::invalid_argument);
    }

    // Drop a whole group: erase its members from pending_ (+ ids)
    // and the map entry. Used when a member is malformed — a group
    // with a corrupt member can never apply anywhere.
    // Erase pending_ entries by index, highest first. The index
    // list may be in any order — retry_group sorts its indices by
    // op id (lamport order) for processing, NOT by index — so
    // sort a copy numerically: erasing a low index first shifts
    // the higher ones, and the erase would remove the wrong
    // elements (a member of another group, or past the end).
    void erase_pending_indices(std::vector<std::size_t> idxs) {
        std::sort(idxs.begin(), idxs.end(), std::greater<std::size_t>());
        for (std::size_t i : idxs)
            pending_.erase(pending_.begin() +
                           static_cast<std::ptrdiff_t>(i));
    }

    void erase_group(const detail::op_id& gid,
                     const std::vector<std::size_t>& idxs) {
        for (std::size_t i : idxs) pending_ids_.erase(pending_[i].id);
        erase_pending_indices(idxs);
        if (auto git = groups_.find(gid); git != groups_.end())
            for (const detail::op_id& id : git->second.satisfied)
                pending_ids_.erase(id);
        groups_.erase(gid);
    }

    // Try to apply one complete group (held + satisfied == size).
    // Returns true when the group left pending_ (applied, or
    // dropped as malformed). A group whose members are not all
    // valid yet stays in pending_: not_found on any member means
    // a dependency is missing, so the whole group waits;
    // invalid_argument on any member drops the whole group. A
    // below-frontier member whose effect is already in the state
    // is satisfied instead of applied (see
    // effect_present): it counts toward completion
    // but is neither applied nor recorded.
    bool retry_group(const detail::op_id& gid) {
        auto git = groups_.find(gid);
        if (git == groups_.end()) return false;
        const std::uint32_t size = git->second.size;
        // Gather the buffered members' indices in pending_, in
        // op-id order (lamport order within one actor = staging
        // order).
        std::vector<std::size_t> idxs;
        for (std::size_t i = 0; i < pending_.size(); ++i)
            if (detail::group_id(pending_[i]) == gid) idxs.push_back(i);
        if (idxs.size() + git->second.satisfied.size() != size)
            return false;  // not complete (defensive)
        std::sort(idxs.begin(), idxs.end(), [&](std::size_t a, std::size_t b) {
            return pending_[a].id < pending_[b].id;
        });
        // Validate every member against the state the group as a
        // whole creates (the overlay) before anything applies: a
        // group applies atomically or not at all. The overlay is
        // pre-seeded with the nodes the group's restores
        // materialize, in any member order: a member may write
        // into a node an undo-style restore later in the group
        // brings back, and the group as a whole is applicable
        // even though that member's dependency materializes only
        // when the restore applies (the apply pass below finds
        // the order). Seeding is safe for a restore that turns
        // out not to materialize (its target exists, or is
        // pruned): resolve_node consults the real table first,
        // and the restore itself still validates against the
        // real state.
        group_overlay ov;
        for (std::size_t i : idxs) {
            const detail::op& m = pending_[i];
            if (m.kind != detail::op_kind::map_restore &&
                m.kind != detail::op_kind::list_restore)
                continue;
            detail::node::kind kind;
            if (node_kind_for_tag(m.data.tag, kind) &&
                find_node(m.target) == nullptr && !is_pruned(m.target))
                ov.nodes[m.target] = kind;
        }
        std::vector<char> skip(idxs.size(), 0);
        for (std::size_t pos = 0; pos < idxs.size(); ++pos) {
            const detail::op& m = pending_[idxs[pos]];
            if (below_frontier(m.id) &&
                (effect_present(m) ||
                 (m.chained && !below_frontier_exempt(m)))) {
                skip[pos] = 1;
                overlay_add(ov, m);
                continue;
            }
            const std::error_code ec = validate_op(m, &ov);
            if (ec == make_error_code(errc::not_found)) return false;
            if (ec) {
                erase_group(gid, idxs);
                dropped_malformed_ = true;
                return true;
            }
            overlay_add(ov, m);
        }
        // All valid (or satisfied): move the buffered members out.
        // Skipped members leave pending_ unapplied and unrecorded
        // — their effect is already in the state. The rest apply
        // + record in lamport order, deferring a member whose
        // dependency a later member materializes (a restore's
        // node) to a later pass: validation proved the group
        // applicable as a whole, so the passes drain. apply_op
        // re-validates (it must: the overlay is validation-only
        // state); a failure other than not_found is a
        // validation/apply disagreement, handled by the
        // defensive branch below, which restores the unapplied
        // members to pending_ (counting the applied ones
        // satisfied, so the group can still complete later) so
        // nothing is lost.
        std::vector<detail::op> members;
        std::vector<detail::op_id> buffered_ids;
        members.reserve(idxs.size());
        buffered_ids.reserve(idxs.size());
        for (std::size_t pos = 0; pos < idxs.size(); ++pos) {
            buffered_ids.push_back(pending_[idxs[pos]].id);
            if (skip[pos]) continue;
            members.push_back(std::move(pending_[idxs[pos]]));
        }
        std::vector<detail::op_id> satisfied = git->second.satisfied;
        for (std::size_t pos = 0; pos < idxs.size(); ++pos)
            if (skip[pos]) satisfied.push_back(buffered_ids[pos]);
        erase_pending_indices(idxs);
        for (const detail::op_id& id : buffered_ids) pending_ids_.erase(id);
        groups_.erase(gid);
        std::vector<detail::op_id> applied;
        std::vector<detail::op> remaining = std::move(members);
        while (!remaining.empty()) {
            bool progress = false;
            std::vector<detail::op> deferred;
            bool hard_error = false;
            for (std::size_t k = 0; k < remaining.size(); ++k) {
                const std::error_code ec = apply_op(remaining[k]);
                if (!ec) {
                    applied.push_back(remaining[k].id);
                    record(std::move(remaining[k]));
                    progress = true;
                } else if (ec == make_error_code(errc::not_found)) {
                    deferred.push_back(std::move(remaining[k]));
                } else {
                    // Validation and apply disagree: restore this
                    // member and every unprocessed one too.
                    for (std::size_t j = k; j < remaining.size(); ++j)
                        deferred.push_back(std::move(remaining[j]));
                    hard_error = true;
                    break;
                }
            }
            remaining = std::move(deferred);
            if (hard_error || !progress) {
                // Restore the unapplied members to pending_ (the
                // applied ones count satisfied, so a later retry
                // can still complete the group) rather than lose
                // them. Report progress only when this call
                // applied a member: the restored group is
                // complete again (held + satisfied == size), so
                // claiming progress without having applied
                // anything would make retry_pending retry it
                // forever.
                for (detail::op& d : remaining) {
                    pending_ids_.insert(d.id);
                    pending_.push_back(std::move(d));
                }
                satisfied.reserve(satisfied.size() + applied.size());
                for (const detail::op_id& id : applied)
                    satisfied.push_back(id);
                for (const detail::op_id& id : satisfied)
                    pending_ids_.insert(id);
                groups_.emplace(
                    gid, group_state{size,
                                     static_cast<std::uint32_t>(
                                         remaining.size()),
                                     satisfied});
                return !applied.empty();
            }
        }
        // The group is complete. Satisfied members were never
        // recorded, so keep their ids in pending_ids_ as seen
        // markers: a re-delivery dedups there instead of
        // recreating the group. (Applied members dedup by the
        // log, as usual.)
        for (const detail::op_id& id : satisfied) pending_ids_.insert(id);
        return true;
    }

    // True when the op id is at or below the pruned frontier: its
    // effect is supposed to be reflected in the materialized
    // state already (see doc_core::load).
    bool below_frontier(const detail::op_id& id) const {
        const auto fit = pruned_frontier_.find(id.actor);
        const std::uint64_t f = fit == pruned_frontier_.end() ? 0 : fit->second.lamport;
        return id.lamport <= f;
    }

    // True when a below-frontier op must still apply instead of
    // being treated as absorbed: an op acting on a pruned node
    // (it records its created node as pruned, so later ops into
    // that node resolve), and a creation op for a husked node
    // (it materializes the node at its husk holder and carries
    // the holder entry's LWW update). Every other chained op at
    // or below the frontier is absorbed territory: the frontier
    // certifies the actor's chain prefix up to that lamport was
    // applied where the frontier state was built, so the op is
    // either that prefix's own op (its effect is in the state,
    // or a later op superseded it) or a forgery reusing a spent
    // chain position — and a forgery must not apply, because
    // the log no longer holds the honest op to conflict with.
    bool below_frontier_exempt(const detail::op& o) {
        const detail::op_id& acted =
            o.kind == detail::op_kind::counter_inc ? o.target : o.parent;
        if (is_pruned(acted)) return true;
        if (o.kind == detail::op_kind::map_put ||
            o.kind == detail::op_kind::list_insert) {
            detail::node::kind want;
            if (node_kind_for_tag(o.data.tag, want)) {
                detail::node* n = find_node_any(o.id);
                return husk_ids_.find(o.id) != husk_ids_.end() ||
                       (n != nullptr && n->dropped_husk);
            }
        }
        return false;
    }

    // True when a below-frontier op's effect is already in the
    // materialized state, so the op is a duplicate: load()
    // skips it (a group member counts satisfied instead of
    // applying again — applying a creation op again is not
    // harmless, because it re-links its node's holder before
    // the LWW check, rewiring a link a later restore moved).
    // The criterion is per kind, read off the same metadata
    // apply_op's guards use: a creator counts when its node is
    // in the table (of the kind the op creates — a same-id
    // node of another kind is a smuggled op, not this op's
    // effect) or pruned; every other kind counts when its
    // LWW/slot metadata shows the op applied or superseded. A
    // husk does not count: the node is absent, and the op must
    // apply to materialize it (and to carry its holder
    // entry's LWW update, which no later sync re-sends).
    bool effect_present(const detail::op& o) {
        const auto creator_present = [&](const detail::op_id& id,
                                         detail::payload_tag tag) {
            if (is_pruned_node(id)) return true;
            detail::node* n = find_node(id);
            if (n == nullptr) return false;
            detail::node::kind want;
            return node_kind_for_tag(tag, want) && n->type == want;
        };
        switch (o.kind) {
            case detail::op_kind::map_put: {
                detail::node::kind kind;
                if (node_kind_for_tag(o.data.tag, kind))
                    return creator_present(o.id, o.data.tag);
                detail::node* parent = find_node(o.parent);
                if (parent == nullptr) return false;
                const auto* entry = parent->entries.find(o.key);
                return entry != nullptr && !(entry->last_op < o.id);
            }
            case detail::op_kind::map_remove: {
                detail::node* parent = find_node(o.parent);
                if (parent == nullptr) return false;
                const auto* entry = parent->entries.find(o.key);
                return entry != nullptr && !(entry->last_op < o.id);
            }
            case detail::op_kind::list_insert: {
                detail::node::kind kind;
                if (node_kind_for_tag(o.data.tag, kind))
                    return creator_present(o.id, o.data.tag);
                detail::node* parent = find_node(o.parent);
                return parent != nullptr &&
                       parent->elements.find(o.id) != nullptr;
            }
            case detail::op_kind::list_remove: {
                detail::node* parent = find_node(o.parent);
                if (parent == nullptr) return false;
                auto* found = parent->elements.find(o.target);
                return found != nullptr && !((*found)->removed_by < o.id);
            }
            case detail::op_kind::counter_inc: {
                detail::node* node = find_node(o.target);
                if (node == nullptr) return false;
                const auto* slot = node->slots.find(o.id.actor);
                return slot != nullptr && slot->first >= o.id.lamport;
            }
            case detail::op_kind::text_insert: {
                detail::node* parent = find_node(o.parent);
                return parent != nullptr &&
                       parent->elements.find(o.id) != nullptr;
            }
            case detail::op_kind::text_delete: {
                detail::node* parent = find_node(o.parent);
                if (parent == nullptr || o.targets == nullptr) return false;
                for (const detail::op_id& t : *o.targets) {
                    auto* found = parent->elements.find(t);
                    if (found == nullptr || (*found)->removed_by < o.id)
                        return false;
                }
                return true;
            }
            case detail::op_kind::list_restore: {
                detail::node* parent = find_node(o.parent);
                if (parent == nullptr) return false;
                auto* found = parent->elements.find(o.target);
                return found != nullptr && !((*found)->removed_by < o.id);
            }
            case detail::op_kind::list_move: {
                detail::node* parent = find_node(o.parent);
                if (parent == nullptr) return false;
                auto* found = parent->elements.find(o.target);
                return found != nullptr &&
                       !((*found)->claim_stamp < o.id);
            }
            case detail::op_kind::map_restore: {
                if (is_pruned(o.target)) return true;
                detail::node* parent = find_node(o.parent);
                if (parent == nullptr) return false;
                const auto* entry = parent->entries.find(o.key);
                return entry != nullptr && !(entry->last_op < o.id);
            }
        }
        return false;
    }

    void retry_pending() {
        bool progress = true;
        while (progress) {
            progress = false;
            // Complete groups first: a group applies atomically,
            // and only when every member is held.
            for (auto git = groups_.begin(); git != groups_.end();) {
                if (git->second.held + git->second.satisfied.size() <
                    git->second.size) {
                    ++git;
                    continue;
                }
                const detail::op_id gid = git->first;
                if (retry_group(gid)) {
                    progress = true;
                    git = groups_.begin();  // the map changed; restart
                } else {
                    ++git;
                }
            }
            // Non-group pending ops, as before — grouped ops are
            // owned by their group and never applied alone.
            for (auto it = pending_.begin(); it != pending_.end();) {
                if (it->group_lamport != 0) {
                    ++it;
                    continue;
                }
                if (log_.contains(it->id)) {
                    pending_ids_.erase(it->id);
                    it = pending_.erase(it);
                    continue;
                }
                const std::error_code ec = apply_op(*it);
                if (!ec) {
                    record(std::move(*it));
                    pending_ids_.erase(it->id);
                    it = pending_.erase(it);
                    progress = true;
                } else if (ec == make_error_code(errc::invalid_argument)) {
                    pending_ids_.erase(it->id);
                    it = pending_.erase(it);  // malformed: drop
                    dropped_malformed_ = true;
                } else {
                    ++it;  // still missing a dependency
                }
            }
        }
    }

    // Ingest received ops: dedup, skip below-frontier
    // duplicates whose effect is already in the state (a group
    // member in that position counts satisfied instead of
    // applying), buffer grouped ops for atomic application,
    // apply and record the rest, buffer ops whose dependencies
    // are missing, then retry everything pending. Used by
    // doc_core::load and by load_snapshot's replay of the ops the
    // snapshot does not cover. Returns bad_data when the batch
    // carries a different op under an id this doc already holds
    // (nothing is ingested then), or when an op or group had to
    // be dropped as malformed along the way (ops before it may
    // have applied).
    std::error_code ingest_ops(std::vector<detail::op>& ops) {
        dropped_malformed_ = false;
        // Normalize wire-version-2 ops: they decode without a
        // prev_hash, so backfill it from the predecessor's
        // hash wherever that is known — the log, pending,
        // this batch, or the pruned frontier's head — and
        // recompute the op hash over the completed record.
        // Every doc holding the same predecessor computes the
        // same backfill, so identity comparisons below compare
        // like with like, and a re-saved stream carries the
        // full hash chain. An op whose predecessor is still
        // unknown keeps its decoded hash and normalizes on a
        // later ingest, once the predecessor lands. Pure
        // version-3 traffic (the hot path) skips this entirely.
        {
            bool any_v2 = false;
            for (const detail::op& o : ops)
                any_v2 |= !o.has_prev_hash && o.chained;
            for (const detail::op& p : pending_)
                any_v2 |= !p.has_prev_hash && p.chained;
            if (any_v2) {
                std::unordered_map<detail::op_id, std::uint64_t,
                                   detail::op_id_hash>
                    hashes;
                hashes.reserve(ops.size() + pending_.size());
                for (const detail::op& p : pending_)
                    hashes.emplace(p.id, p.hash);
                for (const detail::op& o : ops)
                    hashes.emplace(o.id, o.hash);
                const auto normalize = [&](detail::op& o) {
                    if (o.has_prev_hash || !o.chained) return false;
                    if (o.prev_lamport == 0) {
                        o.has_prev_hash = true;
                        return true;
                    }
                    const detail::op_id prev{o.prev_lamport,
                                             o.id.actor};
                    std::uint64_t prev_hash = 0;
                    const auto hit = hashes.find(prev);
                    if (hit != hashes.end()) {
                        prev_hash = hit->second;
                    } else if (const detail::op* logged =
                                   log_.find(prev)) {
                        prev_hash = logged->hash;
                    } else {
                        const auto fit =
                            pruned_frontier_.find(o.id.actor);
                        if (fit != pruned_frontier_.end() &&
                            fit->second.lamport == o.prev_lamport)
                            prev_hash = fit->second.hash;
                    }
                    if (prev_hash == 0) return false;
                    o.prev_hash = prev_hash;
                    o.hash = detail::compute_op_hash(o);
                    o.has_prev_hash = true;
                    hashes[o.id] = o.hash;
                    return true;
                };
                bool changed = true;
                while (changed) {
                    changed = false;
                    for (detail::op& o : ops) changed |= normalize(o);
                    for (detail::op& p : pending_)
                        changed |= normalize(p);
                }
            }
        }
        // Identity pre-scan: an op id names one op forever, so
        // the same id with a different hash — in the log, in
        // pending, or at the pruned frontier's head — means the
        // stream was corrupted or forked. Reject the batch
        // whole rather than guess which copy is real.
        std::unordered_map<detail::op_id, std::uint64_t,
                           detail::op_id_hash>
            pending_hashes;
        pending_hashes.reserve(pending_.size());
        for (const detail::op& p : pending_)
            pending_hashes.emplace(p.id, p.hash);
        // known[i]: ops[i] needs no work in the main loop — the
        // log or pending already holds it (with the same hash;
        // a different one rejected the batch above). Batch ids
        // are unique (the decoder rejects repeats, and the
        // snapshot replay builds its batch from the log and
        // pending, which are disjoint), so the marks stay true
        // while the main loop records the unmarked ops.
        std::vector<char> known(ops.size(), 0);
        for (std::size_t i = 0; i < ops.size(); ++i) {
            const detail::op& o = ops[i];
            const detail::op* lit = log_.find(o.id);
            if (lit != nullptr) {
                if (lit->hash != o.hash)
                    return make_error_code(errc::bad_data);
                known[i] = 1;
                continue;
            }
            const auto pit = pending_hashes.find(o.id);
            if (pit != pending_hashes.end()) {
                if (pit->second != o.hash)
                    return make_error_code(errc::bad_data);
                known[i] = 1;
                continue;
            }
            const auto fit = pruned_frontier_.find(o.id.actor);
            if (fit != pruned_frontier_.end() &&
                o.id.lamport == fit->second.lamport &&
                fit->second.hash != 0 && o.hash != fit->second.hash)
                return make_error_code(errc::bad_data);
        }
        for (std::size_t i = 0; i < ops.size(); ++i) {
            detail::op& o = ops[i];
            if (o.id.lamport > clock) clock = o.id.lamport;
            if (known[i]) continue;
            // An op at or below the pruned frontier is absorbed:
            // the frontier state (a snapshot, or compact's
            // retained state) already reflects the actor's chain
            // prefix up to that lamport, and peers behind the
            // frontier are caught up by snapshot, so the op is
            // never needed from the log again. Skipping it also
            // avoids re-applying a creation op, which would
            // re-link its node's holder. A group member in
            // this position is counted satisfied: it completes
            // its group without applying. Above the frontier
            // every op applies and records, even one whose
            // effect a snapshot already reflected: the log is
            // the replication source for peers above the
            // frontier, and apply is idempotent for such
            // re-deliveries. Two shapes still fall through and
            // apply below the frontier (below_frontier_exempt):
            // an op acting on a pruned node, and a husked
            // node's creation op, which also carries its holder
            // entry's LWW update — skipping it would leave the
            // entry winner behind the one replicas that
            // applied it computed. Unchained legacy ops keep
            // the older rule (skip only when the effect is
            // present): a version 1 stream has no chain prefix
            // to certify, so a below-frontier legacy op may be
            // filling a genuine gap.
            {
                const auto pit = pruned_frontier_.find(o.id.actor);
                const std::uint64_t frontier_for_actor =
                    pit == pruned_frontier_.end() ? 0 : pit->second.lamport;
                if (o.id.lamport <= frontier_for_actor &&
                    (effect_present(o) ||
                     (o.chained && !below_frontier_exempt(o)))) {
                    if (o.group_lamport == 0) continue;
                    const detail::op_id gid = detail::group_id(o);
                    auto git = groups_.find(gid);
                    if (git != groups_.end() &&
                        git->second.size != o.group_size)
                        continue;  // malformed: size disagrees
                    if (git == groups_.end()) {
                        groups_.emplace(
                            gid, group_state{o.group_size, 0, {}});
                        git = groups_.find(gid);
                    }
                    git->second.satisfied.push_back(o.id);
                    pending_ids_.insert(o.id);
                    continue;
                }
            }
            if (o.group_lamport != 0) {
                // Grouped op: never apply alone. Buffer it and let
                // retry_pending() apply the group once every member
                // is held, so a peer that has only part of a group
                // observes nothing of it. A member whose group size
                // disagrees with the size already held for the group
                // is malformed: drop it (the group it claims can
                // never complete).
                const detail::op_id gid = detail::group_id(o);
                auto git = groups_.find(gid);
                if (git != groups_.end() &&
                    git->second.size != o.group_size)
                    continue;
                if (git == groups_.end()) {
                    groups_.emplace(
                        gid, group_state{o.group_size, 0, {}});
                    git = groups_.find(gid);
                }
                ++git->second.held;
                const detail::op_id id = o.id;
                pending_.push_back(std::move(o));
                pending_ids_.insert(id);
                continue;
            }
            const std::error_code ec = apply_op(o);
            if (!ec) {
                record(std::move(o));
            } else if (ec == make_error_code(errc::invalid_argument)) {
                // Malformed op: drop it. It can never apply anywhere.
                dropped_malformed_ = true;
            } else {
                // The op is moved, never copied (it holds a
                // unique_ptr for text_delete targets); capture the
                // id first — a moved-from op id is still a valid
                // id, but reading it after the move would be
                // needlessly obscure.
                const detail::op_id id = o.id;
                pending_.push_back(std::move(o));
                pending_ids_.insert(id);
            }
        }
        retry_pending();
        return dropped_malformed_ ? make_error_code(errc::bad_data)
                                  : std::error_code{};
    }

    // The doc's state vector: the per-actor chain heads. A head
    // is a sound coverage claim because ops chain per actor
    // (each op names its actor's previous op and applies only
    // on top of it): the applied set per actor is always one
    // chain prefix, so every op at or below the head is
    // reflected here, and the head's hash pins which op sits
    // at the tip.
    void current_vector(crdt::state_vector& out) const { out = heads_; }

    // One step of a patch path chain for the node `cur`: the
    // segment locating it under its holder, and the holder's id.
    // Resolved through the node's holder link, not the op log:
    // the creating op's key goes stale when a restore moves the
    // node to another key, and the creating op is gone entirely
    // when it was pruned by compact() or never in this doc's log
    // (a loaded snapshot). The holder link is the node's current
    // location, so the chain resolves for every surviving node.
    // Returns false when the node is gone (pruned, or never in
    // the table) or its holder link cannot hold a node (a counter
    // or text holder). `is_map` says whether the step contributes
    // a key (map-held) or an index (list-held, consumed from the
    // record's slice by the caller).
    bool chain_step(const detail::op_id& cur, detail::op_id& holder,
                    bool& is_map, std::string& key) {
        detail::node* n = find_node(cur);
        if (n == nullptr || n->holder_node == nullptr) return false;
        detail::node* h = n->holder_node;
        holder = h->id;
        if (h->type == detail::node::kind::map) {
            is_map = true;
            key = n->holder_key;
            return true;
        }
        if (h->type == detail::node::kind::list) {
            is_map = false;
            return true;
        }
        return false;
    }

    // Drop the patch records compact() is about to make
    // unconvertible: a record whose op is pruned, or whose parent
    // chain names a node compact() dropped. take_patches()
    // rebuilds the path from the holder links, so a record whose
    // chain no longer resolves can never convert again. The
    // record is marked dropped (op = k_root_id, which is never a
    // real op id) and skipped at drain time; its indices stay in
    // patch_indices_ until the next drain clears them. Drain
    // before compacting if you need the patches for the pruned
    // ops. Runs after the node drops, so the table it walks is
    // the final one.
    void drop_pruned_patches(
        const detail::flat_set<detail::op_id, detail::op_id_hash>& pruned) {
        for (std::size_t base = 0; base < patch_count_;
             base += kPatchBlockSize) {
            const std::size_t block = base / kPatchBlockSize;
            const std::size_t n =
                std::min(kPatchBlockSize, patch_count_ - base);
            for (std::size_t i = 0; i < n; ++i) {
                patch_record& rec = patch_blocks_[block][i];
                if (rec.op == detail::k_root_id) continue;
                // The pruned check comes first: the op may already
                // be erased from the log when this runs.
                if (pruned.contains(rec.op)) {
                    rec.op = detail::k_root_id;
                    continue;
                }
                const detail::op* found = log_.find(rec.op);
                if (found == nullptr) continue;
                bool survives = true;
                detail::op_id cur =
                    found->kind == detail::op_kind::counter_inc
                        ? found->target
                        : found->parent;
                std::size_t steps = 0;
                while (survives && cur != detail::k_root_id) {
                    // A chain visits distinct nodes (holder links
                    // never cycle: restores reject ancestors, and
                    // snapshots enforce the order), so the node
                    // count bounds the walk.
                    if (++steps > nodes_.size()) {
                        survives = false;
                        break;
                    }
                    detail::op_id holder;
                    bool is_map = false;
                    std::string key;
                    if (!chain_step(cur, holder, is_map, key)) {
                        survives = false;
                        break;
                    }
                    cur = holder;
                }
                if (!survives) rec.op = detail::k_root_id;
            }
        }
    }

    // The nodes reachable from the root through live links: a map
    // entry that is not removed, a visible list element. Used by
    // compact() to find tombstoned subtrees.
    void reachable_nodes(
        detail::flat_set<detail::op_id, detail::op_id_hash>& reachable) {
        std::vector<detail::node*> stack;
        stack.push_back(root());
        while (!stack.empty()) {
            detail::node* n = stack.back();
            stack.pop_back();
            if (!reachable.insert(n->id)) continue;
            switch (n->type) {
                case detail::node::kind::map:
                    for (auto& [k, e] : n->entries) {
                        (void)k;
                        if (!e.removed && e.child != nullptr)
                            stack.push_back(e.child);
                    }
                    break;
                case detail::node::kind::list:
                case detail::node::kind::text:
                    for (detail::node::list_element* el : n->visible_) {
                        if (el->child != nullptr) stack.push_back(el->child);
                    }
                    break;
                case detail::node::kind::counter:
                    break;
            }
        }
    }

    // Drop a tombstoned subtree rooted at `n`: free every node's
    // members and record every node id as pruned (gone for
    // good). Husk-marked roots never reach here — their
    // subtrees are retained for a later restore (see
    // drop_tombstoned_subtrees). The holder's link to the root
    // is cleared by the caller. The node structs themselves
    // stay in the arena (and in the node table, emptied) — the
    // arena never shrinks — but their heap storage
    // (entries/slots tables, element payloads) is freed, and
    // the tables are left empty for reuse.
    void drop_subtree(detail::node* n) {
        std::vector<detail::node*> stack;
        stack.push_back(n);
        std::vector<detail::node*> order;
        while (!stack.empty()) {
            detail::node* cur = stack.back();
            stack.pop_back();
            order.push_back(cur);
            switch (cur->type) {
                case detail::node::kind::map:
                    for (auto& [k, e] : cur->entries) {
                        (void)k;
                        if (e.child != nullptr) stack.push_back(e.child);
                    }
                    break;
                case detail::node::kind::list:
                case detail::node::kind::text:
                    for (auto& [id, el] : cur->elements) {
                        (void)id;
                        if (el->child != nullptr) stack.push_back(el->child);
                    }
                    break;
                case detail::node::kind::counter:
                    break;
            }
        }
        // Children first, so a node's members are freed before the
        // node itself is emptied.
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            detail::node* cur = *it;
            for (auto& [id, el] : cur->elements) {
                (void)id;
                el->~list_element();
            }
            cur->elements.clear();
            cur->entries.clear();
            cur->slots.clear();
            cur->visible_.clear();
            cur->root_children.clear();
            cur->sum_hi = 0;
            cur->sum_lo = 0;
            cur->holder_node = nullptr;
            cur->holder_element = nullptr;
            cur->holder_key.clear();
            cur->version = 0;
            pruned_nodes_.insert(cur->id);
        }
    }

    // Drop the tombstoned subtrees whose root op id is at or below
    // the frontier. A subtree root is a node that is not reachable
    // from the root, whose holder IS reachable: its link to the
    // holder is dead (a removed map entry, a tombstoned list
    // element) or absent (a losing LWW put's orphaned node). The
    // invariant that a tombstoned subtree holds no visible node is
    // verified here, not assumed: a subtree that contains a
    // visible node is kept whole.
    void drop_tombstoned_subtrees(
        const detail::flat_set<detail::op_id, detail::op_id_hash>& reachable,
        const crdt::state_vector& frontier) {
        const auto below = [&](const detail::op_id& id) {
            const auto fit = frontier.find(id.actor);
            const std::uint64_t f =
                fit == frontier.end() ? 0 : fit->second.lamport;
            return id.lamport <= f;
        };
        std::vector<detail::node*> roots;
        for (auto& [id, n] : nodes_) {
            (void)id;
            if (n->id == detail::k_root_id || is_pruned(n->id) ||
                n->dropped_husk)
                continue;
            if (reachable.contains(n->id)) continue;
            detail::node* holder = n->holder_node;
            if (holder == nullptr) continue;
            if (!reachable.contains(holder->id)) continue;
            if (!below(n->id)) continue;
            roots.push_back(n);
        }
        for (detail::node* r : roots) {
            bool all_dead = true;
            std::vector<detail::node*> stack;
            stack.push_back(r);
            while (!stack.empty() && all_dead) {
                detail::node* cur = stack.back();
                stack.pop_back();
                if (reachable.contains(cur->id)) {
                    all_dead = false;
                    break;
                }
                switch (cur->type) {
                    case detail::node::kind::map:
                        for (auto& [k, e] : cur->entries) {
                            (void)k;
                            if (e.child != nullptr) stack.push_back(e.child);
                        }
                        break;
                    case detail::node::kind::list:
                    case detail::node::kind::text:
                        for (auto& [id, el] : cur->elements) {
                            (void)id;
                            if (el->child != nullptr)
                                stack.push_back(el->child);
                        }
                        break;
                    case detail::node::kind::counter:
                        break;
                }
            }
            if (!all_dead) continue;
            // Clear the holder's link to this subtree — but only
            // if it still points at this node. A losing LWW put's
            // orphan keeps a stale holder link: the holder's
            // entry now points at the winning node, and clearing
            // it would disconnect the visible state. The holder
            // becomes a husk (see map_entry::husk): it held a
            // container, so a later duplicate creation op or
            // restore may bring the node back — and only a
            // marked husk may. The husk records the node's kind
            // tag in its scalar, so a wrong-kind op cannot
            // rebuild it as another kind.
            detail::node* holder = r->holder_node;
            bool husk_marked = false;
            if (holder->type == detail::node::kind::map) {
                auto* entry = holder->entries.find(r->holder_key);
                if (entry != nullptr && entry->child == r) {
                    entry->child = nullptr;
                    entry->husk = true;
                    entry->husk_id = r->id;
                    entry->scalar.tag = tag_for_node_kind(r->type);
                    entry->scalar.scalar = std::monostate{};
                    husk_marked = true;
                }
            } else {
                detail::node::list_element* el = r->holder_element;
                if (el != nullptr && el->child == r) {
                    el->child = nullptr;
                    el->husk = true;
                    el->scalar.tag = tag_for_node_kind(r->type);
                    el->scalar.scalar = std::monostate{};
                    husk_marked = true;
                }
            }
            if (husk_marked) {
                husk_ids_.insert(r->id);
                if (holder->type == detail::node::kind::map)
                    husk_holders_[r->id] = {holder->id, r->holder_key};
                // Retain the subtree: a restore must bring back
                // the same state a doc that never compacted
                // would restore (counter totals, list elements,
                // map entries), and the ops that built that
                // state sit below the frontier, so no sync will
                // ever re-send them. The root is flagged absent
                // (find_node hides it) until a restore or a
                // duplicate creation op materializes it; the
                // subtree becomes droppable when the holder's
                // husk proof is overwritten.
                r->dropped_husk = true;
            } else {
                drop_subtree(r);
            }
        }
    }

    // Drop the tombstoned leaf elements of live lists whose op id
    // is at or below the frontier. A leaf is an element with no
    // list children and no child node; dropping one can make its
    // (tombstoned) parent a leaf, so a worklist repeats until
    // nothing more is droppable. The element stays in the elements
    // table as a husk — the table has no erase, and the struct
    // lives in the arena, which never shrinks — but it is unlinked
    // from the RGA order (its parent's children, or the root
    // list) and its payload is freed, so it holds no visible state
    // and costs no walk. A late op referencing it still finds it
    // in the table, so it applies instead of waiting forever.
    // The version bump invalidates the lazy subtree-count caches.
    void drop_leaf_tombstones(
        const crdt::state_vector& frontier) {
        const auto below = [&](const detail::op_id& id) {
            const auto fit = frontier.find(id.actor);
            const std::uint64_t f =
                fit == frontier.end() ? 0 : fit->second.lamport;
            return id.lamport <= f;
        };
        std::vector<std::pair<detail::node*, detail::node::list_element*>>
            work;
        for (auto& [id, n] : nodes_) {
            (void)id;
            if (is_pruned(n->id) || n->dropped_husk) continue;
            if (n->type != detail::node::kind::list &&
                n->type != detail::node::kind::text)
                continue;
            for (auto& [eid, el] : n->elements) {
                (void)eid;
                if (!el->tombstoned || el->child != nullptr ||
                    !el->children.empty())
                    continue;
                if (below(el->id)) work.emplace_back(n, el);
            }
        }
        for (std::size_t i = 0; i < work.size(); ++i) {
            detail::node* list = work[i].first;
            detail::node::list_element* el = work[i].second;
            if (!el->tombstoned || el->child != nullptr ||
                !el->children.empty())
                continue;
            detail::node::list_element* parent_el = el->parent;
            std::vector<detail::node::list_element*>* siblings =
                parent_el == nullptr ? &list->root_children
                                     : &parent_el->children;
            const auto pos =
                std::find(siblings->begin(), siblings->end(), el);
            if (pos != siblings->end()) siblings->erase(pos);
            // A husk keeps its scalar: it is the dropped node's
            // kind tag, the only record of what the element was.
            // A scalar leaf's payload is freed as before.
            if (!el->husk) el->scalar = detail::payload{};
            ++list->version;
            if (parent_el != nullptr && parent_el->tombstoned &&
                parent_el->child == nullptr &&
                parent_el->children.empty() && below(parent_el->id))
                work.emplace_back(list, parent_el);
        }
    }

    // Prune the op log and tombstoned nodes against a frontier the
    // app asserts is stable. Validates first: a frontier entry
    // beyond this doc's state vector for that actor (including an
    // actor this doc has never seen), naming a lamport that is
    // not a position on the actor's chain, or carrying a hash
    // that disagrees with the op at that position is
    // invalid_argument, and nothing is pruned. The frontier is
    // merged into the pruned frontier first, so a second compact
    // with a lower frontier still prunes everything below the
    // merged one.
    std::error_code compact(const crdt::state_vector& stable_frontier) {
        // Resolve every entry to the head this doc actually holds
        // at that lamport, so the merged frontier carries verified
        // hashes even when the caller named only lamports.
        crdt::state_vector resolved;
        for (const auto& [actor, want] : stable_frontier) {
            if (actor == 0) return make_error_code(errc::invalid_argument);
            if (want.lamport == 0) continue;
            const detail::chain_head have = chain_head_for(actor);
            if (want.lamport > have.lamport)
                return make_error_code(errc::invalid_argument);
            detail::chain_head at = have;
            if (want.lamport < have.lamport) {
                const detail::op* oit = log_.find({want.lamport, actor});
                if (oit != nullptr) {
                    at = {want.lamport, oit->hash};
                } else {
                    const auto fit = pruned_frontier_.find(actor);
                    if (fit == pruned_frontier_.end() ||
                        want.lamport > fit->second.lamport)
                        return make_error_code(errc::invalid_argument);
                    at = {want.lamport,
                          want.lamport == fit->second.lamport
                              ? fit->second.hash
                              : 0};
                }
            }
            if (want.hash != 0 && at.hash != 0 && want.hash != at.hash)
                return make_error_code(errc::invalid_argument);
            resolved[actor] = at;
        }
        for (const auto& [actor, head] : resolved) {
            detail::chain_head& v = pruned_frontier_[actor];
            if (head.lamport > v.lamport) v = head;
        }
        const auto below = [&](const detail::op_id& id) {
            const auto fit = pruned_frontier_.find(id.actor);
            const std::uint64_t f =
                fit == pruned_frontier_.end() ? 0 : fit->second.lamport;
            return id.lamport <= f;
        };
        // The prune set: ops below the frontier. A group is pruned
        // only when EVERY member is below it: pruning part of a
        // group would deliver a partial group later, which a peer
        // can never complete.
        std::map<detail::op_id, bool> group_prunable;
        log_.for_each([&](const detail::op& o) {
            if (o.group_lamport == 0) return;
            const detail::op_id gid = detail::group_id(o);
            const bool prunable = below(o.id);
            const auto git = group_prunable.find(gid);
            if (git == group_prunable.end()) {
                group_prunable.emplace(gid, prunable);
            } else if (!prunable) {
                git->second = false;
            }
        });
        detail::flat_set<detail::op_id, detail::op_id_hash> pruned;
        log_.for_each([&](const detail::op& o) {
            bool prune = below(o.id);
            if (prune && o.group_lamport != 0) {
                const auto git = group_prunable.find(detail::group_id(o));
                prune = git != group_prunable.end() && git->second;
            }
            if (prune) pruned.insert(o.id);
        });
        // Erase the pruned ops from the log, drop the tombstoned
        // subtrees and leaves, then drop the patch records the
        // prune makes unconvertible (it walks the node table, so
        // it runs after the drops).
        log_.erase_if(
            [&](const detail::op& o) { return pruned.contains(o.id); });
        detail::flat_set<detail::op_id, detail::op_id_hash> reachable;
        reachable_nodes(reachable);
        drop_tombstoned_subtrees(reachable, pruned_frontier_);
        drop_leaf_tombstones(pruned_frontier_);
        drop_pruned_patches(pruned);
        ++generation_;
        invalidate_chains();  // pruned links break verified chains
        // A pending op may now be resolvable: its dependency was a
        // pruned tombstone, or its parent is pruned and it applies
        // as a no-op.
        retry_pending();
        // Compaction prunes the log the undo/redo stacks invert
        // against, so both stacks are cleared: the pruned history
        // cannot be undone or redone. The snapshot is a new base
        // for the same reason (see load_snapshot: it swaps in a
        // fresh impl with empty stacks).
        undo_stack_.clear();
        redo_stack_.clear();
        pending_undo_.clear();
        return std::error_code{};
    }

    // Materialize the applied state as plain data for the snapshot
    // codec. Nodes are sorted by id, map entries by key, list
    // elements by id, counter slots by actor, so a snapshot is
    // deterministic for a given state.
    detail::snapshot_data build_snapshot_data() const {
        detail::snapshot_data data;
        current_vector(data.frontier);
        data.pruned.reserve(pruned_nodes_.size());
        pruned_nodes_.for_each(
            [&](const detail::op_id& id) { data.pruned.push_back(id); });
        std::sort(data.pruned.begin(), data.pruned.end());
        std::vector<detail::node*> nodes;
        nodes.reserve(nodes_.size());
        for (auto& [id, n] : nodes_) {
            (void)id;
            if (is_pruned(n->id)) continue;
            nodes.push_back(n);
        }
        std::sort(nodes.begin(), nodes.end(),
                  [](detail::node* a, detail::node* b) {
                      return a->id < b->id;
                  });
        for (detail::node* n : nodes) {
            detail::snapshot_node sn;
            sn.kind = n->type;
            sn.id = n->id;
            sn.husk = n->dropped_husk;
            if (n->holder_node != nullptr) {
                sn.holder = n->holder_node->id;
                sn.holder_key = n->holder_key;
                sn.holder_element = n->holder_element == nullptr
                                        ? detail::k_root_id
                                        : n->holder_element->id;
            }
            switch (n->type) {
                case detail::node::kind::map: {
                    std::vector<std::pair<std::string,
                                          detail::node::map_entry*>>
                        entries;
                    entries.reserve(n->entries.size());
                    for (auto& [k, e] : n->entries)
                        entries.emplace_back(k, &e);
                    std::sort(entries.begin(), entries.end(),
                              [](const auto& a, const auto& b) {
                                  return a.first < b.first;
                              });
                    for (auto& [k, e] : entries) {
                        detail::snapshot_entry se;
                        se.key = k;
                        se.last_op = e->last_op;
                        se.removed = e->removed;
                        if (e->child != nullptr) {
                            se.child = e->child->id;
                        } else {
                            se.scalar = e->scalar;
                            se.husk = e->husk;
                            se.husk_id = e->husk_id;
                        }
                        sn.entries.push_back(std::move(se));
                    }
                    break;
                }
                case detail::node::kind::list:
                case detail::node::kind::text: {
                    std::vector<detail::node::list_element*> els;
                    els.reserve(n->elements.size());
                    for (auto& [id, el] : n->elements) {
                        (void)id;
                        els.push_back(el);
                    }
                    std::sort(els.begin(), els.end(),
                              [](detail::node::list_element* a,
                                 detail::node::list_element* b) {
                                  return a->id < b->id;
                              });
                    for (detail::node::list_element* el : els) {
                        detail::snapshot_element se;
                        se.id = el->id;
                        se.after = el->after;
                        se.tombstoned = el->tombstoned;
                        se.removed_by = el->removed_by;
                        se.claim_stamp = el->claim_stamp;
                        se.claim_anchor = el->claim_anchor;
                        if (el->child != nullptr) {
                            se.child = el->child->id;
                        } else {
                            se.scalar = el->scalar;
                            se.husk = el->husk;
                        }
                        sn.elements.push_back(std::move(se));
                    }
                    break;
                }
                case detail::node::kind::counter: {
                    std::vector<std::pair<
                        std::uint64_t,
                        std::pair<std::uint64_t, std::int64_t>>>
                        slots;
                    slots.reserve(n->slots.size());
                    for (auto& [actor, slot] : n->slots)
                        slots.emplace_back(actor, slot);
                    std::sort(slots.begin(), slots.end(),
                              [](const auto& a, const auto& b) {
                                  return a.first < b.first;
                              });
                    sn.slots = std::move(slots);
                    break;
                }
            }
            data.nodes.push_back(std::move(sn));
        }
        return data;
    }

    std::error_code snapshot_to(std::vector<std::uint8_t>& out) const {
        out = detail::encode_snapshot(build_snapshot_data());
        return std::error_code{};
    }

    // Replace this impl's state with the snapshot's. The impl must
    // be fresh (only the root node, an empty log, nothing pending):
    // the snapshot is the new base. The clock never goes down —
    // `clock_floor` is the old doc's clock, and op ids must stay
    // unique — so it is the max of the old clock and the
    // frontier's. Three passes, in no assumed order: create the
    // nodes, fill their contents and rebuild the visible
    // sequences, then restore the holder links (which the
    // visibility walk and compaction rely on, including the stale
    // ones a losing put leaves behind).
    void reset_from_snapshot(const detail::snapshot_data& data,
                             std::uint64_t clock_floor) {
        for (const detail::snapshot_node& sn : data.nodes)
            create_node(sn.id, sn.kind);
        for (const detail::snapshot_node& sn : data.nodes) {
            detail::node* n = find_node(sn.id);
            switch (sn.kind) {
                case detail::node::kind::map: {
                    for (const detail::snapshot_entry& se : sn.entries) {
                        detail::node::map_entry& e =
                            n->entries[se.key];
                        e.last_op = se.last_op;
                        e.removed = se.removed;
                        if (se.child != detail::k_root_id) {
                            detail::node* child = find_node(se.child);
                            if (child == nullptr) {
                                // The snapshot names a child no
                                // node in it carries: the entry is
                                // a husk for that id. The codec
                                // rejects this shape, so this is
                                // defensive only.
                                e.husk = true;
                                e.husk_id = se.child;
                            } else {
                                e.child = child;
                            }
                        } else {
                            e.scalar = se.scalar;
                            e.husk = se.husk;
                            e.husk_id = se.husk_id;
                            if (e.husk) {
                                husk_ids_.insert(e.husk_id);
                                husk_holders_[e.husk_id] = {n->id, se.key};
                            }
                        }
                    }
                    break;
                }
                case detail::node::kind::list:
                case detail::node::kind::text: {
                    // Create the elements first (in whatever order
                    // the snapshot lists them), then link them:
                    // an element's `after` may sort after it.
                    for (const detail::snapshot_element& se : sn.elements) {
                        detail::node::list_element el;
                        el.id = se.id;
                        el.after = se.after;
                        el.tombstoned = se.tombstoned;
                        el.removed_by = se.removed_by;
                        el.claim_stamp = se.claim_stamp;
                        el.claim_anchor = se.claim_anchor;
                        if (se.child != detail::k_root_id) {
                            detail::node* child = find_node(se.child);
                            if (child == nullptr) {
                                // The snapshot names a child no
                                // node in it carries: the element
                                // is a husk. The codec rejects this
                                // shape, so this is defensive only.
                                el.husk = true;
                            } else {
                                el.child = child;
                            }
                        } else {
                            el.scalar = se.scalar;
                            el.husk = se.husk;
                            if (el.husk) husk_ids_.insert(el.id);
                        }
                        auto* stored = new (arena_.allocate(
                            sizeof(detail::node::list_element),
                            alignof(detail::node::list_element)))
                            detail::node::list_element(std::move(el));
                        n->elements.insert(stored->id, stored);
                        element_ids_.insert(stored->id);
                    }
                    // Link the elements by their position claims
                    // and rebuild the visible sequence (the same
                    // rebuild a cycle-forming move uses, so a
                    // snapshot carrying moved elements restores
                    // the exact order its doc had).
                    rebuild_list_order(n);
                    break;
                }
                case detail::node::kind::counter: {
                    for (const auto& [actor, slot] : sn.slots) {
                        n->slots[actor] = slot;
                        detail::add_i64_to_128(n->sum_hi, n->sum_lo,
                                               slot.second);
                    }
                    break;
                }
            }
        }
        for (const detail::snapshot_node& sn : data.nodes) {
            // The root has no holder; every other node is held by
            // some node, possibly the root (whose id is k_root_id,
            // so the holder cannot be told apart from "none" by
            // its id alone — the node's own id is the test).
            if (sn.id == detail::k_root_id) continue;
            detail::node* n = find_node(sn.id);
            detail::node* holder = find_node(sn.holder);
            n->holder_node = holder;
            n->holder_key = sn.holder_key;
            n->holder_element =
                sn.holder_element == detail::k_root_id
                    ? nullptr
                    : *holder->elements.find(sn.holder_element);
        }
        // Husk interiors are absent until materialized; flag
        // them only now, after the linking above used find_node.
        for (const detail::snapshot_node& sn : data.nodes)
            if (sn.husk) find_node(sn.id)->dropped_husk = true;
        pruned_frontier_ = data.frontier;
        heads_ = data.frontier;
        for (const detail::op_id& id : data.pruned)
            pruned_nodes_.insert(id);
        // The chain continues from the snapshot's coverage of
        // this actor; load_snapshot's replay of the ops above
        // the frontier then raises own_last_ back to this
        // actor's real tip, so the chain never forks.
        const auto own_fit = data.frontier.find(actor_id);
        own_last_ =
            own_fit == data.frontier.end() ? 0 : own_fit->second.lamport;
        own_last_hash_ =
            own_fit == data.frontier.end() ? 0 : own_fit->second.hash;
        clock = clock_floor;
        for (const auto& [actor, head] : data.frontier)
            if (head.lamport > clock) clock = head.lamport;
    }

    // Build a doc holding the same visible state, for transaction
    // validation. After compaction the op log no longer rebuilds
    // the state, so the copy comes from a snapshot instead.
    std::error_code clone_for_validation(
        std::unique_ptr<detail::doc_core>& out) const {
        auto copy =
            std::make_unique<detail::doc_core>(actor_id, hooks_);
        if (!pruned_frontier_.empty()) {
            std::vector<std::uint8_t> bytes;
            if (const std::error_code ec = snapshot_to(bytes); ec)
                return ec;
            if (const std::error_code ec = copy->load_snapshot(bytes); ec)
                return ec;
        } else {
            std::vector<std::uint8_t> bytes;
            if (const std::error_code ec = save_to(bytes); ec) return ec;
            if (const std::error_code ec = copy->load(bytes); ec) return ec;
        }
        out = std::move(copy);
        return std::error_code{};
    }

    std::error_code put_impl(const path& parent, const std::string& key,
                             const detail::payload& data) {
        detail::node* p = nullptr;
        if (const std::error_code ec = resolve_node(parent, p); ec) return ec;
        if (p->type != detail::node::kind::map)
            return make_error_code(errc::type_mismatch);
        // Capture the entry's pre-image before the op applies: the
        // undo of this put restores it.
        undo_member m;
        m.kind = detail::op_kind::map_put;
        m.parent = p->id;
        m.key = key;
        m.payload = data;
        const auto* entry = p->entries.find(key);
        if (entry == nullptr || entry->removed) {
            m.pre_absent = true;
        } else if (entry->child != nullptr) {
            m.pre_absent = false;
            m.pre_child = entry->child->id;
        } else {
            m.pre_absent = false;
            m.pre_scalar = entry->scalar;
        }
        detail::op o = new_op(detail::op_kind::map_put);
        o.parent = p->id;
        o.key = key;
        o.data = data;
        m.orig = o.id;
        detail::node::kind created_kind;
        if (node_kind_for_tag(data.tag, created_kind)) m.node = o.id;
        // Local op: the parent was resolved through the visible tree.
        if (const std::error_code ec = apply_op(o, true); ec) return ec;
        record(std::move(o));
        pending_undo_.push_back(std::move(m));
        return std::error_code{};
    }

    std::error_code insert_impl(const path& parent, std::size_t index,
                                const detail::payload& data) {
        detail::node* p = nullptr;
        if (const std::error_code ec = resolve_node(parent, p); ec) return ec;
        if (p->type != detail::node::kind::list)
            return make_error_code(errc::type_mismatch);
        if (index > p->visible_.size()) return make_error_code(errc::invalid_argument);
        detail::op o = new_op(detail::op_kind::list_insert);
        o.parent = p->id;
        o.after = index == 0 ? detail::k_root_id : p->visible_[index - 1]->id;
        o.data = data;
        undo_member m;
        m.kind = detail::op_kind::list_insert;
        m.parent = p->id;
        m.after = o.after;
        m.payload = data;
        m.target = o.id;  // the element's id is the op's id
        m.orig = o.id;
        detail::node::kind created_kind;
        if (node_kind_for_tag(data.tag, created_kind)) m.node = o.id;
        // Local op: the parent was resolved through the visible tree.
        if (const std::error_code ec = apply_op(o, true); ec) return ec;
        record(std::move(o));
        pending_undo_.push_back(std::move(m));
        return std::error_code{};
    }

    std::error_code move_impl(const path& list, std::size_t from,
                              std::size_t to) {
        detail::node* p = nullptr;
        if (const std::error_code ec = resolve_node(list, p); ec) return ec;
        if (p->type != detail::node::kind::list)
            return make_error_code(errc::type_mismatch);
        const std::size_t size = p->visible_.size();
        if (from >= size || to >= size)
            return make_error_code(errc::invalid_argument);
        if (from == to) return std::error_code{};  // already there: no op
        detail::node::list_element* el = p->visible_[from];
        // The anchor is the element that will precede the moved
        // element at its destination: the element at index
        // to - 1 of the list with the moved element removed
        // (the head when to == 0). Anchoring behind it puts the
        // element exactly at `to`: the move's stamp outranks
        // every sibling claim, so the element becomes the
        // anchor's first child, ahead of the anchor's existing
        // descendants.
        detail::op_id anchor = detail::k_root_id;
        if (to != 0)
            anchor = (to - 1 < from ? p->visible_[to - 1]
                                    : p->visible_[to])
                         ->id;
        undo_member m;
        m.kind = detail::op_kind::list_move;
        m.parent = p->id;
        m.target = el->id;
        m.after = anchor;
        m.pre_anchor = el->claim_anchor;
        detail::op o = new_op(detail::op_kind::list_move);
        o.parent = p->id;
        o.target = el->id;
        o.after = anchor;
        m.orig = o.id;
        // Local op: the list was resolved through the visible tree.
        if (const std::error_code ec = apply_op(o, true); ec) return ec;
        record(std::move(o));
        pending_undo_.push_back(std::move(m));
        return std::error_code{};
    }

    // The text/remove/increment mutations as impl methods, so the
    // public doc methods and the transaction's apply_intent share
    // them (put_impl/insert_impl already had this shape). The public
    // methods below are thin guards over these.
    std::error_code insert_text_impl(const path& target_path, std::size_t index,
                                     std::string_view text) {
        if (!detail::utf8_valid(text))
            return make_error_code(errc::invalid_argument);
        const std::size_t n = detail::utf8_count(text);
        if (n == 0) return std::error_code{};  // empty insert: no op
        detail::node* node = nullptr;
        if (const std::error_code ec = resolve_text(target_path, node); ec)
            return ec;
        if (index > node->visible_.size())
            return make_error_code(errc::invalid_argument);
        // Lamport reservation: the run's characters own the
        // lamports (clock, clock+n], and the op's own id is the
        // last character's. record() advances the clock to the
        // op's lamport, so no later op can reuse the range.
        if (clock > (std::numeric_limits<std::uint64_t>::max)() - n)
            return make_error_code(errc::invalid_argument);
        detail::op o;
        o.kind = detail::op_kind::text_insert;
        o.id = {clock + n, actor_id};
        o.prev_lamport = own_last_;
        o.prev_hash = own_last_hash_;
        o.parent = node->id;
        o.after = index == 0
                      ? detail::k_root_id
                      : node->visible_[index - 1]->id;
        o.data.tag = detail::payload_tag::string;
        o.data.scalar = std::string(text);
        undo_member m;
        m.kind = detail::op_kind::text_insert;
        m.parent = node->id;
        m.after = o.after;
        m.orig = o.id;
        m.text_base = o.id.lamport - n;
        m.text_n = n;
        // Local op: the target was resolved through the visible tree.
        if (const std::error_code ec = apply_op(o, true); ec) return ec;
        record(std::move(o));
        pending_undo_.push_back(std::move(m));
        return std::error_code{};
    }

    std::error_code delete_text_impl(const path& target_path, std::size_t index,
                                     std::size_t length) {
        if (length == 0) return std::error_code{};  // empty delete: no op
        detail::node* node = nullptr;
        if (const std::error_code ec = resolve_text(target_path, node); ec)
            return ec;
        if (index > node->visible_.size())
            return make_error_code(errc::invalid_argument);
        const std::size_t count =
            std::min(length, node->visible_.size() - index);
        // Capture the run before the op applies: the undo re-inserts
        // these characters at their original anchor.
        undo_member m;
        m.kind = detail::op_kind::text_delete;
        m.parent = node->id;
        m.text_after = index == 0
                           ? detail::k_root_id
                           : node->visible_[index - 1]->id;
        m.text_targets.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            detail::node::list_element* el = node->visible_[index + i];
            m.text_targets.push_back(el->id);
            m.text_run += std::get<std::string>(el->scalar.scalar);
        }
        detail::op o = new_op(detail::op_kind::text_delete);
        o.parent = node->id;
        o.targets =
            std::make_unique<std::vector<detail::op_id>>(m.text_targets);
        m.orig = o.id;
        // Local op: the target was resolved through the visible tree.
        if (const std::error_code ec = apply_op(o, true); ec) return ec;
        record(std::move(o));
        pending_undo_.push_back(std::move(m));
        return std::error_code{};
    }

    std::error_code remove_impl(const path& target_path) {
        impl::target t;
        if (const std::error_code ec = resolve_target(target_path, t); ec) return ec;
        undo_member m;
        if (t.is_key) {
            m.kind = detail::op_kind::map_remove;
            m.parent = t.parent->id;
            m.key = t.key;
            // Pre-image: the entry's current value (or absent).
            if (t.entry == nullptr || t.entry->removed) {
                m.pre_absent = true;
            } else if (t.entry->child != nullptr) {
                m.pre_absent = false;
                m.pre_child = t.entry->child->id;
            } else {
                m.pre_absent = false;
                m.pre_scalar = t.entry->scalar;
            }
        } else {
            m.kind = detail::op_kind::list_remove;
            m.parent = t.parent->id;
            m.target = t.element->id;
        }
        detail::op o;
        if (t.is_key) {
            o = new_op(detail::op_kind::map_remove);
            o.parent = t.parent->id;
            o.key = t.key;
        } else {
            o = new_op(detail::op_kind::list_remove);
            o.parent = t.parent->id;
            o.target = t.element->id;
        }
        m.orig = o.id;
        // Local op: the target was resolved through the visible tree.
        if (const std::error_code ec = apply_op(o, true); ec) return ec;
        record(std::move(o));
        pending_undo_.push_back(std::move(m));
        return std::error_code{};
    }

    std::error_code increment_impl(const path& target_path, std::int64_t delta) {
        impl::target t;
        if (const std::error_code ec = resolve_target(target_path, t); ec) return ec;
        detail::node* counter = nullptr;
        if (t.is_key) {
            if (t.entry->child == nullptr) return make_error_code(errc::type_mismatch);
            counter = t.entry->child;
        } else {
            if (t.element->child == nullptr) return make_error_code(errc::type_mismatch);
            counter = t.element->child;
        }
        if (counter->type != detail::node::kind::counter)
            return make_error_code(errc::type_mismatch);
        const auto* slot = counter->slots.find(actor_id);
        const std::int64_t mine = slot == nullptr ? 0 : slot->second;
        detail::op o = new_op(detail::op_kind::counter_inc);
        o.target = counter->id;
        o.delta = delta;
        o.total = detail::saturating_add(mine, delta);
        undo_member m;
        m.kind = detail::op_kind::counter_inc;
        m.target = counter->id;
        m.orig = o.id;
        m.pre_total = mine;
        m.post_total = o.total;
        // Local op: the counter was resolved through the visible tree.
        if (const std::error_code ec = apply_op(o, true); ec) return ec;
        m.post_value = counter->counter_value();
        record(std::move(o));
        // An increment that changes nothing (already saturated) has
        // nothing to undo: no member.
        if (m.pre_total != m.post_total)
            pending_undo_.push_back(std::move(m));
        return std::error_code{};
    }

    // Apply one staged intent to this doc (which must be in the
    // state the intent was validated against). Returns ok and, when
    // the intent created an op, its id in `created` ({0,0} when it
    // created none — an empty insert/delete). The created op's id
    // is (clock, actor): a new op's lamport is the current clock
    // (new_op assigns ++clock; a text_insert's op id is the top of
    // its reservation, and record() advances the clock to it).
    std::error_code apply_intent(const intent& in, detail::op_id& created) {
        created = detail::k_root_id;
        const std::size_t before = log_.size();
        std::error_code ec;
        switch (in.k) {
            case intent::kind::put:
                ec = put_impl(in.target, in.key, in.data);
                break;
            case intent::kind::insert:
                ec = insert_impl(in.target, in.index, in.data);
                break;
            case intent::kind::remove: ec = remove_impl(in.target); break;
            case intent::kind::increment:
                ec = increment_impl(in.target, in.delta);
                break;
            case intent::kind::insert_text:
                ec = insert_text_impl(in.target, in.index, in.text);
                break;
            case intent::kind::delete_text:
                ec = delete_text_impl(in.target, in.index, in.length);
                break;
            case intent::kind::move:
                ec = move_impl(in.target, in.index, in.to_index);
                break;
        }
        if (ec) return ec;
        if (log_.size() > before) created = {clock, actor_id};
        return std::error_code{};
    }

    // Apply a staged intent list as ONE atomic group. The intents
    // must already be validated against this doc's current state
    // (the caller re-validates on a scratch doc when the state moved
    // since staging). The first created op's id becomes the group
    // id, and the group size is the number of ops created (intents
    // that create no op contribute nothing). Fewer than two created
    // ops is NOT a group — they stay plain ops. The group tag is
    // patched into the logged ops after all members applied: the
    // tag is only read at save/load time, never during apply, so
    // patching the log is equivalent to tagging at creation and
    // needs no group context in new_op. Returns the first error;
    // on failure the doc may be partially modified (see
    // transaction::commit: the caller only calls this after the
    // intents validated, so a failure here is a bad_alloc, the same
    // class as a single-op failure — the structural atomicity is
    // the caller's).
    std::error_code apply_intents(const std::vector<intent>& intents) {
        std::vector<detail::op_id> created;
        created.reserve(intents.size());
        for (const intent& in : intents) {
            detail::op_id id;
            if (const std::error_code ec = apply_intent(in, id); ec) return ec;
            if (id != detail::k_root_id) created.push_back(id);
        }
        if (created.size() < 2) return std::error_code{};
        return tag_group(created);
    }

    // -- undo / redo --
    // True when the node is reachable from the root through live
    // links: every holder link on the chain points at the node. A
    // node that left the visible tree (a lost LWW race, a remove, a
    // tombstoned ancestor) is not visible, and an inverse op into
    // it would be invisible too. The walk mirrors record_patch's
    // verification, so the two can never disagree about visibility.
    bool is_visible(detail::node* n) const {
        if (n->chain_epoch == link_epoch_) return true;
        std::vector<detail::node*> visited;
        detail::node* cur = n;
        while (cur->holder_node != nullptr) {
            if (cur->chain_epoch == link_epoch_) break;
            detail::node* holder = cur->holder_node;
            if (holder->type == detail::node::kind::map) {
                const auto* entry =
                    holder->entries.find(cur->holder_key);
                if (entry == nullptr || entry->removed ||
                    entry->child != cur)
                    return false;
            } else if (holder->type == detail::node::kind::list) {
                detail::node::list_element* el = cur->holder_element;
                if (el == nullptr || el->child != cur || el->tombstoned)
                    return false;
            } else {
                return false;  // a counter or text node holds no node
            }
            visited.push_back(cur);
            cur = holder;
        }
        stamp_chain(visited,
                    cur->holder_node != nullptr && cur->chain_list_above);
        return true;
    }

    // True when the node holds any visible content: a live map entry,
    // a visible list/text element, or a counter slot. Undoing the op
    // that created a container is skipped while it holds content —
    // removing it would hide that work.
    bool node_has_visible_content(detail::node* n) const {
        switch (n->type) {
            case detail::node::kind::map:
                for (auto& [k, e] : n->entries) {
                    (void)k;
                    if (!e.removed) return true;
                }
                return false;
            case detail::node::kind::list:
            case detail::node::kind::text:
                return !n->visible_.empty();
            case detail::node::kind::counter:
                // A counter's visible content is its value, not its
                // slots: a slot whose total is 0 (an increment undone
                // back to its pre-image) contributes nothing, and a
                // zero-valued counter is indistinguishable from a
                // fresh one. Removing it hides nothing.
                return n->counter_value() != 0;
        }
        return false;
    }

    // Tag a set of just-created ops as one group, so peers see them
    // atomically. `created` are the op ids, in apply order; the first
    // member's lamport is the group id. Only called with >= 2 ops.
    // The tag is part of each member's hashed record, so tagging
    // re-seals the members' hash chain in order: each member after
    // the first re-points its prev_hash at the previous member's
    // new hash, and the actor's head follows the last member.
    std::error_code tag_group(const std::vector<detail::op_id>& created) {
        const std::uint64_t group_lamport = created[0].lamport;
        const std::uint32_t size =
            static_cast<std::uint32_t>(created.size());
        std::uint64_t prev_hash = 0;
        std::uint64_t prev_lamport = 0;
        bool first = true;
        for (const detail::op_id& id : created) {
            detail::op* found = log_.find_mut(id);
            if (found == nullptr)
                return make_error_code(errc::internal_error);
            detail::op& o = *found;
            o.group_lamport = group_lamport;
            o.group_size = size;
            if (!first) {
                o.prev_lamport = prev_lamport;
                o.prev_hash = prev_hash;
            }
            o.hash = detail::compute_op_hash(o);
            prev_lamport = o.id.lamport;
            prev_hash = o.hash;
            first = false;
        }
        const detail::op_id last = created.back();
        heads_[last.actor] = {last.lamport, prev_hash};
        if (last.actor == actor_id) own_last_hash_ = prev_hash;
        return std::error_code{};
    }

    // True when the text_insert member's run holds this character
    // id: one of its original characters, or a copy recorded on it
    // when a delete of the run was undone.
    static bool owns_text_char(const undo_member& m,
                               const detail::op_id& id) {
        if (m.kind != detail::op_kind::text_insert) return false;
        if (id.actor == m.orig.actor && id.lamport > m.text_base &&
            id.lamport <= m.text_base + m.text_n)
            return true;
        for (const detail::op_id& extra : m.text_extra)
            if (extra == id) return true;
        return false;
    }

    // Record the characters live just before a text insert is
    // undone: redoing the insert re-inserts exactly these, at
    // these places. `inverse` is the delete the undo applies; its
    // targets are the run's characters as they are now. The list
    // is in visible order, so consecutive entries whose
    // predecessor is the previous entry form one run at redo
    // time. A character already dead (a peer deleted it) is not
    // recorded: the redo must not resurrect it.
    void capture_text_deleted(redo_member& rm, const detail::op& inverse) {
        detail::node* parent = find_node(rm.undo.parent);
        if (parent == nullptr || inverse.targets == nullptr) return;
        detail::flat_set<detail::op_id, detail::op_id_hash> targets;
        for (const detail::op_id& id : *inverse.targets) targets.insert(id);
        rm.text_deleted.clear();
        detail::op_id pred = detail::k_root_id;
        for (detail::node::list_element* el : parent->visible_) {
            if (targets.contains(el->id)) {
                text_char_record rec;
                rec.ch = std::get<std::string>(el->scalar.scalar);
                rec.orig = el->id;
                rec.pred = pred;
                rm.text_deleted.push_back(std::move(rec));
            }
            pred = el->id;
        }
    }

    // Note the copies a text-insert inverse just made: undoing a
    // delete re-inserts its run as new characters, and undoing the
    // insert that created the run must delete those copies too.
    // Each copy stands in for one deleted character, in run
    // order, so copy j belongs to the insert whose run holds
    // deleted target j. The insert may be an earlier step (still
    // on the undo stack: record the copy on its member, for a
    // later undo to delete) or an earlier member of this step
    // (its inverse is built but not yet applied: extend the
    // pending delete's targets directly, through `redos`).
    void note_text_copies(const undo_member& deleted,
                          const detail::op_id& inv_id,
                          std::vector<detail::op>& inverses,
                          std::vector<redo_member>& redos,
                          std::size_t applied) {
        const std::size_t n = deleted.text_targets.size();
        if (n == 0) return;
        const std::uint64_t base = inv_id.lamport - n;
        for (std::size_t j = 0; j < n; ++j) {
            const detail::op_id deleted_id = deleted.text_targets[j];
            const detail::op_id copy{base + 1 + j, inv_id.actor};
            for (undo_step& step : undo_stack_) {
                for (undo_member& m : step) {
                    if (owns_text_char(m, deleted_id))
                        m.text_extra.push_back(copy);
                }
            }
            for (std::size_t k = applied + 1; k < inverses.size(); ++k) {
                if (owns_text_char(redos[k].undo, deleted_id)) {
                    if (inverses[k].targets != nullptr)
                        inverses[k].targets->push_back(copy);
                    redos[k].undo.text_extra.push_back(copy);
                }
            }
        }
    }

    // Where a redo re-created the character for `old`: in this
    // step's rebuilt members (1: the character does not exist
    // yet — its forward op applies later in this redo call) or on
    // the undo stack (2: an earlier redo call re-created it, so
    // it exists now). Returns 0 when no rebuilt member maps it.
    int remap_text_char(const detail::op_id& old, detail::op_id& current,
                        const std::vector<undo_member>& rebuilt) const {
        for (const undo_member& m : rebuilt) {
            for (const auto& [from, to] : m.text_remap) {
                if (from == old) {
                    current = to;
                    return 1;
                }
            }
        }
        for (const undo_step& step : undo_stack_) {
            for (const undo_member& m : step) {
                for (const auto& [from, to] : m.text_remap) {
                    if (from == old) {
                        current = to;
                        return 2;
                    }
                }
            }
        }
        return 0;
    }

    // Guard + build the inverse of one undo member. Returns false
    // when the member must be skipped (a peer has changed the same
    // spot, so inverting would clobber their edit); the caller drops
    // it. On success, `inverse` is the op to apply and `redo` is the
    // redo member for it (its counter fields are filled in by the
    // caller after the inverse applies). Nothing here mutates the
    // visible state — new_op only advances the Lamport clock, which
    // is harmless if the inverse is never applied.
    bool build_inverse(const undo_member& m, detail::op& inverse,
                       redo_member& redo) {
        redo.undo = m;
        switch (m.kind) {
            case detail::op_kind::map_put: {
                detail::node* parent = find_node(m.parent);
                if (parent == nullptr || !is_visible(parent)) return false;
                const auto* entry = parent->entries.find(m.key);
                if (entry == nullptr || entry->removed ||
                    entry->last_op != m.orig)
                    return false;
                if (m.node != detail::k_root_id) {
                    detail::node* created = find_node(m.node);
                    if (created == nullptr ||
                        node_has_visible_content(created))
                        return false;
                }
                // Inverse: restore the pre-image (absent -> remove).
                if (m.pre_absent) {
                    inverse = new_op(detail::op_kind::map_remove);
                    inverse.parent = m.parent;
                    inverse.key = m.key;
                } else if (m.pre_child != detail::k_root_id) {
                    detail::node* child = find_node(m.pre_child);
                    if (child == nullptr) return false;
                    inverse = new_op(detail::op_kind::map_restore);
                    inverse.parent = m.parent;
                    inverse.key = m.key;
                    inverse.target = m.pre_child;
                    inverse.data.tag = tag_for_node_kind(child->type);
                } else {
                    inverse = new_op(detail::op_kind::map_put);
                    inverse.parent = m.parent;
                    inverse.key = m.key;
                    inverse.data = m.pre_scalar;
                }
                redo.inverse = inverse.id;
                return true;
            }
            case detail::op_kind::map_remove: {
                detail::node* parent = find_node(m.parent);
                if (parent == nullptr || !is_visible(parent)) return false;
                const auto* entry = parent->entries.find(m.key);
                if (entry == nullptr || !entry->removed ||
                    entry->last_op != m.orig)
                    return false;
                // Removing a key that was not there changed nothing:
                // there is nothing to restore.
                if (m.pre_absent) return false;
                if (m.pre_child != detail::k_root_id) {
                    detail::node* child = find_node(m.pre_child);
                    if (child == nullptr) return false;
                    inverse = new_op(detail::op_kind::map_restore);
                    inverse.parent = m.parent;
                    inverse.key = m.key;
                    inverse.target = m.pre_child;
                    inverse.data.tag = tag_for_node_kind(child->type);
                } else {
                    inverse = new_op(detail::op_kind::map_put);
                    inverse.parent = m.parent;
                    inverse.key = m.key;
                    inverse.data = m.pre_scalar;
                }
                redo.inverse = inverse.id;
                return true;
            }
            case detail::op_kind::list_insert: {
                detail::node* parent = find_node(m.parent);
                if (parent == nullptr || !is_visible(parent)) return false;
                auto* found = parent->elements.find(m.target);
                if (found == nullptr) return false;
                detail::node::list_element* el = *found;
                if (el->tombstoned) return false;
                if (m.node != detail::k_root_id) {
                    detail::node* created = find_node(m.node);
                    if (created == nullptr ||
                        node_has_visible_content(created))
                        return false;
                }
                inverse = new_op(detail::op_kind::list_remove);
                inverse.parent = m.parent;
                inverse.target = m.target;
                redo.inverse = inverse.id;
                return true;
            }
            case detail::op_kind::list_remove: {
                detail::node* parent = find_node(m.parent);
                if (parent == nullptr || !is_visible(parent)) return false;
                auto* found = parent->elements.find(m.target);
                if (found == nullptr) return false;
                detail::node::list_element* el = *found;
                if (!el->tombstoned) return false;
                // Restore the element under its original id, so a
                // peer's concurrent edit inside the removed subtree
                // reappears. A fresh insert would create a new node
                // and lose that edit.
                inverse = new_op(detail::op_kind::list_restore);
                inverse.parent = m.parent;
                inverse.target = m.target;
                if (el->child != nullptr) {
                    inverse.data.tag = tag_for_node_kind(el->child->type);
                } else {
                    // A husk restores as the container it was: when
                    // its kind is no longer known (a snapshot that
                    // did not record it), no correct restore can be
                    // built, so the member is skipped like the map
                    // cases above skip a dropped child.
                    if (el->husk) {
                        detail::node::kind husk_kind;
                        if (!node_kind_for_tag(el->scalar.tag, husk_kind))
                            return false;
                    }
                    inverse.data = el->scalar;
                }
                redo.inverse = inverse.id;
                return true;
            }
            case detail::op_kind::list_move: {
                detail::node* parent = find_node(m.parent);
                if (parent == nullptr || !is_visible(parent)) return false;
                auto* found = parent->elements.find(m.target);
                if (found == nullptr) return false;
                detail::node::list_element* el = *found;
                // Invert only while my move still holds the
                // claim: a peer's later move superseded it, and
                // moving back would clobber theirs. A peer's
                // delete does not supersede the claim, so the
                // inverse still records (the element stays
                // deleted; its position claim returns).
                if (el->claim_stamp != m.orig) return false;
                inverse = new_op(detail::op_kind::list_move);
                inverse.parent = m.parent;
                inverse.target = m.target;
                inverse.after = m.pre_anchor;
                redo.inverse = inverse.id;
                return true;
            }
            case detail::op_kind::counter_inc: {
                detail::node* counter = find_node(m.target);
                if (counter == nullptr || !is_visible(counter)) return false;
                if (counter->type != detail::node::kind::counter)
                    return false;
                if (counter->counter_value() != m.post_value) return false;
                if (m.pre_total == m.post_total) return false;
                // The inverse restores MY slot to its pre-image
                // total — not the negated original delta, which
                // saturating clamping breaks.
                inverse = new_op(detail::op_kind::counter_inc);
                inverse.target = m.target;
                inverse.delta = clamped_diff(m.pre_total, m.post_total);
                inverse.total = m.pre_total;
                redo.inverse = inverse.id;
                redo.undo_total = m.pre_total;
                return true;
            }
            case detail::op_kind::text_insert: {
                detail::node* parent = find_node(m.parent);
                if (parent == nullptr || !is_visible(parent)) return false;
                // Delete the run's characters as they are now: the
                // originals, plus any copies undoing a delete made
                // of them. A copy is a new character; deleting only
                // the originals leaves the copies visible, so a
                // second undo of the insert would leave a ghost
                // of the run behind.
                std::vector<detail::op_id> ids;
                ids.reserve(m.text_n + m.text_extra.size());
                for (std::size_t i = 0; i < m.text_n; ++i)
                    ids.push_back({m.text_base + 1 + i, m.orig.actor});
                for (const detail::op_id& id : m.text_extra)
                    ids.push_back(id);
                bool any_live = false;
                for (const detail::op_id& cid : ids) {
                    auto* found = parent->elements.find(cid);
                    if (found != nullptr && !(*found)->tombstoned) {
                        any_live = true;
                        break;
                    }
                }
                if (!any_live) return false;
                inverse = new_op(detail::op_kind::text_delete);
                inverse.parent = m.parent;
                inverse.targets =
                    std::make_unique<std::vector<detail::op_id>>(
                        std::move(ids));
                redo.inverse = inverse.id;
                return true;
            }
            case detail::op_kind::text_delete: {
                detail::node* parent = find_node(m.parent);
                if (parent == nullptr || !is_visible(parent)) return false;
                for (const detail::op_id& id : m.text_targets) {
                    auto* found = parent->elements.find(id);
                    if (found == nullptr || !(*found)->tombstoned)
                        return false;
                }
                const std::size_t n = detail::utf8_count(m.text_run);
                if (n == 0) return false;
                if (clock > (std::numeric_limits<std::uint64_t>::max)() - n)
                    return false;
                detail::op inv;
                inv.kind = detail::op_kind::text_insert;
                inv.id = {clock + n, actor_id};
                inv.parent = m.parent;
                inv.after = m.text_after;
                inv.data.tag = detail::payload_tag::string;
                inv.data.scalar = m.text_run;
                clock = inv.id.lamport;  // reserve the range
                inverse = std::move(inv);
                redo.inverse = inverse.id;
                return true;
            }
            default:
                return false;  // a restore op is never undoable
        }
    }

    // Guard + build the forward op that re-applies one redo member.
    // Single-pair helper for the non-text kinds (and the defensive
    // text_insert fallback in build_redo): returns false when the
    // member must be skipped (the state no longer reflects the
    // undo's effect). On success, `forward` is the op to apply
    // and `rebuilt` is the undo member for it (for the undo stack,
    // if the redo succeeds). Nothing here mutates the visible
    // state.
    bool build_redo_one(const redo_member& rm, detail::op& forward,
                        undo_member& rebuilt) {
        const undo_member& m = rm.undo;
        switch (m.kind) {
            case detail::op_kind::map_put: {
                detail::node* parent = find_node(m.parent);
                if (parent == nullptr || !is_visible(parent)) return false;
                const auto* entry = parent->entries.find(m.key);
                // The state must still reflect the undo: the entry
                // holds the undo's effect (the pre-image restored,
                // or the key removed when it was absent before).
                if (entry == nullptr || entry->last_op != rm.inverse ||
                    entry->removed != m.pre_absent)
                    return false;
                if (m.node != detail::k_root_id) {
                    // The put created a container: re-attach the
                    // original node, so a peer's concurrent edit
                    // inside it (made while it was orphaned)
                    // reappears.
                    detail::node* node = find_node(m.node);
                    if (node == nullptr) return false;
                    forward = new_op(detail::op_kind::map_restore);
                    forward.parent = m.parent;
                    forward.key = m.key;
                    forward.target = m.node;
                    forward.data.tag = tag_for_node_kind(node->type);
                } else {
                    forward = new_op(detail::op_kind::map_put);
                    forward.parent = m.parent;
                    forward.key = m.key;
                    forward.data = m.payload;
                }
                rebuilt = m;
                rebuilt.orig = forward.id;
                return true;
            }
            case detail::op_kind::map_remove: {
                detail::node* parent = find_node(m.parent);
                if (parent == nullptr || !is_visible(parent)) return false;
                const auto* entry = parent->entries.find(m.key);
                if (entry == nullptr || entry->removed ||
                    entry->last_op != rm.inverse)
                    return false;
                forward = new_op(detail::op_kind::map_remove);
                forward.parent = m.parent;
                forward.key = m.key;
                rebuilt = m;
                rebuilt.orig = forward.id;
                return true;
            }
            case detail::op_kind::list_insert: {
                detail::node* parent = find_node(m.parent);
                if (parent == nullptr || !is_visible(parent)) return false;
                auto* found = parent->elements.find(m.target);
                if (found == nullptr) return false;
                detail::node::list_element* el = *found;
                if (!el->tombstoned) return false;
                if (m.node != detail::k_root_id) {
                    forward = new_op(detail::op_kind::list_restore);
                    forward.parent = m.parent;
                    forward.target = m.target;
                    if (el->child != nullptr) {
                        forward.data.tag =
                            tag_for_node_kind(el->child->type);
                    } else {
                        // As in build_inverse: a husk whose kind
                        // is no longer known builds no restore.
                        if (el->husk) {
                            detail::node::kind husk_kind;
                            if (!node_kind_for_tag(el->scalar.tag,
                                                   husk_kind))
                                return false;
                        }
                        forward.data = el->scalar;
                    }
                    rebuilt = m;
                    rebuilt.orig = forward.id;
                    // The element keeps its original id.
                } else {
                    forward = new_op(detail::op_kind::list_insert);
                    forward.parent = m.parent;
                    forward.after = m.after;
                    forward.data = m.payload;
                    rebuilt = m;
                    rebuilt.orig = forward.id;
                    rebuilt.target = forward.id;  // the new element's id
                }
                return true;
            }
            case detail::op_kind::list_remove: {
                detail::node* parent = find_node(m.parent);
                if (parent == nullptr || !is_visible(parent)) return false;
                auto* found = parent->elements.find(m.target);
                if (found == nullptr) return false;
                detail::node::list_element* el = *found;
                if (el->tombstoned) return false;
                forward = new_op(detail::op_kind::list_remove);
                forward.parent = m.parent;
                forward.target = m.target;
                rebuilt = m;
                rebuilt.orig = forward.id;
                return true;
            }
            case detail::op_kind::list_move: {
                detail::node* parent = find_node(m.parent);
                if (parent == nullptr || !is_visible(parent)) return false;
                auto* found = parent->elements.find(m.target);
                if (found == nullptr) return false;
                detail::node::list_element* el = *found;
                // The undo's move must still hold the claim;
                // its anchor is the pre-move anchor, which is
                // what the rebuilt member keeps as its own
                // pre-image.
                if (el->claim_stamp != rm.inverse) return false;
                forward = new_op(detail::op_kind::list_move);
                forward.parent = m.parent;
                forward.target = m.target;
                forward.after = m.after;
                rebuilt = m;
                rebuilt.orig = forward.id;
                return true;
            }
            case detail::op_kind::counter_inc: {
                detail::node* counter = find_node(m.target);
                if (counter == nullptr || !is_visible(counter)) return false;
                if (counter->type != detail::node::kind::counter)
                    return false;
                const auto* slot = counter->slots.find(actor_id);
                const std::int64_t mine = slot == nullptr ? 0 : slot->second;
                if (mine != rm.undo_total) return false;
                if (counter->counter_value() != rm.undo_value) return false;
                forward = new_op(detail::op_kind::counter_inc);
                forward.target = m.target;
                forward.delta = clamped_diff(m.post_total, rm.undo_total);
                forward.total = m.post_total;
                rebuilt = m;
                rebuilt.orig = forward.id;
                rebuilt.pre_total = rm.undo_total;
                rebuilt.post_total = m.post_total;
                // post_value is filled in by the caller after apply.
                return true;
            }
            case detail::op_kind::text_insert: {
                detail::node* parent = find_node(m.parent);
                if (parent == nullptr || !is_visible(parent)) return false;
                // The undo deleted this op's characters; they must
                // still be tombstoned. The inverse op (a
                // text_delete) is in the log: its targets are the
                // characters.
                const detail::op* inv = log_.find(rm.inverse);
                if (inv == nullptr || inv->targets == nullptr)
                    return false;
                for (const detail::op_id& id : *inv->targets) {
                    auto* found = parent->elements.find(id);
                    if (found == nullptr || !(*found)->tombstoned)
                        return false;
                }
                // The run comes from the original op, in the log.
                const detail::op* orig = log_.find(m.orig);
                if (orig == nullptr ||
                    orig->data.tag != detail::payload_tag::string)
                    return false;
                const std::string& run =
                    std::get<std::string>(orig->data.scalar);
                const std::size_t n = detail::utf8_count(run);
                if (n == 0) return false;
                if (clock > (std::numeric_limits<std::uint64_t>::max)() - n)
                    return false;
                detail::op fwd;
                fwd.kind = detail::op_kind::text_insert;
                fwd.id = {clock + n, actor_id};
                fwd.parent = m.parent;
                fwd.after = m.after;
                fwd.data.tag = detail::payload_tag::string;
                fwd.data.scalar = run;
                clock = fwd.id.lamport;
                forward = std::move(fwd);
                rebuilt = m;
                rebuilt.orig = forward.id;
                rebuilt.text_base = forward.id.lamport - n;
                rebuilt.text_n = n;
                return true;
            }
            case detail::op_kind::text_delete:
                // Handled by build_redo: the targets may have been
                // re-created by an insert redo, so they resolve
                // through the redo map (see build_redo_text_delete).
                return false;
            default:
                return false;  // a restore op is never redoable
        }
    }

    // Rebuild a text insert's forward ops from the characters the
    // undo recorded as live, grouped into runs. Appends one
    // (forward, rebuilt) pair per run. Returns false when the
    // member must be skipped.
    bool build_redo_text_insert(const redo_member& rm,
                                std::vector<detail::op>& forwards,
                                std::vector<undo_member>& rebuilt) {
        const undo_member& m = rm.undo;
        detail::node* parent = find_node(m.parent);
        if (parent == nullptr || !is_visible(parent)) return false;
        // Guard: every recorded character must still be
        // tombstoned. Nothing resurrects a character id, so this
        // is defence against a corrupt redo member, not a live
        // check.
        for (const text_char_record& rec : rm.text_deleted) {
            auto* found = parent->elements.find(rec.orig);
            if (found == nullptr || !(*found)->tombstoned) return false;
        }
        // Group consecutive recorded characters into runs: a
        // character continues the run when its recorded
        // predecessor is the previous recorded character (it
        // followed it with nothing visible between them); any
        // other predecessor starts a new run anchored there. A
        // run's first character's predecessor is never a recorded
        // character, by the grouping rule, so the anchor is the
        // same visible neighbour the undo saw (a peer may have
        // tombstoned it since; a text_insert anchors after a
        // tombstoned character fine).
        std::vector<detail::op> fresh;
        std::vector<undo_member> members;
        std::size_t i = 0;
        while (i < rm.text_deleted.size()) {
            std::size_t j = i + 1;
            while (j < rm.text_deleted.size() &&
                   rm.text_deleted[j].pred == rm.text_deleted[j - 1].orig)
                ++j;
            const std::size_t n = j - i;
            if (clock > (std::numeric_limits<std::uint64_t>::max)() - n)
                return false;
            std::string run;
            for (std::size_t k = i; k < j; ++k)
                run += rm.text_deleted[k].ch;
            detail::op fwd;
            fwd.kind = detail::op_kind::text_insert;
            fwd.id = {clock + n, actor_id};
            fwd.parent = m.parent;
            fwd.after = rm.text_deleted[i].pred;
            fwd.data.tag = detail::payload_tag::string;
            fwd.data.scalar = run;
            clock = fwd.id.lamport;
            undo_member member = m;
            member.orig = fwd.id;
            member.after = fwd.after;
            member.text_base = fwd.id.lamport - n;
            member.text_n = n;
            member.text_extra.clear();
            member.text_remap.clear();
            for (std::size_t k = i; k < j; ++k) {
                detail::op_id cid{fwd.id.lamport - n + 1 + (k - i),
                                  fwd.id.actor};
                member.text_remap.emplace_back(rm.text_deleted[k].orig, cid);
            }
            fresh.push_back(std::move(fwd));
            members.push_back(std::move(member));
            i = j;
        }
        for (std::size_t k = 0; k < fresh.size(); ++k) {
            forwards.push_back(std::move(fresh[k]));
            rebuilt.push_back(std::move(members[k]));
        }
        return true;
    }

    // Rebuild a text delete's forward op: delete the characters
    // the undo re-inserted, as they are now. A copy still live is
    // deleted as-is; a copy the insert's undo deleted was
    // re-created by the insert's redo, so it is deleted through
    // the redo map (an earlier member of this step, or an earlier
    // redo call). A character nobody re-created is already gone.
    // Appends one pair; returns false when nothing is left to
    // delete.
    bool build_redo_text_delete(const redo_member& rm,
                                std::vector<detail::op>& forwards,
                                std::vector<undo_member>& rebuilt) {
        const undo_member& m = rm.undo;
        detail::node* parent = find_node(m.parent);
        if (parent == nullptr || !is_visible(parent)) return false;
        // The undo re-inserted the run as new characters; the
        // inverse op (a text_insert) is in the log.
        const detail::op* inv = log_.find(rm.inverse);
        if (inv == nullptr ||
            inv->data.tag != detail::payload_tag::string)
            return false;
        const std::string& run =
            std::get<std::string>(inv->data.scalar);
        const std::size_t n = detail::utf8_count(run);
        if (n == 0) return false;
        const std::uint64_t base = inv->id.lamport - n;
        std::vector<detail::op_id> targets;
        targets.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            detail::op_id cid{base + 1 + i, inv->id.actor};
            auto* found = parent->elements.find(cid);
            if (found != nullptr && !(*found)->tombstoned) {
                targets.push_back(cid);
                continue;
            }
            detail::op_id current;
            const int where = remap_text_char(cid, current, rebuilt);
            if (where == 0) continue;
            if (where == 1) {
                // Re-created by an earlier member of this step:
                // its forward applies before this delete, so the
                // character will be live then (it cannot be
                // checked yet — it does not exist until then).
                targets.push_back(current);
                continue;
            }
            found = parent->elements.find(current);
            if (found != nullptr && !(*found)->tombstoned)
                targets.push_back(current);
        }
        if (targets.empty()) return false;
        detail::op forward = new_op(detail::op_kind::text_delete);
        forward.parent = m.parent;
        forward.targets =
            std::make_unique<std::vector<detail::op_id>>(targets);
        undo_member member = m;
        member.orig = forward.id;
        member.text_targets = targets;
        forwards.push_back(std::move(forward));
        rebuilt.push_back(std::move(member));
        return true;
    }

    // Guard + build the forward ops that re-apply one redo member.
    // Returns false when the member must be skipped. On success
    // appends one (forward, rebuilt) pair per op — exactly one,
    // except a text insert, which appends one per run the undo
    // recorded (see build_redo_text_insert). Nothing here mutates
    // the visible state.
    bool build_redo(const redo_member& rm,
                    std::vector<detail::op>& forwards,
                    std::vector<undo_member>& rebuilt) {
        const undo_member& m = rm.undo;
        if (m.kind == detail::op_kind::text_insert &&
            !rm.text_deleted.empty())
            return build_redo_text_insert(rm, forwards, rebuilt);
        if (m.kind == detail::op_kind::text_delete)
            return build_redo_text_delete(rm, forwards, rebuilt);
        detail::op forward;
        undo_member member;
        if (!build_redo_one(rm, forward, member)) return false;
        forwards.push_back(std::move(forward));
        rebuilt.push_back(std::move(member));
        return true;
    }

    // Undo the top step: invert its members in reverse order, in
    // two passes. Pass one builds every inverse (no mutation): a
    // guard that fails or a build that throws leaves the step on
    // the stack. Pass two applies the inverses as ordinary ops
    // (peers see them as normal edits) and moves the inverted
    // members to the redo stack, in original order. A step none of
    // whose members inverted is dropped with nothing_to_undo.
    std::error_code undo() {
        if (undo_stack_.empty())
            return make_error_code(errc::nothing_to_undo);
        undo_step step = std::move(undo_stack_.back());
        undo_stack_.pop_back();
        std::vector<detail::op> inverses;
        std::vector<redo_member> redos;  // in reverse (apply) order
        inverses.reserve(step.size());
        redos.reserve(step.size());
        for (auto it = step.rbegin(); it != step.rend(); ++it) {
            detail::op inverse;
            redo_member rm;
            if (!build_inverse(*it, inverse, rm)) {
                // A text insert whose characters are all dead is
                // normally nothing to undo — unless a later member
                // of this step (already inverted, above) deleted
                // part of its run: undoing that delete re-inserts
                // the run as copies, and this insert's inverse
                // must exist to delete them (its targets are
                // extended with the copies when the delete's
                // inverse applies). Without it the copies survive
                // the undo.
                if (it->kind != detail::op_kind::text_insert) continue;
                bool copies_coming = false;
                for (const redo_member& earlier : redos) {
                    if (earlier.undo.kind != detail::op_kind::text_delete)
                        continue;
                    for (const detail::op_id& t :
                         earlier.undo.text_targets) {
                        if (owns_text_char(*it, t)) {
                            copies_coming = true;
                            break;
                        }
                    }
                    if (copies_coming) break;
                }
                if (!copies_coming) continue;
                inverse = new_op(detail::op_kind::text_delete);
                inverse.parent = it->parent;
                auto targets =
                    std::make_unique<std::vector<detail::op_id>>();
                targets->reserve(it->text_n + it->text_extra.size());
                for (std::size_t i = 0; i < it->text_n; ++i)
                    targets->push_back(
                        {it->text_base + 1 + i, it->orig.actor});
                for (const detail::op_id& id : it->text_extra)
                    targets->push_back(id);
                inverse.targets = std::move(targets);
                rm.undo = *it;
                rm.inverse = inverse.id;
            }
            inverses.push_back(std::move(inverse));
            redos.push_back(std::move(rm));
        }
        if (inverses.empty())
            return make_error_code(errc::nothing_to_undo);
        std::vector<detail::op_id> created;
        created.reserve(inverses.size());
        for (std::size_t k = 0; k < inverses.size(); ++k) {
            detail::op& inv = inverses[k];
            // Pass one built every inverse against the same chain
            // head; re-point each at the head the previous
            // inverse's record just made, so the inverses chain
            // onto each other in apply order.
            inv.prev_lamport = own_last_;
            inv.prev_hash = own_last_hash_;
            if (inv.kind == detail::op_kind::text_delete &&
                redos[k].undo.kind == detail::op_kind::text_insert) {
                // Record what the delete is about to remove, before
                // it applies: the redo re-inserts exactly this.
                capture_text_deleted(redos[k], inv);
            }
            if (const std::error_code ec = apply_op(inv, false); ec) {
                // A guard that passed and an apply that fails is an
                // internal bug. Push the partial redo step (the
                // members that did invert, in original order) and
                // report the error.
                redo_step partial;
                for (std::size_t j = k; j-- > 0;)
                    partial.push_back(std::move(redos[j]));
                if (!partial.empty())
                    redo_stack_.push_back(std::move(partial));
                return ec;
            }
            if (redos[k].undo.kind == detail::op_kind::counter_inc) {
                detail::node* counter =
                    find_node(redos[k].undo.target);
                if (counter != nullptr)
                    redos[k].undo_value = counter->counter_value();
            }
            created.push_back(inv.id);
            if (inv.kind == detail::op_kind::text_insert &&
                redos[k].undo.kind == detail::op_kind::text_delete) {
                // Undoing the delete re-inserted its run as new
                // characters: the insert that created the run must
                // delete these copies when it is undone.
                note_text_copies(redos[k].undo, inv.id, inverses, redos, k);
            }
            record(std::move(inv));
        }
        if (created.size() >= 2) {
            if (const std::error_code ec = tag_group(created); ec)
                return ec;
        }
        redo_step out;
        out.reserve(redos.size());
        for (auto it = redos.rbegin(); it != redos.rend(); ++it)
            out.push_back(std::move(*it));
        redo_stack_.push_back(std::move(out));
        return std::error_code{};
    }

    // Redo the top step: re-apply its members in original order.
    // The mirror of undo(): pass one builds every forward op, pass
    // two applies them and pushes the rebuilt members onto the undo
    // stack, in original order. A step none of whose members
    // re-applied is dropped with nothing_to_redo.
    std::error_code redo() {
        if (redo_stack_.empty())
            return make_error_code(errc::nothing_to_redo);
        redo_step step = std::move(redo_stack_.back());
        redo_stack_.pop_back();
        std::vector<detail::op> forwards;
        std::vector<undo_member> rebuilt;  // in original (apply) order
        forwards.reserve(step.size());
        rebuilt.reserve(step.size());
        for (const redo_member& rm : step) {
            if (!build_redo(rm, forwards, rebuilt)) continue;
        }
        if (forwards.empty())
            return make_error_code(errc::nothing_to_redo);
        std::vector<detail::op_id> created;
        created.reserve(forwards.size());
        for (std::size_t k = 0; k < forwards.size(); ++k) {
            detail::op& fwd = forwards[k];
            // As in undo(): pass one built every forward op
            // against the same chain head; re-point each at the
            // head the previous forward's record just made.
            fwd.prev_lamport = own_last_;
            fwd.prev_hash = own_last_hash_;
            if (const std::error_code ec = apply_op(fwd, false); ec) {
                // A guard that passed and an apply that fails is an
                // internal bug. Push the partial undo step (the
                // members that did re-apply, in original order) and
                // report the error.
                undo_step partial;
                for (std::size_t j = 0; j < k; ++j)
                    partial.push_back(std::move(rebuilt[j]));
                if (!partial.empty())
                    undo_stack_.push_back(std::move(partial));
                return ec;
            }
            if (rebuilt[k].kind == detail::op_kind::counter_inc) {
                detail::node* counter = find_node(rebuilt[k].target);
                if (counter != nullptr)
                    rebuilt[k].post_value = counter->counter_value();
            }
            created.push_back(fwd.id);
            record(std::move(fwd));
        }
        if (created.size() >= 2) {
            if (const std::error_code ec = tag_group(created); ec)
                return ec;
        }
        undo_stack_.push_back(std::move(rebuilt));
        return std::error_code{};
    }
};

detail::doc_core::doc_core()
    : impl_(new impl(detail::default_alloc_hooks())) {
    impl_->actor_id = random_actor_id();
}

detail::doc_core::doc_core(std::uint64_t actor_id)
    : impl_(new impl(detail::default_alloc_hooks())) {
    // Actor id 0 is reserved (it is the root node's id component).
    impl_->actor_id = actor_id == 0 ? 1 : actor_id;
}

detail::doc_core::doc_core(detail::alloc_hooks hooks)
    : impl_(new impl(hooks)) {
    impl_->actor_id = random_actor_id();
}

detail::doc_core::doc_core(std::uint64_t actor_id,
                           detail::alloc_hooks hooks)
    : impl_(new impl(hooks)) {
    impl_->actor_id = actor_id == 0 ? 1 : actor_id;
}

detail::doc_core::doc_core(doc_core&&) noexcept = default;
detail::doc_core& detail::doc_core::operator=(doc_core&&) noexcept =
    default;
detail::doc_core::~doc_core() = default;

void detail::doc_core::set_hooks(detail::alloc_hooks hooks) noexcept {
    if (impl_) impl_->set_hooks(hooks);
}

detail::alloc_hooks detail::doc_core::hooks() const noexcept {
    return impl_ ? impl_->hooks_ : detail::default_alloc_hooks();
}

std::uint64_t detail::doc_core::actor_id() const noexcept {
    return impl_ ? impl_->actor_id : 0;
}
std::uint64_t detail::doc_core::clock() const noexcept { return impl_ ? impl_->clock : 0; }
std::size_t detail::doc_core::op_count() const noexcept { return impl_ ? impl_->log_.size() : 0; }
std::size_t detail::doc_core::pending_count() const noexcept {
    return impl_ ? impl_->pending_.size() : 0;
}

std::error_code detail::doc_core::put(const path& parent, const std::string& key,
                         const value& scalar) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        if (!scalar.is_scalar()) return make_error_code(errc::invalid_argument);
        const std::size_t before = impl_->log_.size();
        const std::error_code ec = impl_->put_impl(parent, key, payload_from_value(scalar));
        if (!ec) impl_->note_local_mutation(before);
        return ec;
    });
}

#ifndef CRDTCXX_NO_COUNTER
std::error_code detail::doc_core::put_counter(const path& parent, const std::string& key) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::counter;
        const std::size_t before = impl_->log_.size();
        const std::error_code ec = impl_->put_impl(parent, key, data);
        if (!ec) impl_->note_local_mutation(before);
        return ec;
    });
}
#endif

std::error_code detail::doc_core::make_map(const path& parent, const std::string& key) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::map;
        const std::size_t before = impl_->log_.size();
        const std::error_code ec = impl_->put_impl(parent, key, data);
        if (!ec) impl_->note_local_mutation(before);
        return ec;
    });
}

std::error_code detail::doc_core::make_list(const path& parent, const std::string& key) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::list;
        const std::size_t before = impl_->log_.size();
        const std::error_code ec = impl_->put_impl(parent, key, data);
        if (!ec) impl_->note_local_mutation(before);
        return ec;
    });
}

std::error_code detail::doc_core::insert(const path& parent, std::size_t index,
                            const value& scalar) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        if (!scalar.is_scalar()) return make_error_code(errc::invalid_argument);
        const std::size_t before = impl_->log_.size();
        const std::error_code ec = impl_->insert_impl(parent, index, payload_from_value(scalar));
        if (!ec) impl_->note_local_mutation(before);
        return ec;
    });
}

std::error_code detail::doc_core::move(const path& list, std::size_t from,
                          std::size_t to) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        const std::size_t before = impl_->log_.size();
        const std::error_code ec = impl_->move_impl(list, from, to);
        if (!ec) impl_->note_local_mutation(before);
        return ec;
    });
}

#ifndef CRDTCXX_NO_COUNTER
std::error_code detail::doc_core::insert_counter(const path& parent, std::size_t index) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::counter;
        const std::size_t before = impl_->log_.size();
        const std::error_code ec = impl_->insert_impl(parent, index, data);
        if (!ec) impl_->note_local_mutation(before);
        return ec;
    });
}
#endif

std::error_code detail::doc_core::make_map_at(const path& parent, std::size_t index) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::map;
        const std::size_t before = impl_->log_.size();
        const std::error_code ec = impl_->insert_impl(parent, index, data);
        if (!ec) impl_->note_local_mutation(before);
        return ec;
    });
}

std::error_code detail::doc_core::make_list_at(const path& parent, std::size_t index) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::list;
        const std::size_t before = impl_->log_.size();
        const std::error_code ec = impl_->insert_impl(parent, index, data);
        if (!ec) impl_->note_local_mutation(before);
        return ec;
    });
}

#ifndef CRDTCXX_NO_TEXT
std::error_code detail::doc_core::make_text(const path& parent, const std::string& key) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::text;
        const std::size_t before = impl_->log_.size();
        const std::error_code ec = impl_->put_impl(parent, key, data);
        if (!ec) impl_->note_local_mutation(before);
        return ec;
    });
}
#endif

#ifndef CRDTCXX_NO_TEXT
std::error_code detail::doc_core::make_text_at(const path& parent, std::size_t index) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::text;
        const std::size_t before = impl_->log_.size();
        const std::error_code ec = impl_->insert_impl(parent, index, data);
        if (!ec) impl_->note_local_mutation(before);
        return ec;
    });
}
#endif

#ifndef CRDTCXX_NO_TEXT
std::error_code detail::doc_core::insert_text(const path& target, std::size_t index,
                                 std::string_view text) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        const std::size_t before = impl_->log_.size();
        const std::error_code ec = impl_->insert_text_impl(target, index, text);
        if (!ec) impl_->note_local_mutation(before);
        return ec;
    });
}
#endif

#ifndef CRDTCXX_NO_TEXT
std::error_code detail::doc_core::delete_text(const path& target, std::size_t index,
                                 std::size_t length) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        const std::size_t before = impl_->log_.size();
        const std::error_code ec = impl_->delete_text_impl(target, index, length);
        if (!ec) impl_->note_local_mutation(before);
        return ec;
    });
}
#endif

std::error_code detail::doc_core::remove(const path& target) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        const std::size_t before = impl_->log_.size();
        const std::error_code ec = impl_->remove_impl(target);
        if (!ec) impl_->note_local_mutation(before);
        return ec;
    });
}

#ifndef CRDTCXX_NO_COUNTER
std::error_code detail::doc_core::increment(const path& target, std::int64_t delta) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        const std::size_t before = impl_->log_.size();
        const std::error_code ec = impl_->increment_impl(target, delta);
        if (!ec) impl_->note_local_mutation(before);
        return ec;
    });
}
#endif

std::error_code detail::doc_core::undo() {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        if (impl_->tx_open_)
            return make_error_code(errc::transaction_open);
        return impl_->undo();
    });
}

std::error_code detail::doc_core::redo() {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        if (impl_->tx_open_)
            return make_error_code(errc::transaction_open);
        return impl_->redo();
    });
}

bool detail::doc_core::can_undo() const noexcept {
    return impl_ != nullptr && !impl_->undo_stack_.empty();
}

bool detail::doc_core::can_redo() const noexcept {
    return impl_ != nullptr && !impl_->redo_stack_.empty();
}

std::error_code detail::doc_core::get(const path& target, value& out) const {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        if (target.empty()) {
            out = impl_->snapshot(impl_->root());
            return std::error_code{};
        }
        impl::target t;
        if (const std::error_code ec = impl_->resolve_target(target, t); ec) return ec;
        if (t.is_key) {
            out = t.entry->child ? impl_->snapshot(t.entry->child)
                                 : value_from_payload(t.entry->scalar);
        } else {
            out = t.element->child ? impl_->snapshot(t.element->child)
                                   : value_from_payload(t.element->scalar);
        }
        return std::error_code{};
    });
}

std::error_code detail::doc_core::dump(std::string& out) const {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        out = canonical(impl_->snapshot(impl_->root()));
        return std::error_code{};
    });
}

std::error_code detail::doc_core::state_vector(crdt::state_vector& out) const {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        impl_->current_vector(out);
        return std::error_code{};
    });
}

std::error_code detail::doc_core::save(std::vector<std::uint8_t>& out) const {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        // Encode straight from the log: no intermediate op vector.
        return impl_->save_to(out);
    });
}

std::error_code detail::doc_core::save_incremental(const crdt::state_vector& since,
                                      std::vector<std::uint8_t>& out) const {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        // Walk each actor's chain from this doc's head down to
        // the peer's head, collecting the ops above it. The peer
        // can be caught up from the log only when its head is on
        // this doc's chain: the walk reaches an op with the
        // peer's lamport whose hash agrees (a hash of 0 on either
        // side names only the lamport and is accepted on it).
        // Otherwise the peer is behind the pruned frontier or
        // the streams forked — it needs a snapshot instead, and
        // nothing is written here. A peer ahead of this doc (its
        // head above mine) collects nothing: the peer drives its
        // own catch-up of this doc, and its walk is the one that
        // detects a fork in that direction.
        std::vector<const detail::op*> send;
        for (const auto& [actor, head] : impl_->heads_) {
            const auto sit = since.find(actor);
            const detail::chain_head peer =
                sit == since.end() ? detail::chain_head{} : sit->second;
            if (peer.lamport >= head.lamport) {
                if (peer.lamport == head.lamport && peer.hash != 0 &&
                    head.hash != 0 && peer.hash != head.hash) {
                    out.clear();
                    return make_error_code(errc::needs_snapshot);
                }
                continue;
            }
            // Collect descending, then append ascending below.
            std::vector<const detail::op*> chain;
            detail::op_id cur{head.lamport, actor};
            bool reached = false;
            bool legacy = false;
            while (true) {
                const detail::op* oit = impl_->log_.find(cur);
                if (oit == nullptr) {
                    // The walk stepped onto the pruned frontier:
                    // reached only when the peer sits exactly on
                    // it (hash agreeing when both are known).
                    const auto fit = impl_->pruned_frontier_.find(actor);
                    reached = fit != impl_->pruned_frontier_.end() &&
                              cur.lamport == fit->second.lamport &&
                              peer.lamport == cur.lamport &&
                              (peer.hash == 0 || fit->second.hash == 0 ||
                               peer.hash == fit->second.hash);
                    break;
                }
                const detail::op& o = *oit;
                if (o.id.lamport == peer.lamport) {
                    reached = peer.hash == 0 || o.hash == peer.hash;
                    break;
                }
                chain.push_back(&o);
                if (o.prev_lamport == 0) {
                    // No predecessor named. That is the chain
                    // start only when no earlier op of this actor
                    // is in the log; a legacy op (version 1, or
                    // re-saved from one) names no predecessor
                    // mid-chain, and the walk cannot traverse it.
                    bool earlier = false;
                    impl_->log_.for_actor(actor, [&](const detail::op& other) {
                        if (other.id.lamport < o.id.lamport) earlier = true;
                    });
                    legacy = earlier;
                    reached = peer.lamport == 0;
                    break;
                }
                if (o.prev_lamport < peer.lamport) {
                    // Stepped past the peer's lamport without
                    // meeting it: the lamport falls in a gap
                    // between chain positions. A lamport-only
                    // claim (hash 0) is satisfied by the ops
                    // above it; a hashed claim names an op this
                    // chain does not hold — a fork.
                    reached = peer.hash == 0;
                    break;
                }
                cur = {o.prev_lamport, actor};
            }
            if (legacy) {
                // The chain links run out at a legacy op: fall
                // back to collecting by lamport (the pre-chain
                // rule), which is sound for the honest legacy
                // streams this path exists for. A peer behind
                // the pruned frontier still needs a snapshot.
                const auto fit = impl_->pruned_frontier_.find(actor);
                const std::uint64_t frontier =
                    fit == impl_->pruned_frontier_.end()
                        ? 0
                        : fit->second.lamport;
                if (peer.lamport < frontier) {
                    out.clear();
                    return make_error_code(errc::needs_snapshot);
                }
                chain.clear();
                impl_->log_.for_actor(actor, [&](const detail::op& o) {
                    if (o.id.lamport > peer.lamport) chain.push_back(&o);
                });
                send.reserve(send.size() + chain.size());
                for (const detail::op* o : chain) send.push_back(o);
                continue;
            }
            if (!reached) {
                out.clear();
                return make_error_code(errc::needs_snapshot);
            }
            send.reserve(send.size() + chain.size());
            for (auto it = chain.rbegin(); it != chain.rend(); ++it)
                send.push_back(*it);
        }
        std::sort(send.begin(), send.end(),
                  [](const detail::op* a, const detail::op* b) {
                      return a->id < b->id;
                  });
        detail::stream_encoder enc;
        enc.begin(static_cast<std::uint32_t>(send.size()));
        for (const detail::op* o : send) enc.push(*o);
        out = enc.finish();
        return std::error_code{};
    });
}

std::error_code detail::doc_core::load(const std::uint8_t* data, std::size_t size) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        if (data == nullptr && size != 0)
            return make_error_code(errc::invalid_argument);
        std::vector<detail::op> ops;
        if (const std::error_code ec = detail::decode_ops(data, size, ops); ec)
            return ec;
        return impl_->ingest_ops(ops);
    });
}

std::error_code detail::doc_core::load(const std::vector<std::uint8_t>& bytes) {
    return load(bytes.data(), bytes.size());
}

std::error_code detail::doc_core::snapshot(std::vector<std::uint8_t>& out) const {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        return impl_->snapshot_to(out);
    });
}

std::error_code detail::doc_core::load_snapshot(const std::uint8_t* data,
                                   std::size_t size) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        if (impl_->tx_open_)
            return make_error_code(errc::transaction_open);
        if (data == nullptr && size != 0)
            return make_error_code(errc::invalid_argument);
        detail::snapshot_data snap;
        if (const std::error_code ec =
                detail::decode_snapshot(data, size, snap);
            ec)
            return ec;
        // A snapshot behind this doc's absorbed frontier would
        // lose ops: absorbed ops (at or below the pruned
        // frontier, from compact or an earlier snapshot) live
        // only in the materialized state, not in the log the
        // replay below draws from, and a snapshot whose
        // frontier does not cover them does not reflect them
        // either. Reject it rather than fork the chains the
        // state vector claims. The same goes for a snapshot
        // whose frontier head disagrees in hash with the
        // absorbed head at the same lamport: the two frontiers
        // absorbed different ops. A fresh doc has no absorbed
        // frontier and accepts any snapshot.
        for (const auto& [actor, absorbed] : impl_->pruned_frontier_) {
            const auto fit = snap.frontier.find(actor);
            const detail::chain_head covered =
                fit == snap.frontier.end() ? detail::chain_head{}
                                           : fit->second;
            if (covered.lamport < absorbed.lamport)
                return make_error_code(errc::invalid_argument);
            if (covered.lamport == absorbed.lamport &&
                covered.hash != 0 && absorbed.hash != 0 &&
                covered.hash != absorbed.hash)
                return make_error_code(errc::invalid_argument);
        }
        // Rebuild into a fresh doc and swap it in: a failure
        // anywhere in the rebuild leaves this doc untouched.
        // Swapping the impl would dangle a live transaction's
        // owner pointer, so a transaction being open is refused
        // above instead.
        auto fresh = std::make_unique<detail::doc_core>(
            impl_->actor_id, impl_->hooks_);
        fresh->impl_->reset_from_snapshot(snap, impl_->clock);
        fresh->impl_->generation_ = impl_->generation_ + 1;
        // Replay the ops the snapshot does not cover: log ops
        // above its frontier and everything still pending. The
        // snapshot's state reflects only its frontier's chain
        // prefixes, so dropping newer local ops would fork
        // their actors' chains — the next op issued here would
        // chain from the frontier while peers hold the dropped
        // ops, and this doc's state vector would claim coverage
        // its state does not have. Ops at or below the frontier
        // are already reflected in the snapshot state and are
        // dropped with the old log. Replayed in op-id order, a
        // retained op's dependencies are in the snapshot state
        // or earlier in the replay, so the replay applies
        // cleanly; anything still missing a dependency buffers
        // as pending, as load() would buffer it.
        std::vector<detail::op> retained;
        retained.reserve(impl_->log_.size() + impl_->pending_.size());
        impl_->log_.extract_if(
            [&](const detail::op& o) {
                const auto fit = snap.frontier.find(o.id.actor);
                const std::uint64_t covered =
                    fit == snap.frontier.end() ? 0 : fit->second.lamport;
                return o.id.lamport > covered;
            },
            retained);
        for (detail::op& o : impl_->pending_)
            retained.push_back(std::move(o));
        std::sort(retained.begin(), retained.end(),
                  [](const detail::op& a, const detail::op& b) {
                      return a.id < b.id;
                  });
        fresh->impl_->ingest_ops(retained);
        impl_ = std::move(fresh->impl_);
        return std::error_code{};
    });
}

std::error_code detail::doc_core::load_snapshot(const std::vector<std::uint8_t>& bytes) {
    return load_snapshot(bytes.data(), bytes.size());
}

std::error_code detail::doc_core::compact(const crdt::state_vector& stable_frontier) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        return impl_->compact(stable_frontier);
    });
}

std::error_code detail::doc_core::take_patches(std::vector<patch>& out) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        // Convert into a local vector first: if an allocation fails
        // mid-conversion, out is untouched and the queue is intact
        // for a later drain.
        std::vector<patch> tmp;
        tmp.reserve(impl_->patch_size());
        for (std::size_t base = 0; base < impl_->patch_count_;
             base += impl::kPatchBlockSize) {
            const std::size_t block = base / impl::kPatchBlockSize;
            const std::size_t n =
                std::min(impl::kPatchBlockSize, impl_->patch_count_ - base);
            for (std::size_t i = 0; i < n; ++i) {
                const impl::patch_record& rec = impl_->patch_blocks_[block][i];
                // Dropped by compact(): the op (or an ancestor) was
                // pruned, so the record can never convert. Skip it.
                if (rec.op == detail::k_root_id) continue;
            // The op lives in the log (it was recorded after it
            // applied); it carries the kind, key and payload the
            // record deliberately does not copy on the hot path.
            // compact() drops a record when it prunes its op, so
            // a record that reaches here always finds its op.
            const detail::op* found = impl_->log_.find(rec.op);
            if (found == nullptr)
                return make_error_code(errc::internal_error);
            const detail::op& o = *found;
            patch p;
            // Rebuild the path from the op's parent chain. Segments
            // are collected bottom-up, then reversed: a map-held
            // ancestor contributes the key it currently holds the
            // node under, a list-held ancestor contributes the
            // apply-time index the record captured (indices shift,
            // so they cannot be recomputed here). The chain follows
            // the holder links, which is the path the change has
            // now — the mirror applies patches in order, so that
            // is the path it needs even if a later op has since
            // replaced an ancestor. The creating op's key goes
            // stale when a restore moves the node to another key,
            // and the creating op is gone entirely when it was
            // pruned by compact() or never in this doc's log (a
            // loaded snapshot), so the log cannot resolve the
            // chain. A chain visits distinct nodes (holder links
            // never cycle: restores reject ancestors, and
            // snapshots enforce the order), so the node count
            // bounds the walk.
            path prefix;
            std::size_t consumed = 0;
            std::size_t steps = 0;
            detail::op_id cur =
                o.kind == detail::op_kind::counter_inc ? o.target : o.parent;
            while (cur != detail::k_root_id) {
                if (++steps > impl_->nodes_.size())
                    return make_error_code(errc::internal_error);
                detail::op_id holder;
                bool is_map = false;
                std::string key;
                if (!impl_->chain_step(cur, holder, is_map, key))
                    return make_error_code(errc::internal_error);
                if (is_map) {
                    prefix.push_back(path_segment::key_of(std::move(key)));
                } else {
                    if (consumed >= rec.idx_count)
                        return make_error_code(errc::internal_error);
                    prefix.push_back(path_segment::index_of(
                        static_cast<std::size_t>(
                            impl_->patch_indices_[rec.idx_begin + consumed])));
                    ++consumed;
                }
                cur = holder;
            }
            if (consumed != rec.idx_count)
                return make_error_code(errc::internal_error);
            p.target.assign(prefix.rbegin(), prefix.rend());
            switch (o.kind) {
                case detail::op_kind::map_put:
                    p.kind = put_kind(o.data.tag);
                    p.target.push_back(path_segment::key_of(o.key));
                    p.new_value = value_from_payload(o.data);
                    break;
                case detail::op_kind::map_remove:
                    p.kind = patch_kind::remove;
                    p.target.push_back(path_segment::key_of(o.key));
                    break;
                case detail::op_kind::list_insert:
                    p.kind = insert_kind(o.data.tag);
                    p.target.push_back(path_segment::index_of(
                        static_cast<std::size_t>(rec.list_index)));
                    p.new_value = value_from_payload(o.data);
                    break;
                case detail::op_kind::list_remove:
                    p.kind = patch_kind::remove;
                    p.target.push_back(path_segment::index_of(
                        static_cast<std::size_t>(rec.list_index)));
                    break;
                case detail::op_kind::list_move:
                    // The target is the list itself (the prefix
                    // already names it); the record carries the
                    // element's visible indices before and after
                    // this step of the move.
                    p.kind = patch_kind::move;
                    p.from_index =
                        static_cast<std::size_t>(rec.list_index);
                    p.to_index = static_cast<std::size_t>(rec.extra);
                    break;
                case detail::op_kind::list_restore:
                    // The restored element's value comes from the
                    // op, not the table: the element may have been
                    // husk-dropped by compact() (its scalar freed)
                    // while the op survives.
                    p.kind = insert_kind(o.data.tag);
                    p.target.push_back(path_segment::index_of(
                        static_cast<std::size_t>(rec.list_index)));
                    p.new_value = value_from_payload(o.data);
                    break;
                case detail::op_kind::map_restore:
                    p.kind = put_kind(o.data.tag);
                    p.target.push_back(path_segment::key_of(o.key));
                    p.new_value = value_from_payload(o.data);
                    break;
                case detail::op_kind::counter_inc:
                    p.kind = patch_kind::counter_inc;
                    p.delta = static_cast<std::int64_t>(rec.extra);
                    break;
                case detail::op_kind::text_insert: {
                    // One record per run; new_value is only this
                    // run's slice of the op's run string (a
                    // concurrent insert may have split it).
                    p.kind = patch_kind::text_insert;
                    p.target.push_back(path_segment::index_of(
                        static_cast<std::size_t>(rec.list_index)));
                    const std::string& run =
                        std::get<std::string>(o.data.scalar);
                    const std::uint32_t text_begin =
                        static_cast<std::uint32_t>(rec.extra);
                    const std::uint32_t text_count =
                        static_cast<std::uint32_t>(rec.extra >> 32);
                    const std::size_t begin = detail::utf8_byte_offset(
                        run, text_begin);
                    const std::size_t end = detail::utf8_byte_offset(
                        run, text_begin + text_count);
                    p.new_value = value{run.substr(begin, end - begin)};
                    break;
                }
                case detail::op_kind::text_delete:
                    p.kind = patch_kind::text_delete;
                    p.target.push_back(path_segment::index_of(
                        static_cast<std::size_t>(rec.list_index)));
                    p.length = static_cast<std::size_t>(rec.extra);
                    break;
            }
            tmp.push_back(std::move(p));
            }
        }
        out = std::move(tmp);
        impl_->patch_clear();
        impl_->patch_indices_.clear();
        return std::error_code{};
    });
}

struct transaction::impl {
    detail::doc_core::impl* owner = nullptr;  // the doc's impl; must outlive this transaction
    std::unique_ptr<detail::doc_core> scratch;  // validation copy, built lazily on first stage
    std::vector<intent> intents;  // staged intents, in staging order
    std::error_code begin_error;  // set when begin failed (nested / no doc)
    std::error_code poison;  // first staging failure; poisons the transaction
    bool closed = false;  // commit() called, or discarded
    std::uint64_t base_op_count = 0;  // owner's op count when the scratch was built
    std::uint64_t base_generation = 0;  // owner's generation then:
                                        // compact()/load_snapshot()
                                        // bump it, and the op count
                                        // alone stops being a sound
                                        // "changed" watermark

    // Mark the transaction closed and release the doc's open flag.
    // Called on commit (success or failure) and on discard.
    void close() {
        if (closed) return;
        closed = true;
        if (owner != nullptr) owner->tx_open_ = false;
    }

    // Build the scratch from the owner's current state, if it does
    // not exist yet. Records the owner's op count and generation:
    // commit's fast path trusts the staging validation only while
    // both are unchanged. The copy comes from a snapshot when the
    // owner is compacted (the op log no longer rebuilds the state).
    std::error_code ensure_scratch() {
        if (scratch) return std::error_code{};
        if (owner == nullptr) return make_error_code(errc::internal_error);
        if (const std::error_code ec = owner->clone_for_validation(scratch); ec)
            return ec;
        base_op_count = owner->log_.size();
        base_generation = owner->generation_;
        return std::error_code{};
    }

    // Stage one intent: validate it against the scratch (creating
    // the scratch if needed) and record it when it creates an op.
    // `apply` applies the intent's method to a doc. A staging call
    // that creates no op (an empty insert/delete) records
    // nothing; a staging call that fails poisons the
    // transaction (see record_staging), and commit() then
    // applies nothing.
    template <typename F>
    std::error_code stage(intent&& in, F&& apply) {
        if (begin_error) return begin_error;
        if (closed) return make_error_code(errc::invalid_argument);
        if (poison) return poison;
        if (const std::error_code ec = ensure_scratch(); ec) return ec;
        const std::size_t before = scratch->op_count();
        if (const std::error_code ec = apply(*scratch); ec) return ec;
        if (scratch->op_count() > before) intents.push_back(std::move(in));
        return std::error_code{};
    }
};

transaction::transaction() = default;
transaction::transaction(transaction&&) noexcept = default;

transaction& transaction::operator=(transaction&& other) noexcept {
    if (this != &other) {
        // A live transaction is discarded by the move (its doc's
        // open flag is released); the moved-from transaction is dead.
        if (impl_) impl_->close();
        impl_ = std::move(other.impl_);
    }
    return *this;
}

transaction::~transaction() {
    if (impl_) impl_->close();  // discard: no commit, no effect
}

std::error_code transaction::record_staging(std::error_code ec) noexcept {
    if (ec && impl_ && !impl_->poison) impl_->poison = ec;
    return impl_ && impl_->poison ? impl_->poison : ec;
}

tx_chain transaction::put(const path& parent, const std::string& key,
                                const value& scalar) {
    return tx_chain(*this, record_staging(guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        if (!scalar.is_scalar()) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::put;
        in.target = parent;
        in.key = key;
        in.data = payload_from_value(scalar);
        return impl_->stage(std::move(in), [&](detail::doc_core& d) {
            return d.put(parent, key, scalar);
        });
    })));
}

#ifndef CRDTCXX_NO_COUNTER
tx_chain transaction::put_counter(const path& parent,
                                        const std::string& key) {
    return tx_chain(*this, record_staging(guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::put;
        in.target = parent;
        in.key = key;
        in.data.tag = detail::payload_tag::counter;
        return impl_->stage(std::move(in),
                            [&](detail::doc_core& d) { return d.put_counter(parent, key); });
    })));
}
#endif

tx_chain transaction::make_map(const path& parent,
                                      const std::string& key) {
    return tx_chain(*this, record_staging(guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::put;
        in.target = parent;
        in.key = key;
        in.data.tag = detail::payload_tag::map;
        return impl_->stage(std::move(in),
                            [&](detail::doc_core& d) { return d.make_map(parent, key); });
    })));
}

tx_chain transaction::make_list(const path& parent,
                                       const std::string& key) {
    return tx_chain(*this, record_staging(guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::put;
        in.target = parent;
        in.key = key;
        in.data.tag = detail::payload_tag::list;
        return impl_->stage(std::move(in),
                            [&](detail::doc_core& d) { return d.make_list(parent, key); });
    })));
}

#ifndef CRDTCXX_NO_TEXT
tx_chain transaction::make_text(const path& parent,
                                       const std::string& key) {
    return tx_chain(*this, record_staging(guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::put;
        in.target = parent;
        in.key = key;
        in.data.tag = detail::payload_tag::text;
        return impl_->stage(std::move(in),
                            [&](detail::doc_core& d) { return d.make_text(parent, key); });
    })));
}
#endif

tx_chain transaction::insert(const path& parent, std::size_t index,
                                    const value& scalar) {
    return tx_chain(*this, record_staging(guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        if (!scalar.is_scalar()) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::insert;
        in.target = parent;
        in.index = index;
        in.data = payload_from_value(scalar);
        return impl_->stage(std::move(in), [&](detail::doc_core& d) {
            return d.insert(parent, index, scalar);
        });
    })));
}

#ifndef CRDTCXX_NO_COUNTER
tx_chain transaction::insert_counter(const path& parent,
                                           std::size_t index) {
    return tx_chain(*this, record_staging(guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::insert;
        in.target = parent;
        in.index = index;
        in.data.tag = detail::payload_tag::counter;
        return impl_->stage(std::move(in), [&](detail::doc_core& d) {
            return d.insert_counter(parent, index);
        });
    })));
}
#endif

tx_chain transaction::make_map_at(const path& parent,
                                         std::size_t index) {
    return tx_chain(*this, record_staging(guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::insert;
        in.target = parent;
        in.index = index;
        in.data.tag = detail::payload_tag::map;
        return impl_->stage(std::move(in), [&](detail::doc_core& d) {
            return d.make_map_at(parent, index);
        });
    })));
}

tx_chain transaction::make_list_at(const path& parent,
                                          std::size_t index) {
    return tx_chain(*this, record_staging(guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::insert;
        in.target = parent;
        in.index = index;
        in.data.tag = detail::payload_tag::list;
        return impl_->stage(std::move(in), [&](detail::doc_core& d) {
            return d.make_list_at(parent, index);
        });
    })));
}

#ifndef CRDTCXX_NO_TEXT
tx_chain transaction::make_text_at(const path& parent,
                                          std::size_t index) {
    return tx_chain(*this, record_staging(guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::insert;
        in.target = parent;
        in.index = index;
        in.data.tag = detail::payload_tag::text;
        return impl_->stage(std::move(in), [&](detail::doc_core& d) {
            return d.make_text_at(parent, index);
        });
    })));
}
#endif

tx_chain transaction::move(const path& list, std::size_t from,
                                  std::size_t to) {
    return tx_chain(*this, record_staging(guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::move;
        in.target = list;
        in.index = from;
        in.to_index = to;
        return impl_->stage(std::move(in), [&](detail::doc_core& d) {
            return d.move(list, from, to);
        });
    })));
}

tx_chain transaction::remove(const path& target) {
    return tx_chain(*this, record_staging(guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::remove;
        in.target = target;
        return impl_->stage(std::move(in),
                            [&](detail::doc_core& d) { return d.remove(target); });
    })));
}

#ifndef CRDTCXX_NO_COUNTER
tx_chain transaction::increment(const path& target,
                                       std::int64_t delta) {
    return tx_chain(*this, record_staging(guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::increment;
        in.target = target;
        in.delta = delta;
        return impl_->stage(std::move(in), [&](detail::doc_core& d) {
            return d.increment(target, delta);
        });
    })));
}
#endif

#ifndef CRDTCXX_NO_TEXT
tx_chain transaction::insert_text(const path& target,
                                         std::size_t index,
                                         std::string_view text) {
    return tx_chain(*this, record_staging(guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::insert_text;
        in.target = target;
        in.index = index;
        in.text = std::string(text);
        return impl_->stage(std::move(in), [&](detail::doc_core& d) {
            return d.insert_text(target, index, text);
        });
    })));
}
#endif

#ifndef CRDTCXX_NO_TEXT
tx_chain transaction::delete_text(const path& target,
                                         std::size_t index,
                                         std::size_t length) {
    return tx_chain(*this, record_staging(guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::delete_text;
        in.target = target;
        in.index = index;
        in.length = length;
        return impl_->stage(std::move(in), [&](detail::doc_core& d) {
            return d.delete_text(target, index, length);
        });
    })));
}
#endif

std::error_code transaction::commit() {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        if (impl_->begin_error) return impl_->begin_error;
        if (impl_->closed) return make_error_code(errc::invalid_argument);
        impl_->close();  // closed whether commit succeeds or fails
        if (impl_->poison) return impl_->poison;
        if (impl_->intents.empty()) return std::error_code{};
        // The owner's log size before the commit: the commit closes
        // the staged intents as ONE undo step and clears the redo
        // stack (see impl::note_local_mutation). On failure the
        // partial members are dropped instead.
        const std::size_t before = impl_->owner->log_.size();
        std::error_code ec;
        // Fast path: no direct mutation since the scratch was built.
        // The log only grows, so the op count is a sound "changed"
        // watermark — a load that only buffers a pending op advances
        // the clock but changes no visible state, and the staging
        // validation is about the visible state, so it stays
        // current; the ops just get higher lamports. compact() and
        // load_snapshot() shrink or replace the log, so the count
        // alone is not sound there: the generation must match too.
        if (impl_->scratch != nullptr &&
            impl_->owner->log_.size() == impl_->base_op_count &&
            impl_->owner->generation_ == impl_->base_generation) {
            ec = impl_->owner->apply_intents(impl_->intents);
        } else {
            // Slow path: re-validate everything against the CURRENT doc
            // state, on a fresh scratch. Any failure leaves the real
            // doc untouched.
            std::unique_ptr<detail::doc_core> probe;
            if (const std::error_code pec =
                    impl_->owner->clone_for_validation(probe);
                pec)
                return pec;
            if (const std::error_code pec =
                    probe->impl_->apply_intents(impl_->intents);
                pec)
                return pec;
            // Validated: apply to the real doc. The probe and the real
            // doc share state and clock, so the same op ids result. A
            // failure here is a bad_alloc (or an internal bug), not a
            // validation failure — the doc may be partially modified,
            // the same residual as a single op's bad_alloc.
            ec = impl_->owner->apply_intents(impl_->intents);
        }
        if (!ec) {
            impl_->owner->note_local_mutation(before);
        } else {
            impl_->owner->pending_undo_.clear();
        }
        return ec;
    });
}

transaction detail::doc_core::begin_transaction() {
    transaction tx;
    try {
        if (!impl_) {
            tx.impl_ = std::make_unique<transaction::impl>();
            tx.impl_->begin_error = make_error_code(errc::internal_error);
            tx.impl_->closed = true;
            return tx;
        }
        if (impl_->tx_open_) {
            tx.impl_ = std::make_unique<transaction::impl>();
            tx.impl_->begin_error = make_error_code(errc::transaction_open);
            tx.impl_->closed = true;
            return tx;
        }
        tx.impl_ = std::make_unique<transaction::impl>();
        tx.impl_->owner = impl_.get();
        impl_->tx_open_ = true;
        return tx;
    } catch (const std::bad_alloc&) {
        // No transaction could be built; return a dead one (no
        // impl_): its methods return invalid_argument.
        return transaction{};
    }
}

}  // namespace crdt
