#include "crdtcxx/doc.hxx"

#include "crdtcxx/value.hxx"
#include "arena.hxx"
#include "internal.hxx"

#include <charconv>
#include <limits>
#include <map>
#include <new>
#include <random>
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
    }
    return value{};
}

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

std::int64_t node::counter_value() const {
    // The counter's value is the sum of its per-actor slot totals,
    // clamped once to the int64 range. It must NOT be a pairwise
    // saturating fold: saturating addition is not associative, so
    // folding it over the hash table's iteration order made the value
    // depend on the order ops were applied — a doc loaded from the
    // wire (ops in wire order) and the same doc reloaded from its own
    // save (ops in log order, sorted by op id) disagreed on a counter
    // whose true sum overflows int64 (found by libFuzzer: the true
    // sum is below INT64_MIN, but the fold reported INT64_MIN + 5,
    // then INT64_MIN + 3 after a reload). Accumulate the exact sum in
    // a 128-bit (hi, lo) pair instead — portable, no __int128, which
    // MSVC lacks — and clamp once at the end. The result is a pure
    // function of the op set, independent of application order.
    std::int64_t hi = 0;
    std::uint64_t lo = 0;
    for (const auto& [actor, slot] : slots) {
        (void)actor;
        const std::int64_t v = slot.second;
        const std::uint64_t uv = static_cast<std::uint64_t>(v);
        const std::uint64_t next_lo = lo + uv;
        hi += (v < 0 ? -1 : 0) + (next_lo < lo ? 1 : 0);
        lo = next_lo;
    }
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

    // Link a freshly created element into the RGA order: sorted
    // children of its parent, an insert into the cached visible
    // sequence, and a version bump (which invalidates the lazy
    // subtree-count caches). The index is computed before linking,
    // so the walk never sees the new element itself. Fast path: when
    // the parent is the last visible element, the new element goes
    // at the end — the parent has no visible descendants (any would
    // come after it), and no visible child of the parent can precede
    // it (a visible child would be such a descendant) — so no walk.
    void add_visible(detail::node* list, detail::node::list_element* el) {
        std::size_t index = 0;
        if (el->parent != nullptr && !list->visible_.empty() &&
            el->parent == list->visible_.back()) {
            index = list->visible_.size();
        } else {
            index = visible_index(list, el->parent, el->id);
        }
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

    // Tombstone a visible element: drop it from the cached visible
    // sequence and bump the version (lazy counts go stale).
    // The element itself keeps its subtree (its children stay live).
    void remove_visible(detail::node* list, detail::node::list_element* el) {
        const std::size_t index = visible_index(list, el->parent, el->id);
        list->visible_.erase(list->visible_.begin() +
                             static_cast<std::ptrdiff_t>(index));
        el->tombstoned = true;
        ++list->version;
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
        }
        return value{};
    }

    // Apply one op. ok = applied; not_found = a dependency is missing
    // (caller buffers the op); invalid_argument = malformed op (caller
    // drops it). The op is NOT recorded in the log here; the caller does
    // that after a successful apply.
    std::error_code apply_op(const detail::op& o) {
        switch (o.kind) {
            case detail::op_kind::map_put: {
                detail::node* parent = find_node(o.parent);
                if (parent == nullptr) return make_error_code(errc::not_found);
                if (parent->type != detail::node::kind::map)
                    return make_error_code(errc::invalid_argument);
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
                }
                detail::node::map_entry& entry = parent->entries[o.key];
                if (entry.last_op < o.id) {
                    entry.last_op = o.id;
                    entry.removed = false;
                    entry.child = child;
                    if (child == nullptr) entry.scalar = o.data;
                }
                return std::error_code{};
            }
            case detail::op_kind::map_remove: {
                detail::node* parent = find_node(o.parent);
                if (parent == nullptr) return make_error_code(errc::not_found);
                if (parent->type != detail::node::kind::map)
                    return make_error_code(errc::invalid_argument);
                detail::node::map_entry& entry = parent->entries[o.key];
                if (entry.last_op < o.id) {
                    entry.last_op = o.id;
                    entry.removed = true;
                }
                return std::error_code{};
            }
            case detail::op_kind::list_insert: {
                detail::node* parent = find_node(o.parent);
                if (parent == nullptr) return make_error_code(errc::not_found);
                if (parent->type != detail::node::kind::list)
                    return make_error_code(errc::invalid_argument);
                if (o.after != detail::k_root_id &&
                    parent->elements.find(o.after) == nullptr)
                    return make_error_code(errc::not_found);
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
                add_visible(parent, stored);
                return std::error_code{};
            }
            case detail::op_kind::list_remove: {
                detail::node* parent = find_node(o.parent);
                if (parent == nullptr) return make_error_code(errc::not_found);
                if (parent->type != detail::node::kind::list)
                    return make_error_code(errc::invalid_argument);
                auto* found = parent->elements.find(o.target);
                if (found == nullptr)
                    return make_error_code(errc::not_found);
                detail::node::list_element* el = *found;
                if (!el->tombstoned) remove_visible(parent, el);
                return std::error_code{};
            }
            case detail::op_kind::counter_inc: {
                detail::node* node = find_node(o.target);
                if (node == nullptr) return make_error_code(errc::not_found);
                if (node->type != detail::node::kind::counter)
                    return make_error_code(errc::invalid_argument);
                auto& slot = node->slots[o.id.actor];
                if (o.id.lamport > slot.first) slot = {o.id.lamport, o.total};
                return std::error_code{};
            }
        }
        return make_error_code(errc::invalid_argument);
    }

    void retry_pending() {
        bool progress = true;
        while (progress) {
            progress = false;
            for (auto it = pending_.begin(); it != pending_.end();) {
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
        if (const std::error_code ec = apply_op(o); ec) return ec;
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
        if (const std::error_code ec = apply_op(o); ec) return ec;
        record(std::move(o));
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

std::error_code doc::remove(const path& target) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        impl::target t;
        if (const std::error_code ec = impl_->resolve_target(target, t); ec) return ec;
        detail::op o;
        if (t.is_key) {
            o = impl_->new_op(detail::op_kind::map_remove);
            o.parent = t.parent->id;
            o.key = t.key;
        } else {
            o = impl_->new_op(detail::op_kind::list_remove);
            o.parent = t.parent->id;
            o.target = t.element->id;
        }
        if (const std::error_code ec = impl_->apply_op(o); ec) return ec;
        impl_->record(std::move(o));
        return std::error_code{};
    });
}

std::error_code doc::increment(const path& target, std::int64_t delta) {
    return guard([&] {
        if (!impl_) return make_error_code(errc::internal_error);
        impl::target t;
        if (const std::error_code ec = impl_->resolve_target(target, t); ec) return ec;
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
        const auto* slot = counter->slots.find(impl_->actor_id);
        const std::int64_t mine = slot == nullptr ? 0 : slot->second;
        detail::op o = impl_->new_op(detail::op_kind::counter_inc);
        o.target = counter->id;
        o.delta = delta;
        o.total = detail::saturating_add(mine, delta);
        if (const std::error_code ec = impl_->apply_op(o); ec) return ec;
        impl_->record(std::move(o));
        return std::error_code{};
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
        detail::stream_encoder enc;
        enc.begin(static_cast<std::uint32_t>(impl_->log_.size()));
        for (const auto& [id, o] : impl_->log_) {
            (void)id;
            enc.push(o);
        }
        out = enc.finish();
        return std::error_code{};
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
            const std::error_code ec = impl_->apply_op(o);
            if (!ec) {
                impl_->record(std::move(o));
            } else if (ec == make_error_code(errc::invalid_argument)) {
                // Malformed op: drop it. It can never apply anywhere.
            } else {
                impl_->pending_.push_back(o);
                impl_->pending_ids_.insert(o.id);
            }
        }
        impl_->retry_pending();
        return std::error_code{};
    });
}

std::error_code doc::load(const std::vector<std::uint8_t>& bytes) {
    return load(bytes.data(), bytes.size());
}

}  // namespace crdt
