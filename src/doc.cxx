#include "crdtcxx/doc.hxx"

#include "crdtcxx/value.hxx"
#include "arena.hxx"
#include "internal.hxx"

#include <algorithm>
#include <charconv>
#include <functional>
#include <limits>
#include <map>
#include <new>
#include <random>
#include <type_traits>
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
// (see doc::impl::overlay_add).
bool node_kind_for_tag(detail::payload_tag tag, detail::node::kind& kind) {
    switch (tag) {
        case detail::payload_tag::map: kind = detail::node::kind::map; return true;
        case detail::payload_tag::list: kind = detail::node::kind::list; return true;
        case detail::payload_tag::counter: kind = detail::node::kind::counter; return true;
        case detail::payload_tag::text: kind = detail::node::kind::text; return true;
        default: return false;
    }
}

// One staged mutation in a transaction: what to do, with the
// arguments as the caller gave them. Totals (counter_inc) and
// target character ids (text_delete) are recomputed at commit time,
// never stored — the doc may have changed between staging and
// commit, so a stored total or target id could be stale. `target`
// is the path argument: the parent for put/insert, the target for
// remove/increment/text.
struct intent {
    enum class kind : std::uint8_t { put, insert, remove, increment, insert_text, delete_text };
    kind k = kind::put;
    path target;
    std::string key;  // put family
    std::size_t index = 0;  // insert family / text ops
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

struct doc::impl {
    std::uint64_t actor_id = 0;
    std::uint64_t clock = 0;
    // Applied ops, by (lamport, actor). Kept as a std::map on purpose:
    // save() iterates it, and the sorted order is what makes two
    // replicas' saved bytes identical (the convergence test checks
    // byte identity). Everything else below is hashed.
    std::map<detail::op_id, detail::op> log_;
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

    // Groups received in part: group id -> {size, held}. A grouped
    // op is buffered in pending_ (never applied alone); when held
    // == size the group is complete and retry_pending() applies it
    // atomically. `held` counts the members currently in pending_;
    // members enter the log only atomically with the whole group,
    // so an incomplete group has no log members. A member whose
    // group size disagrees with the size already held is malformed
    // and dropped on arrival (see doc::load).
    struct group_state {
        std::uint32_t size = 0;
        std::uint32_t held = 0;
    };
    std::map<detail::op_id, group_state> groups_;

    // True while a transaction is open on this doc (see
    // doc::begin_transaction). The transaction clears it on commit
    // or discard; a second begin while it is set fails.
    bool tx_open_ = false;

    // One queued visible-effect patch, in minimal form. The hot
    // path stores ONLY what cannot be recovered at drain time:
    //   - op: the op's id. Its kind, key, payload and parent chain
    //     all come from the op log (log_ is never erased) when
    //     take_patches() converts the record.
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
    void record_patch(detail::node* base, const detail::op& o,
                      std::uint64_t list_index, bool known_visible,
                      std::uint64_t extra = 0) {
        const std::uint32_t begin =
            static_cast<std::uint32_t>(patch_indices_.size());
        bool visible = true;
        detail::node* cur = base;
        // The root is the only node with no holder; the loop ends
        // there without a root() lookup on the hot path.
        while (visible && cur->holder_node != nullptr) {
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
                    patch_indices_.push_back(
                        visible_index(holder, el->parent, el->id));
                }
            } else {
                visible = false;  // a counter or text node holds no node
            }
            if (visible) cur = holder;
        }
        if (!visible) {
            patch_indices_.resize(begin);  // drop the partial indices
            return;
        }
        const std::uint32_t count32 = static_cast<std::uint32_t>(
            patch_indices_.size() - begin);
        patch_push(patch_record{o.id, list_index, extra, begin,
                                count32});
    }

    impl() {
        auto* root = new (arena_.allocate(sizeof(detail::node),
                                         alignof(detail::node)))
            detail::node();
        root->type = detail::node::kind::map;
        root->id = detail::k_root_id;
        nodes_.insert(detail::k_root_id, root);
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

    detail::node* find_node(const detail::op_id& id) {
        auto* found = nodes_.find(id);
        return found == nullptr ? nullptr : *found;
    }

    detail::node* root() { return nodes_.at(detail::k_root_id); }

    detail::node* create_node(const detail::op_id& id, detail::node::kind kind) {
        if (detail::node* existing = find_node(id)) return existing;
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
        return o;
    }

    void record(detail::op&& o) {
        // The op is moved, never copied: its key string and payload
        // string (when heap-allocated) transfer into the log node.
        // Callers apply first, then record, and never read the op
        // again, so the move is safe everywhere. (A per-actor clock
        // cache was tried here and reverted: the std::map touch cost
        // ~130 ns per recorded op — a cold heap line on the mutation
        // path — while state_vector() is called once per sync round,
        // so the cache cost more than it saved. state_vector() stays
        // an O(log size) scan.)
        const detail::op_id id = o.id;
        log_.emplace(id, std::move(o));
        if (id.lamport > clock) clock = id.lamport;
    }

    // Encode the whole op log (see doc::save). The transaction's
    // scratch docs are built from this.
    std::error_code save_to(std::vector<std::uint8_t>& out) const {
        detail::stream_encoder enc;
        enc.begin(static_cast<std::uint32_t>(log_.size()));
        for (const auto& [id, o] : log_) {
            (void)id;
            enc.push(o);
        }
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

    // Visible index of a child under `parent`: the position in the
    // list's visible sequence where an element with id `child`,
    // inserted after `parent`, belongs (for a new element) or sits
    // (for an existing one). RGA order is a pre-order traversal with
    // siblings by id descending, so the index is the count of visible
    // elements that precede it: at each level, the visible subtrees
    // of higher-id siblings plus 1 for each visible ancestor. The
    // walk chases parent pointers (O(depth), no map lookups) and
    // reads a subtree count only at a branch point: a chain's single
    // child is always the child on the path, so the scan breaks
    // before summing anything.
    std::size_t visible_index(detail::node* list, detail::node::list_element* parent,
                              const detail::op_id& child) {
        std::size_t index = 0;
        detail::op_id child_id = child;
        detail::node::list_element* cur = parent;
        while (true) {
            const std::vector<detail::node::list_element*>* siblings =
                cur == nullptr ? &list->root_children : &cur->children;
            for (detail::node::list_element* s : *siblings) {
                if (!(child_id < s->id)) break;  // siblings sorted id-desc
                index += subtree_count(list, s);
            }
            if (cur == nullptr) break;
            if (!cur->tombstoned) index += 1;
            child_id = cur->id;
            cur = cur->parent;
        }
        return index;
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
        while (lo < hi) {  // binary search, siblings sorted id-desc
            const std::size_t mid = (lo + hi) / 2;
            if (el->id < (*siblings)[mid]->id) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        siblings->insert(siblings->begin() + static_cast<std::ptrdiff_t>(lo), el);
        list->visible_.insert(list->visible_.begin() +
                                  static_cast<std::ptrdiff_t>(index),
                              el);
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
            index = visible_index(list, el->parent, el->id);
        }
        link_element(list, el, index);
        return index;
    }

    // Tombstone a visible element: drop it from the cached visible
    // sequence and bump the version (lazy counts go stale).
    // The element itself keeps its subtree (its children stay live).
    // Returns the element's visible index before removal.
    std::size_t remove_visible(detail::node* list, detail::node::list_element* el) {
        const std::size_t index = visible_index(list, el->parent, el->id);
        list->visible_.erase(list->visible_.begin() +
                             static_cast<std::ptrdiff_t>(index));
        el->tombstoned = true;
        ++list->version;
        return index;
    }

    // Resolve a path to a container node. Empty path = root.
    std::error_code resolve_node(const path& p, detail::node*& out) {
        detail::node* cur = root();
        for (const path_segment& seg : p) {
            if (!seg.is_index) {
                if (cur->type != detail::node::kind::map)
                    return make_error_code(errc::type_mismatch);
                const auto* entry = cur->entries.find(seg.key);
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
        const path parent_path(p.begin(), p.end() - 1);
        detail::node* parent = nullptr;
        if (const std::error_code ec = resolve_node(parent_path, parent); ec) return ec;
        const path_segment& last = p.back();
        out.parent = parent;
        if (!last.is_index) {
            if (parent->type != detail::node::kind::map)
                return make_error_code(errc::type_mismatch);
            auto* entry = parent->entries.find(last.key);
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

    // True when the element exists in the parent's real elements or
    // in the group overlay (created by an earlier member). `parent`
    // is the node resolve_node returned (null when the parent exists
    // only in the overlay); `parent_id` is used for the overlay
    // lookup.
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
        // The node this op acts on: the parent for map/list/text
        // ops, the counter itself for counter_inc.
        const detail::op_id& acted =
            o.kind == detail::op_kind::counter_inc ? o.target : o.parent;
        detail::node::kind kind;
        detail::node* node = nullptr;
        if (!resolve_node(acted, ov, kind, &node))
            return make_error_code(errc::not_found);
        if (resolved != nullptr) *resolved = node;
        switch (o.kind) {
            case detail::op_kind::map_put:
            case detail::op_kind::map_remove: {
                if (kind != detail::node::kind::map)
                    return make_error_code(errc::invalid_argument);
                return std::error_code{};
            }
            case detail::op_kind::list_insert: {
                if (kind != detail::node::kind::list)
                    return make_error_code(errc::invalid_argument);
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
        }
        return make_error_code(errc::invalid_argument);
    }

    // Record what `o` creates into the overlay, after it validated:
    // the nodes a map_put/list_insert creates, the list elements a
    // list_insert creates, and the character ids a text_insert
    // reserves. Later members validate against it.
    void overlay_add(group_overlay& ov, const detail::op& o) {
        switch (o.kind) {
            case detail::op_kind::map_put: {
                detail::node::kind kind;
                if (node_kind_for_tag(o.data.tag, kind)) ov.nodes[o.id] = kind;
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
                if (o.data.tag == detail::payload_tag::map) {
                    child = create_node(o.id, detail::node::kind::map);
                } else if (o.data.tag == detail::payload_tag::list) {
                    child = create_node(o.id, detail::node::kind::list);
                } else if (o.data.tag == detail::payload_tag::counter) {
                    child = create_node(o.id, detail::node::kind::counter);
                } else if (o.data.tag == detail::payload_tag::text) {
                    child = create_node(o.id, detail::node::kind::text);
                }
                if (child != nullptr) {
                    // Where this node would be visible. The links go
                    // stale if the put loses the LWW race; record_patch
                    // verifies them, so a stale link never yields a
                    // patch for an orphaned subtree.
                    child->holder_node = parent;
                    child->holder_key = o.key;
                    child->holder_element = nullptr;
                }
                detail::node::map_entry& entry = parent->entries[o.key];
                if (entry.last_op < o.id) {
                    // Capture the visible "before" state: a winning
                    // put carrying a scalar identical to the one
                    // already visible changes nothing.
                    const bool was_visible =
                        entry.last_op.lamport != 0 && !entry.removed;
                    const bool same_scalar =
                        was_visible && child == nullptr &&
                        entry.child == nullptr &&
                        entry.scalar.tag == o.data.tag &&
                        entry.scalar.scalar == o.data.scalar;
                    entry.last_op = o.id;
                    entry.removed = false;
                    entry.child = child;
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
                    entry.last_op = o.id;
                    entry.removed = true;
                    if (was_visible) record_patch(parent, o, 0, known_visible);
                }
                return std::error_code{};
            }
            case detail::op_kind::list_insert: {
                detail::node* parent = resolved;
                if (parent->elements.find(o.id) != nullptr)
                    return std::error_code{};
                detail::node::list_element el;
                el.id = o.id;
                el.after = o.after;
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
                if (!el->tombstoned) {
                    const std::size_t index = remove_visible(parent, el);
                    record_patch(parent, o, static_cast<std::uint64_t>(index),
                                 known_visible);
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
                    el.after = prev == nullptr ? detail::k_root_id
                                               : prev->id;
                    el.scalar.tag = detail::payload_tag::string;
                    el.scalar.scalar = run.substr(pos, len);
                    auto* stored = new (arena_.allocate(
                        sizeof(detail::node::list_element),
                        alignof(detail::node::list_element)))
                        detail::node::list_element(std::move(el));
                    parent->elements.insert(stored->id, stored);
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
                while (found < n && scan < parent->visible_.size()) {
                    detail::node::list_element* el = parent->visible_[scan];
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
                for (std::size_t idx = 0; idx < parent->visible_.size();
                     ++idx) {
                    detail::node::list_element* el = parent->visible_[idx];
                    if (std::binary_search(sorted_targets.begin(),
                                           sorted_targets.end(), el->id))
                        live.emplace_back(el, idx);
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
                    parent->visible_.erase(
                        parent->visible_.begin() +
                            static_cast<std::ptrdiff_t>(run_start -
                                                        tombstoned),
                        parent->visible_.begin() +
                            static_cast<std::ptrdiff_t>(
                                run_start - tombstoned + run_len));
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
        groups_.erase(gid);
    }

    // Try to apply one complete group (held == size). Returns true
    // when the group left pending_ (applied, or dropped as
    // malformed). A group whose members are not all valid yet stays
    // in pending_: not_found on any member means a dependency is
    // missing, so the whole group waits; invalid_argument on any
    // member drops the whole group.
    bool retry_group(const detail::op_id& gid) {
        auto git = groups_.find(gid);
        if (git == groups_.end()) return false;
        const std::uint32_t size = git->second.size;
        // Gather the members' indices in pending_, in op-id order
        // (lamport order within one actor = staging order).
        std::vector<std::size_t> idxs;
        for (std::size_t i = 0; i < pending_.size(); ++i)
            if (detail::group_id(pending_[i]) == gid) idxs.push_back(i);
        if (idxs.size() != size) return false;  // not complete (defensive)
        std::sort(idxs.begin(), idxs.end(), [&](std::size_t a, std::size_t b) {
            return pending_[a].id < pending_[b].id;
        });
        // Validate every member against the state the earlier
        // members create (the overlay) before anything applies:
        // a group applies atomically or not at all.
        group_overlay ov;
        for (std::size_t i : idxs) {
            const std::error_code ec = validate_op(pending_[i], &ov);
            if (ec == make_error_code(errc::not_found)) return false;
            if (ec) {
                erase_group(gid, idxs);
                return true;
            }
            overlay_add(ov, pending_[i]);
        }
        // All valid: move the members out and apply + record them
        // in lamport order. apply_op re-validates (it must: the
        // overlay is validation-only state), and cannot fail here —
        // the only remaining failure is a bad_alloc, which throws
        // instead of returning, the same residual as a single op
        // (see transaction::commit). The defensive branch below
        // restores the unapplied suffix to pending_ so it is not
        // lost if validation and apply ever disagree.
        std::vector<detail::op> members;
        std::vector<detail::op_id> ids;
        members.reserve(idxs.size());
        ids.reserve(idxs.size());
        for (std::size_t i : idxs) {
            ids.push_back(pending_[i].id);
            members.push_back(std::move(pending_[i]));
        }
        erase_pending_indices(idxs);
        for (const detail::op_id& id : ids) pending_ids_.erase(id);
        groups_.erase(gid);
        for (std::size_t k = 0; k < members.size(); ++k) {
            if (const std::error_code ec = apply_op(members[k]); ec) {
                (void)ec;
                for (std::size_t j = k; j < members.size(); ++j) {
                    pending_ids_.insert(members[j].id);
                    pending_.push_back(std::move(members[j]));
                }
                // The suffix waits forever: its size is the whole
                // group's, and its earlier members are already in
                // the log, so held can never reach size. That is
                // the honest state for a group that cannot apply.
                groups_.emplace(gid, group_state{size, static_cast<std::uint32_t>(members.size() - k)});
                return true;
            }
            record(std::move(members[k]));
        }
        return true;
    }

    void retry_pending() {
        bool progress = true;
        while (progress) {
            progress = false;
            // Complete groups first: a group applies atomically,
            // and only when every member is held.
            for (auto git = groups_.begin(); git != groups_.end();) {
                if (git->second.held < git->second.size) {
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
                if (log_.find(it->id) != log_.end()) {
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
                } else {
                    ++it;  // still missing a dependency
                }
            }
        }
    }

    std::error_code put_impl(const path& parent, const std::string& key,
                             const detail::payload& data) {
        detail::node* p = nullptr;
        if (const std::error_code ec = resolve_node(parent, p); ec) return ec;
        if (p->type != detail::node::kind::map)
            return make_error_code(errc::type_mismatch);
        detail::op o = new_op(detail::op_kind::map_put);
        o.parent = p->id;
        o.key = key;
        o.data = data;
        // Local op: the parent was resolved through the visible tree.
        if (const std::error_code ec = apply_op(o, true); ec) return ec;
        record(std::move(o));
        return std::error_code{};
    }

    std::error_code insert_impl(const path& parent, std::size_t index,
                                const detail::payload& data) {
        detail::node* p = nullptr;
        if (const std::error_code ec = resolve_node(parent, p); ec) return ec;
        if (p->type != detail::node::kind::list)
            return make_error_code(errc::type_mismatch);
        std::vector<detail::node::list_element*>& seq = p->visible_;
        if (index > seq.size()) return make_error_code(errc::invalid_argument);
        detail::op o = new_op(detail::op_kind::list_insert);
        o.parent = p->id;
        o.after = index == 0 ? detail::k_root_id : seq[index - 1]->id;
        o.data = data;
        // Local op: the parent was resolved through the visible tree.
        if (const std::error_code ec = apply_op(o, true); ec) return ec;
        record(std::move(o));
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
        o.parent = node->id;
        o.after = index == 0
                      ? detail::k_root_id
                      : node->visible_[index - 1]->id;
        o.data.tag = detail::payload_tag::string;
        o.data.scalar = std::string(text);
        // Local op: the target was resolved through the visible tree.
        if (const std::error_code ec = apply_op(o, true); ec) return ec;
        record(std::move(o));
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
        auto targets = std::make_unique<std::vector<detail::op_id>>();
        targets->reserve(count);
        for (std::size_t i = 0; i < count; ++i)
            targets->push_back(node->visible_[index + i]->id);
        detail::op o = new_op(detail::op_kind::text_delete);
        o.parent = node->id;
        o.targets = std::move(targets);
        // Local op: the target was resolved through the visible tree.
        if (const std::error_code ec = apply_op(o, true); ec) return ec;
        record(std::move(o));
        return std::error_code{};
    }

    std::error_code remove_impl(const path& target_path) {
        impl::target t;
        if (const std::error_code ec = resolve_target(target_path, t); ec) return ec;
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
        // Local op: the target was resolved through the visible tree.
        if (const std::error_code ec = apply_op(o, true); ec) return ec;
        record(std::move(o));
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
        // Local op: the counter was resolved through the visible tree.
        if (const std::error_code ec = apply_op(o, true); ec) return ec;
        record(std::move(o));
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
        const std::uint64_t group_lamport = created[0].lamport;
        const std::uint32_t size =
            static_cast<std::uint32_t>(created.size());
        for (const detail::op_id& id : created) {
            const auto found = log_.find(id);
            if (found == log_.end())
                return make_error_code(errc::internal_error);
            found->second.group_lamport = group_lamport;
            found->second.group_size = size;
        }
        return std::error_code{};
    }
};

doc::doc() : impl_(new impl()) { impl_->actor_id = random_actor_id(); }

doc::doc(std::uint64_t actor_id) : impl_(new impl()) {
    // Actor id 0 is reserved (it is the root node's id component).
    impl_->actor_id = actor_id == 0 ? 1 : actor_id;
}

doc::doc(doc&&) noexcept = default;
doc& doc::operator=(doc&&) noexcept = default;
doc::~doc() = default;

std::uint64_t doc::actor_id() const noexcept {
    return impl_ ? impl_->actor_id : 0;
}
std::uint64_t doc::clock() const noexcept { return impl_ ? impl_->clock : 0; }
std::size_t doc::op_count() const noexcept { return impl_ ? impl_->log_.size() : 0; }
std::size_t doc::pending_count() const noexcept {
    return impl_ ? impl_->pending_.size() : 0;
}

std::error_code doc::put(const path& parent, const std::string& key,
                         const value& scalar) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        if (!scalar.is_scalar()) return make_error_code(errc::invalid_argument);
        return impl_->put_impl(parent, key, payload_from_value(scalar));
    });
}

std::error_code doc::put_counter(const path& parent, const std::string& key) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::counter;
        return impl_->put_impl(parent, key, data);
    });
}

std::error_code doc::make_map(const path& parent, const std::string& key) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::map;
        return impl_->put_impl(parent, key, data);
    });
}

std::error_code doc::make_list(const path& parent, const std::string& key) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::list;
        return impl_->put_impl(parent, key, data);
    });
}

std::error_code doc::insert(const path& parent, std::size_t index,
                            const value& scalar) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        if (!scalar.is_scalar()) return make_error_code(errc::invalid_argument);
        return impl_->insert_impl(parent, index, payload_from_value(scalar));
    });
}

std::error_code doc::insert_counter(const path& parent, std::size_t index) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::counter;
        return impl_->insert_impl(parent, index, data);
    });
}

std::error_code doc::make_map_at(const path& parent, std::size_t index) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::map;
        return impl_->insert_impl(parent, index, data);
    });
}

std::error_code doc::make_list_at(const path& parent, std::size_t index) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::list;
        return impl_->insert_impl(parent, index, data);
    });
}

std::error_code doc::make_text(const path& parent, const std::string& key) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::text;
        return impl_->put_impl(parent, key, data);
    });
}

std::error_code doc::make_text_at(const path& parent, std::size_t index) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::payload data;
        data.tag = detail::payload_tag::text;
        return impl_->insert_impl(parent, index, data);
    });
}

std::error_code doc::insert_text(const path& target, std::size_t index,
                                 std::string_view text) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        return impl_->insert_text_impl(target, index, text);
    });
}

std::error_code doc::delete_text(const path& target, std::size_t index,
                                 std::size_t length) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        return impl_->delete_text_impl(target, index, length);
    });
}

std::error_code doc::remove(const path& target) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        return impl_->remove_impl(target);
    });
}

std::error_code doc::increment(const path& target, std::int64_t delta) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        return impl_->increment_impl(target, delta);
    });
}

std::error_code doc::get(const path& target, value& out) const {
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

std::error_code doc::dump(std::string& out) const {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        out = canonical(impl_->snapshot(impl_->root()));
        return std::error_code{};
    });
}

std::error_code doc::state_vector(
    std::map<std::uint64_t, std::uint64_t>& out) const {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        out.clear();
        for (const auto& [id, o] : impl_->log_) {
            (void)o;
            std::uint64_t& v = out[id.actor];
            if (id.lamport > v) v = id.lamport;
        }
        return std::error_code{};
    });
}

std::error_code doc::save(std::vector<std::uint8_t>& out) const {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        // Encode straight from the log: no intermediate op vector.
        return impl_->save_to(out);
    });
}

std::error_code doc::save_incremental(
    const std::map<std::uint64_t, std::uint64_t>& since,
    std::vector<std::uint8_t>& out) const {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        detail::stream_encoder enc;
        enc.begin(static_cast<std::uint32_t>(impl_->log_.size()));
        for (const auto& [id, o] : impl_->log_) {
            (void)o;
            const auto it = since.find(id.actor);
            const std::uint64_t have = it == since.end() ? 0 : it->second;
            if (id.lamport > have) enc.push(o);
        }
        out = enc.finish();
        return std::error_code{};
    });
}

std::error_code doc::load(const std::uint8_t* data, std::size_t size) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        if (data == nullptr && size != 0)
            return make_error_code(errc::invalid_argument);
        std::vector<detail::op> ops;
        if (const std::error_code ec = detail::decode_ops(data, size, ops); ec)
            return ec;
        for (detail::op& o : ops) {
            if (o.id.lamport > impl_->clock) impl_->clock = o.id.lamport;
            if (impl_->log_.find(o.id) != impl_->log_.end()) continue;
            if (impl_->pending_ids_.find(o.id) != impl_->pending_ids_.end()) continue;
            if (o.group_lamport != 0) {
                // Grouped op: never apply alone. Buffer it and let
                // retry_pending() apply the group once every member
                // is held, so a peer that has only part of a group
                // observes nothing of it. A member whose group size
                // disagrees with the size already held for the group
                // is malformed: drop it (the group it claims can
                // never complete).
                const detail::op_id gid = detail::group_id(o);
                auto git = impl_->groups_.find(gid);
                if (git != impl_->groups_.end() &&
                    git->second.size != o.group_size)
                    continue;
                if (git == impl_->groups_.end()) {
                    impl_->groups_.emplace(
                        gid, impl::group_state{o.group_size, 0});
                    git = impl_->groups_.find(gid);
                }
                ++git->second.held;
                const detail::op_id id = o.id;
                impl_->pending_.push_back(std::move(o));
                impl_->pending_ids_.insert(id);
                continue;
            }
            const std::error_code ec = impl_->apply_op(o);
            if (!ec) {
                impl_->record(std::move(o));
            } else if (ec == make_error_code(errc::invalid_argument)) {
                // Malformed op: drop it. It can never apply anywhere.
            } else {
                // The op is moved, never copied (it holds a
                // unique_ptr for text_delete targets); capture the
                // id first — a moved-from op id is still a valid
                // id, but reading it after the move would be
                // needlessly obscure.
                const detail::op_id id = o.id;
                impl_->pending_.push_back(std::move(o));
                impl_->pending_ids_.insert(id);
            }
        }
        impl_->retry_pending();
        return std::error_code{};
    });
}

std::error_code doc::load(const std::vector<std::uint8_t>& bytes) {
    return load(bytes.data(), bytes.size());
}

std::error_code doc::take_patches(std::vector<patch>& out) {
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
            // The op lives in the log (log_ is never erased, and the
            // op was recorded after it applied); it carries the kind,
            // key and payload the record deliberately does not copy
            // on the hot path.
            const auto found = impl_->log_.find(rec.op);
            if (found == impl_->log_.end())
                return make_error_code(errc::internal_error);
            const detail::op& o = found->second;
            patch p;
            // Rebuild the path from the op's parent chain. Segments
            // are collected bottom-up, then reversed: a map-held
            // ancestor contributes its creating op's key, a
            // list-held ancestor contributes the apply-time index
            // the record captured (indices shift, so they cannot be
            // recomputed here). The chain follows the ops that
            // created the containers, which is the path the change
            // had when it applied — the mirror applies patches in
            // order, so that is the path it needs even if a later op
            // has since replaced an ancestor. Each step moves to a
            // strictly smaller Lamport timestamp (a child op's parent
            // is always created first), so the walk terminates; the
            // step bound below is defence against a corrupt log.
            path prefix;
            std::size_t consumed = 0;
            std::size_t steps = 0;
            detail::op_id cur =
                o.kind == detail::op_kind::counter_inc ? o.target : o.parent;
            while (cur != detail::k_root_id) {
                if (++steps > impl_->log_.size())
                    return make_error_code(errc::internal_error);
                const auto parent_found = impl_->log_.find(cur);
                if (parent_found == impl_->log_.end())
                    return make_error_code(errc::internal_error);
                const detail::op& pop = parent_found->second;
                if (pop.kind == detail::op_kind::map_put) {
                    prefix.push_back(path_segment::key_of(pop.key));
                    cur = pop.parent;
                } else if (pop.kind == detail::op_kind::list_insert) {
                    if (consumed >= rec.idx_count)
                        return make_error_code(errc::internal_error);
                    prefix.push_back(path_segment::index_of(
                        static_cast<std::size_t>(
                            impl_->patch_indices_[rec.idx_begin + consumed])));
                    ++consumed;
                    cur = pop.parent;
                } else {
                    // A node is only ever created by a map_put or a
                    // list_insert; anything else means a corrupt log.
                    return make_error_code(errc::internal_error);
                }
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
    doc::impl* owner = nullptr;  // the doc's impl; must outlive this transaction
    std::unique_ptr<doc> scratch;  // validation copy, built lazily on first stage
    std::vector<intent> intents;  // staged intents, in staging order
    std::error_code begin_error;  // set when begin failed (nested / no doc)
    bool closed = false;  // commit() called, or discarded
    std::uint64_t base_op_count = 0;  // owner's op count when the scratch was built

    // Mark the transaction closed and release the doc's open flag.
    // Called on commit (success or failure) and on discard.
    void close() {
        if (closed) return;
        closed = true;
        if (owner != nullptr) owner->tx_open_ = false;
    }

    // Build the scratch from the owner's current save, if it does
    // not exist yet. Records the owner's op count: commit's fast
    // path trusts the staging validation only while that count is
    // unchanged.
    std::error_code ensure_scratch() {
        if (scratch) return std::error_code{};
        if (owner == nullptr) return make_error_code(errc::internal_error);
        std::vector<std::uint8_t> bytes;
        if (const std::error_code ec = owner->save_to(bytes); ec) return ec;
        auto s = std::make_unique<doc>(owner->actor_id);
        if (const std::error_code ec = s->load(bytes); ec) return ec;
        base_op_count = owner->log_.size();
        scratch = std::move(s);
        return std::error_code{};
    }

    // Stage one intent: validate it against the scratch (creating
    // the scratch if needed) and record it when it creates an op.
    // `apply` applies the intent's method to a doc. A staging call
    // that fails, or that creates no op (an empty insert/delete),
    // records nothing.
    template <typename F>
    std::error_code stage(intent&& in, F&& apply) {
        if (begin_error) return begin_error;
        if (closed) return make_error_code(errc::invalid_argument);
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

std::error_code transaction::put(const path& parent, const std::string& key,
                                const value& scalar) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        if (!scalar.is_scalar()) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::put;
        in.target = parent;
        in.key = key;
        in.data = payload_from_value(scalar);
        return impl_->stage(std::move(in), [&](doc& d) {
            return d.put(parent, key, scalar);
        });
    });
}

std::error_code transaction::put_counter(const path& parent,
                                        const std::string& key) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::put;
        in.target = parent;
        in.key = key;
        in.data.tag = detail::payload_tag::counter;
        return impl_->stage(std::move(in),
                            [&](doc& d) { return d.put_counter(parent, key); });
    });
}

std::error_code transaction::make_map(const path& parent,
                                      const std::string& key) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::put;
        in.target = parent;
        in.key = key;
        in.data.tag = detail::payload_tag::map;
        return impl_->stage(std::move(in),
                            [&](doc& d) { return d.make_map(parent, key); });
    });
}

std::error_code transaction::make_list(const path& parent,
                                       const std::string& key) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::put;
        in.target = parent;
        in.key = key;
        in.data.tag = detail::payload_tag::list;
        return impl_->stage(std::move(in),
                            [&](doc& d) { return d.make_list(parent, key); });
    });
}

std::error_code transaction::make_text(const path& parent,
                                       const std::string& key) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::put;
        in.target = parent;
        in.key = key;
        in.data.tag = detail::payload_tag::text;
        return impl_->stage(std::move(in),
                            [&](doc& d) { return d.make_text(parent, key); });
    });
}

std::error_code transaction::insert(const path& parent, std::size_t index,
                                    const value& scalar) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        if (!scalar.is_scalar()) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::insert;
        in.target = parent;
        in.index = index;
        in.data = payload_from_value(scalar);
        return impl_->stage(std::move(in), [&](doc& d) {
            return d.insert(parent, index, scalar);
        });
    });
}

std::error_code transaction::insert_counter(const path& parent,
                                           std::size_t index) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::insert;
        in.target = parent;
        in.index = index;
        in.data.tag = detail::payload_tag::counter;
        return impl_->stage(std::move(in), [&](doc& d) {
            return d.insert_counter(parent, index);
        });
    });
}

std::error_code transaction::make_map_at(const path& parent,
                                         std::size_t index) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::insert;
        in.target = parent;
        in.index = index;
        in.data.tag = detail::payload_tag::map;
        return impl_->stage(std::move(in), [&](doc& d) {
            return d.make_map_at(parent, index);
        });
    });
}

std::error_code transaction::make_list_at(const path& parent,
                                          std::size_t index) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::insert;
        in.target = parent;
        in.index = index;
        in.data.tag = detail::payload_tag::list;
        return impl_->stage(std::move(in), [&](doc& d) {
            return d.make_list_at(parent, index);
        });
    });
}

std::error_code transaction::make_text_at(const path& parent,
                                          std::size_t index) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::insert;
        in.target = parent;
        in.index = index;
        in.data.tag = detail::payload_tag::text;
        return impl_->stage(std::move(in), [&](doc& d) {
            return d.make_text_at(parent, index);
        });
    });
}

std::error_code transaction::remove(const path& target) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::remove;
        in.target = target;
        return impl_->stage(std::move(in),
                            [&](doc& d) { return d.remove(target); });
    });
}

std::error_code transaction::increment(const path& target,
                                       std::int64_t delta) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::increment;
        in.target = target;
        in.delta = delta;
        return impl_->stage(std::move(in), [&](doc& d) {
            return d.increment(target, delta);
        });
    });
}

std::error_code transaction::insert_text(const path& target,
                                         std::size_t index,
                                         std::string_view text) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::insert_text;
        in.target = target;
        in.index = index;
        in.text = std::string(text);
        return impl_->stage(std::move(in), [&](doc& d) {
            return d.insert_text(target, index, text);
        });
    });
}

std::error_code transaction::delete_text(const path& target,
                                         std::size_t index,
                                         std::size_t length) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        intent in;
        in.k = intent::kind::delete_text;
        in.target = target;
        in.index = index;
        in.length = length;
        return impl_->stage(std::move(in), [&](doc& d) {
            return d.delete_text(target, index, length);
        });
    });
}

std::error_code transaction::commit() {
    return guard([&] {
        if (!impl_) return make_error_code(errc::invalid_argument);
        if (impl_->begin_error) return impl_->begin_error;
        if (impl_->closed) return make_error_code(errc::invalid_argument);
        impl_->close();  // closed whether commit succeeds or fails
        if (impl_->intents.empty()) return std::error_code{};
        // Fast path: no direct mutation since the scratch was built.
        // The log only grows, so the op count is a sound "changed"
        // watermark — a load that only buffers a pending op advances
        // the clock but changes no visible state, and the staging
        // validation is about the visible state, so it stays
        // current; the ops just get higher lamports.
        if (impl_->scratch != nullptr &&
            impl_->owner->log_.size() == impl_->base_op_count) {
            return impl_->owner->apply_intents(impl_->intents);
        }
        // Slow path: re-validate everything against the CURRENT doc
        // state, on a fresh scratch. Any failure leaves the real
        // doc untouched.
        auto probe = std::make_unique<doc>(impl_->owner->actor_id);
        std::vector<std::uint8_t> bytes;
        if (const std::error_code ec = impl_->owner->save_to(bytes); ec)
            return ec;
        if (const std::error_code ec = probe->load(bytes); ec) return ec;
        if (const std::error_code ec =
                probe->impl_->apply_intents(impl_->intents);
            ec)
            return ec;
        // Validated: apply to the real doc. The probe and the real
        // doc share state and clock, so the same op ids result. A
        // failure here is a bad_alloc (or an internal bug), not a
        // validation failure — the doc may be partially modified,
        // the same residual as a single op's bad_alloc.
        return impl_->owner->apply_intents(impl_->intents);
    });
}

transaction doc::begin_transaction() {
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
