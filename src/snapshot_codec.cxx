// Snapshot codec: the CRDS snapshot format (see internal.hxx
// snapshot_data). Kept in its own translation unit so the op-log
// codec's hot encode path keeps its inlining profile: the snapshot
// encoder is cold, the op encoder is not, and sharing one unit
// cost the op encoder ~2x at -O3.
#include "codec_util.hxx"
#include "internal.hxx"

#include "crdtcxx/error.hxx"

#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace crdt::detail {
namespace {

// Snapshot magic + version (its own magic so an op-log reader and
// a snapshot reader can never mistake each other's bytes).
// Version 2 adds the list element's tombstone winner (removed_by);
// version 1 snapshots still load, with the winner defaulting to
// the element's own id. Version 3 adds the husk mark (and, for a
// map entry, the husked node's id): an entry or element whose
// container node was dropped. Versions 1 and 2 still load, with
// husk defaulting to false — a husk from an old snapshot is
// treated as a scalar, so a duplicate creation op or restore for
// it is dropped rather than materializing a node it cannot prove.
// Version 4 carries retained husk interiors: a node whose holder
// marks it husked is serialized with its contents and a husk
// flag, so a restore after the load brings back the same state
// as on the doc that took the snapshot. Older snapshots carry
// no interiors; their husks materialize empty, as before.
// Version 5 carries the pruned node id set: nodes dropped for
// good, whose ops must no-op after the load exactly as they
// did on the doc that dropped them. Older snapshots leave the
// set to be inferred from the frontier, which cannot tell a
// pruned node from a scalar element sharing its id.
// Version 6 carries each frontier head's hash (so a loaded doc
// can tell its absorbed chain from a forked one) and ends with
// an integrity hash over every preceding byte: a corrupted
// snapshot fails to load instead of materializing as a
// different state. Older snapshots load with head hashes
// unknown (0) and no body hash to verify.
// Version 7 carries each list element's position claim (the
// winning move's stamp and anchor), so a snapshot of a doc
// with moved elements restores their order. Older snapshots
// load with every claim at its insert anchor.
constexpr std::uint8_t k_snapshot_magic[4] = {'C', 'R', 'D', 'S'};
constexpr std::uint16_t k_snapshot_version = 7;
constexpr std::uint16_t k_snapshot_version_v2 = 2;
constexpr std::uint16_t k_snapshot_version_v3 = 3;
constexpr std::uint16_t k_snapshot_version_v4 = 4;
constexpr std::uint16_t k_snapshot_version_v5 = 5;
constexpr std::uint16_t k_snapshot_version_v6 = 6;

// A flag byte is 0 or 1; anything else is corrupt.
bool read_flag(reader& r, bool& out) {
    std::uint8_t v = 0;
    if (!r.u8(v) || v > 1) return false;
    out = v != 0;
    return true;
}

// A scalar slot holds a scalar: a container tag is a state no real
// doc can be in (a container payload always creates a child node
// instead).
bool is_scalar_tag(payload_tag tag) {
    return tag <= payload_tag::string;
}

// Scalar payload encoding, the same wire form as the op log's
// payload (tag byte + value). Local to the snapshot codec so the
// op-log codec's encode_payload keeps its call sites.
void write_scalar(byte_writer& w, const payload& p) {
    switch (p.tag) {
        case payload_tag::null:
            w.u8(k_tag_null);
            break;
        case payload_tag::boolean:
            w.u8(k_tag_bool);
            w.u8(std::get<bool>(p.scalar) ? 1 : 0);
            break;
        case payload_tag::integer:
            w.u8(k_tag_int);
            w.i64(std::get<std::int64_t>(p.scalar));
            break;
        case payload_tag::real:
            w.u8(k_tag_double);
            w.f64(std::get<double>(p.scalar));
            break;
        case payload_tag::string:
            w.u8(k_tag_string);
            w.str(std::get<std::string>(p.scalar));
            break;
        case payload_tag::map:
            w.u8(k_tag_map);
            break;
        case payload_tag::list:
            w.u8(k_tag_list);
            break;
        case payload_tag::counter:
            w.u8(k_tag_counter);
            break;
        case payload_tag::text:
            w.u8(k_tag_text);
            break;
    }
}

bool read_scalar(reader& r, payload& out) {
    std::uint8_t tag = 0;
    if (!r.u8(tag) || tag > k_tag_text) return false;
    switch (tag) {
        case k_tag_null:
            out.tag = payload_tag::null;
            return true;
        case k_tag_bool: {
            std::uint8_t b = 0;
            if (!r.u8(b) || b > 1) return false;
            out.tag = payload_tag::boolean;
            out.scalar = b != 0;
            return true;
        }
        case k_tag_int: {
            std::int64_t v = 0;
            if (!r.i64(v)) return false;
            out.tag = payload_tag::integer;
            out.scalar = v;
            return true;
        }
        case k_tag_double: {
            double v = 0;
            if (!r.f64(v)) return false;
            out.tag = payload_tag::real;
            out.scalar = v;
            return true;
        }
        case k_tag_string: {
            std::string s;
            if (!r.str(s)) return false;
            out.tag = payload_tag::string;
            out.scalar = std::move(s);
            return true;
        }
        case k_tag_map:
            out.tag = payload_tag::map;
            return true;
        case k_tag_list:
            out.tag = payload_tag::list;
            return true;
        case k_tag_counter:
            out.tag = payload_tag::counter;
            return true;
        case k_tag_text:
            out.tag = payload_tag::text;
            return true;
        default:
            return false;
    }
}

// Validates a list/text element's scalar slot once read. A live
// text element holds exactly one Unicode scalar; a tombstoned
// one's payload is freed by compaction, so its scalar is unread
// and unchecked — only live elements are ever rendered.
std::error_code validate_text_element(node::kind kind,
                                      const snapshot_element& e) {
    if (kind == node::kind::text && !e.tombstoned) {
        if (e.scalar.tag != payload_tag::string)
            return make_error_code(errc::bad_data);
        const std::string& ch =
            std::get<std::string>(e.scalar.scalar);
        if (!utf8_valid(ch) || utf8_count(ch) != 1)
            return make_error_code(errc::bad_data);
        return std::error_code{};
    }
    if (!is_scalar_tag(e.scalar.tag))
        return make_error_code(errc::bad_data);
    return std::error_code{};
}

void encode_map_entries(byte_writer& w, const snapshot_node& n) {
    w.u32(static_cast<std::uint32_t>(n.entries.size()));
    for (const snapshot_entry& e : n.entries) {
        w.str(e.key);
        w.id(e.last_op);
        w.u8(e.removed ? 1 : 0);
        if (e.child != k_root_id) {
            w.u8(1);
            w.u8(0);  // not a husk: it holds a node
            w.id(e.child);
        } else {
            w.u8(0);
            w.u8(e.husk ? 1 : 0);
            write_scalar(w, e.scalar);
            if (e.husk) w.id(e.husk_id);
        }
    }
}

void encode_list_elements(byte_writer& w, const snapshot_node& n) {
    w.u32(static_cast<std::uint32_t>(n.elements.size()));
    for (const snapshot_element& e : n.elements) {
        w.id(e.id);
        w.id(e.after);
        w.u8(e.tombstoned ? 1 : 0);
        w.id(e.removed_by);
        if (e.child != k_root_id) {
            w.u8(1);
            w.u8(0);  // not a husk: it holds a node
            w.id(e.child);
        } else {
            w.u8(0);
            w.u8(e.husk ? 1 : 0);
            write_scalar(w, e.scalar);
        }
        w.id(e.claim_stamp);
        w.id(e.claim_anchor);
    }
}

void encode_counter_slots(byte_writer& w, const snapshot_node& n) {
    w.u32(static_cast<std::uint32_t>(n.slots.size()));
    for (const auto& [actor, slot] : n.slots) {
        w.u64(actor);
        w.u64(slot.first);
        w.i64(slot.second);
    }
}

std::error_code decode_frontier(reader& r, snapshot_data& out,
                                std::uint16_t version) {
    std::uint32_t frontier_count = 0;
    if (!r.u32(frontier_count)) return make_error_code(errc::bad_data);
    // One frontier entry is 16 bytes (24 from version 6, which
    // adds the head hash); a larger count cannot be real.
    const std::size_t entry_size =
        version >= k_snapshot_version_v6 ? 24 : 16;
    if (static_cast<std::size_t>(frontier_count) * entry_size > r.n)
        return make_error_code(errc::bad_data);
    for (std::uint32_t i = 0; i < frontier_count; ++i) {
        std::uint64_t actor = 0;
        chain_head head;
        if (!r.u64(actor) || !r.u64(head.lamport))
            return make_error_code(errc::bad_data);
        if (version >= k_snapshot_version_v6 && !r.u64(head.hash))
            return make_error_code(errc::bad_data);
        if (actor == 0) return make_error_code(errc::bad_data);
        // A zero lamport means "nothing seen": it carries no
        // information, so it is dropped, not stored.
        if (head.lamport == 0) continue;
        if (!out.frontier.emplace(actor, head).second)
            return make_error_code(errc::bad_data);  // repeated actor
    }
    return std::error_code{};
}

std::error_code decode_node_header(
    reader& r, snapshot_node& n, bool& have_root,
    detail::flat_set<op_id, op_id_hash>& node_ids,
    std::uint16_t version) {
    if (!r.id(n.id)) return make_error_code(errc::bad_data);
    std::uint8_t kind = 0;
    if (!r.u8(kind) || kind > 3) return make_error_code(errc::bad_data);
    n.kind = static_cast<node::kind>(kind);
#ifdef CRDTCXX_NO_TEXT
    if (n.kind == node::kind::text)
        return make_error_code(errc::bad_data);
#endif
#ifdef CRDTCXX_NO_COUNTER
    if (n.kind == node::kind::counter)
        return make_error_code(errc::bad_data);
#endif
    if (!r.id(n.holder) || !r.str(n.holder_key) ||
        !r.id(n.holder_element))
        return make_error_code(errc::bad_data);
    if (version >= k_snapshot_version_v4) {
        if (!read_flag(r, n.husk))
            return make_error_code(errc::bad_data);
        // The root is never a husk: it has no holder to mark it.
        if (n.husk && n.id == k_root_id)
            return make_error_code(errc::bad_data);
    }
    if (n.id == k_root_id) {
        if (n.kind != node::kind::map || have_root)
            return make_error_code(errc::bad_data);
        have_root = true;
    } else if (n.id.lamport == 0 || n.id.actor == 0) {
        return make_error_code(errc::bad_data);
    }
    if (!node_ids.insert(n.id))
        return make_error_code(errc::bad_data);  // repeated node id
    return std::error_code{};
}

std::error_code decode_map_entries(reader& r, snapshot_node& n,
                                   std::uint16_t version) {
    std::uint32_t count = 0;
    if (!r.u32(count)) return make_error_code(errc::bad_data);
    // One entry is at least 23 bytes in versions 1-2, 24 in
    // version 3 (the husk flag), plus 16 more for a husk entry.
    const std::size_t min_entry =
        version >= k_snapshot_version_v3 ? 24 : 23;
    if (static_cast<std::size_t>(count) * min_entry > r.n)
        return make_error_code(errc::bad_data);
    n.entries.reserve(count);
    detail::flat_set<std::string> keys;
    keys.reserve(count);
    for (std::uint32_t j = 0; j < count; ++j) {
        snapshot_entry e;
        if (!r.str(e.key)) return make_error_code(errc::bad_data);
        // Keys are unique in a map.
        if (!keys.insert(e.key))
            return make_error_code(errc::bad_data);
        if (!r.id(e.last_op))
            return make_error_code(errc::bad_data);
        if (e.last_op.lamport == 0 || e.last_op.actor == 0)
            return make_error_code(errc::bad_data);
        bool removed = false;
        bool has_child = false;
        if (!read_flag(r, removed))
            return make_error_code(errc::bad_data);
        if (!read_flag(r, has_child))
            return make_error_code(errc::bad_data);
        bool husk = false;
        if (version >= k_snapshot_version_v3) {
            if (!read_flag(r, husk))
                return make_error_code(errc::bad_data);
        }
        e.removed = removed;
        e.husk = husk;
        // A husk holds no node: its scalar is the dropped node's
        // kind tag (or null when the kind is not known), never a
        // scalar value — and a scalar entry is never a husk.
        if (husk && has_child)
            return make_error_code(errc::bad_data);
        if (has_child) {
            if (!r.id(e.child))
                return make_error_code(errc::bad_data);
            if (e.child == k_root_id)
                return make_error_code(errc::bad_data);
        } else {
            if (!read_scalar(r, e.scalar))
                return make_error_code(errc::bad_data);
            if (husk) {
                if (e.scalar.tag != payload_tag::null &&
                    is_scalar_tag(e.scalar.tag))
                    return make_error_code(errc::bad_data);
                if (!r.id(e.husk_id))
                    return make_error_code(errc::bad_data);
                if (e.husk_id == k_root_id)
                    return make_error_code(errc::bad_data);
            } else if (!is_scalar_tag(e.scalar.tag)) {
                return make_error_code(errc::bad_data);
            }
        }
        n.entries.push_back(std::move(e));
    }
    return std::error_code{};
}

std::error_code decode_list_elements(reader& r, snapshot_node& n,
                                     std::uint16_t version) {
    std::uint32_t count = 0;
    if (!r.u32(count)) return make_error_code(errc::bad_data);
    // One element is at least 35 bytes in version 1,
    // 51 in version 2 (the tombstone winner is 16 more),
    // 52 in version 3 (the husk flag is 1 more),
    // 84 in version 7 (the position claim is 32 more).
    const std::size_t min_element =
        version >= k_snapshot_version
            ? 84
            : (version >= k_snapshot_version_v3
                   ? 52
                   : (version == k_snapshot_version_v2 ? 51 : 35));
    if (static_cast<std::size_t>(count) * min_element > r.n)
        return make_error_code(errc::bad_data);
    n.elements.reserve(count);
    detail::flat_set<op_id, op_id_hash> element_ids;
    element_ids.reserve(count);
    detail::flat_set<op_id, op_id_hash> claim_stamps;
    claim_stamps.reserve(count);
    for (std::uint32_t j = 0; j < count; ++j) {
        snapshot_element e;
        if (!r.id(e.id)) return make_error_code(errc::bad_data);
        if (!r.id(e.after))
            return make_error_code(errc::bad_data);
        bool tombstoned = false;
        if (!read_flag(r, tombstoned))
            return make_error_code(errc::bad_data);
        // A version 1 snapshot carries no winner: the
        // element's own id is the creation baseline.
        e.removed_by = e.id;
        if (version >= k_snapshot_version_v2) {
            if (!r.id(e.removed_by))
                return make_error_code(errc::bad_data);
            if (e.removed_by.lamport == 0 ||
                e.removed_by.actor == 0)
                return make_error_code(errc::bad_data);
        }
        bool has_child = false;
        if (!read_flag(r, has_child))
            return make_error_code(errc::bad_data);
        bool husk = false;
        if (version >= k_snapshot_version_v3) {
            if (!read_flag(r, husk))
                return make_error_code(errc::bad_data);
        }
        e.tombstoned = tombstoned;
        e.husk = husk;
        // A text element is one character, never a child node: the
        // reader renders it with std::get<std::string>, so a child
        // is a corrupt snapshot, not a state a real doc can be in.
        // A text element is likewise never a husk.
        if (n.kind == node::kind::text && (has_child || husk))
            return make_error_code(errc::bad_data);
        if (husk && has_child)
            return make_error_code(errc::bad_data);
        if (has_child) {
            if (!r.id(e.child))
                return make_error_code(errc::bad_data);
            if (e.child == k_root_id)
                return make_error_code(errc::bad_data);
        } else {
            if (!read_scalar(r, e.scalar))
                return make_error_code(errc::bad_data);
            if (husk) {
                // A husk's scalar is the dropped node's kind tag
                // (or null when the kind is not known), never a
                // scalar value.
                if (e.scalar.tag != payload_tag::null &&
                    is_scalar_tag(e.scalar.tag))
                    return make_error_code(errc::bad_data);
            } else if (auto ec = validate_text_element(n.kind, e); ec) {
                return ec;
            }
        }
        // The position claim (version 7). Older snapshots carry
        // none: the claim defaults to the insert anchor.
        e.claim_stamp = e.id;
        e.claim_anchor = e.after;
        if (version >= k_snapshot_version) {
            if (!r.id(e.claim_stamp) || !r.id(e.claim_anchor))
                return make_error_code(errc::bad_data);
        }
        if (e.id.lamport == 0 || e.id.actor == 0)
            return make_error_code(errc::bad_data);
        if (!element_ids.insert(e.id))
            return make_error_code(errc::bad_data);
        // A claim stamp is an op id (the element's own, or a
        // move's): nonzero, never below the element's id, and
        // unique in the list — two elements cannot win the same
        // move. Text elements never move, so their claim is
        // always the initial one.
        if (e.claim_stamp.lamport == 0 || e.claim_stamp.actor == 0 ||
            e.claim_stamp < e.id)
            return make_error_code(errc::bad_data);
        if (!claim_stamps.insert(e.claim_stamp))
            return make_error_code(errc::bad_data);
        if (n.kind == node::kind::text &&
            (e.claim_stamp != e.id || e.claim_anchor != e.after))
            return make_error_code(errc::bad_data);
        n.elements.push_back(std::move(e));
    }
    // An element's `after` is the head or another element of the
    // same list, with a strictly smaller Lamport (the creator had
    // seen it): the chain is acyclic by construction, and a forged
    // cycle is rejected here, not during the rebuild.
    for (const snapshot_element& e : n.elements) {
        if (e.after != k_root_id &&
            (e.after == e.id || e.after.lamport >= e.id.lamport ||
             !element_ids.contains(e.after)))
            return make_error_code(errc::bad_data);
        // A claim anchor is the head or another element of the
        // same list, created before the claim's stamp (the mover
        // had seen it). Claims may form cycles — concurrent
        // moves do — so unlike `after`, no acyclicity is
        // required; the rebuild breaks cycles deterministically.
        if (e.claim_anchor != k_root_id &&
            (e.claim_anchor.lamport >= e.claim_stamp.lamport ||
             !element_ids.contains(e.claim_anchor)))
            return make_error_code(errc::bad_data);
    }
    return std::error_code{};
}

std::error_code decode_counter_slots(reader& r, snapshot_node& n) {
    std::uint32_t count = 0;
    if (!r.u32(count)) return make_error_code(errc::bad_data);
    // One slot is 24 bytes.
    if (static_cast<std::size_t>(count) * 24 > r.n)
        return make_error_code(errc::bad_data);
    n.slots.reserve(count);
    detail::flat_set<std::uint64_t, u64_hash> slot_actors;
    slot_actors.reserve(count);
    for (std::uint32_t j = 0; j < count; ++j) {
        std::uint64_t actor = 0;
        std::uint64_t lamport = 0;
        std::int64_t total = 0;
        if (!r.u64(actor) || !r.u64(lamport) || !r.i64(total))
            return make_error_code(errc::bad_data);
        if (actor == 0 || lamport == 0)
            return make_error_code(errc::bad_data);
        // One slot per actor.
        if (!slot_actors.insert(actor))
            return make_error_code(errc::bad_data);
        n.slots.emplace_back(actor, std::make_pair(lamport, total));
    }
    return std::error_code{};
}

// Every child id names a decoded node, and a child is always
// created by an op with a strictly higher Lamport than its
// holder's creating op (the creator had seen the holder): a
// child link that violates either is corrupt. A child is held by
// exactly the entry or element that points at it — the child's
// holder link must name that entry or element — so one node can
// never render under two holders.
std::error_code check_child_links(
    const std::vector<snapshot_node>& nodes,
    const detail::flat_set<op_id, op_id_hash>& node_ids) {
    detail::flat_map<op_id, const snapshot_node*, op_id_hash> node_by_id;
    node_by_id.reserve(nodes.size());
    for (const snapshot_node& n : nodes) node_by_id.insert(n.id, &n);
    for (const snapshot_node& n : nodes) {
        const auto check_child = [&](const op_id& child,
                                     const std::string& holder_key,
                                     const op_id& holder_element) {
            const auto* found = node_by_id.find(child);
            if (found == nullptr) return false;
            const snapshot_node* c = *found;
            return child.lamport > n.id.lamport &&
                   node_ids.contains(child) && !c->husk &&
                   c->holder == n.id &&
                   c->holder_key == holder_key &&
                   c->holder_element == holder_element;
        };
        // A husk mark naming a node the snapshot carries must
        // name a husk-flagged node held by exactly this entry or
        // element: the interior and its proof travel together.
        const auto check_husk_ref = [&](const op_id& husk_id,
                                        const std::string& holder_key,
                                        const op_id& holder_element) {
            const auto* found = node_by_id.find(husk_id);
            if (found == nullptr) return true;  // interior not carried
            const snapshot_node* c = *found;
            return c->husk && c->holder == n.id &&
                   c->holder_key == holder_key &&
                   c->holder_element == holder_element;
        };
        if (n.kind == node::kind::map) {
            for (const snapshot_entry& e : n.entries) {
                if (e.child != k_root_id &&
                    !check_child(e.child, e.key, k_root_id))
                    return make_error_code(errc::bad_data);
                if (e.husk &&
                    !check_husk_ref(e.husk_id, e.key, k_root_id))
                    return make_error_code(errc::bad_data);
            }
        } else if (n.kind == node::kind::list ||
                   n.kind == node::kind::text) {
            for (const snapshot_element& e : n.elements) {
                if (e.child != k_root_id &&
                    !check_child(e.child, std::string{}, e.id))
                    return make_error_code(errc::bad_data);
                if (e.husk &&
                    !check_husk_ref(e.id, std::string{}, e.id))
                    return make_error_code(errc::bad_data);
            }
        }
    }
    return std::error_code{};
}

// Every holder link names a decoded node that was created before
// the child, holds it by exactly one of a key (map) or an element
// (list/text), and — for a list holder — names an element of that
// list. The root has no holder. A stale link (the holder no longer
// points back) is legal and is not checked here: the rebuild
// restores it as stored.
std::error_code check_holder_links(
    const std::vector<snapshot_node>& nodes,
    const detail::flat_set<op_id, op_id_hash>& node_ids) {
    // Index the nodes by id for the link checks below.
    detail::flat_map<op_id, const snapshot_node*, op_id_hash> node_by_id;
    node_by_id.reserve(nodes.size());
    for (const snapshot_node& n : nodes) node_by_id.insert(n.id, &n);
    detail::flat_map<op_id,
                     detail::flat_set<op_id, op_id_hash>,
                     op_id_hash>
        elements_by_node;
    for (const snapshot_node& n : nodes) {
        if (n.kind != node::kind::list && n.kind != node::kind::text)
            continue;
        detail::flat_set<op_id, op_id_hash> ids;
        ids.reserve(n.elements.size());
        for (const snapshot_element& e : n.elements) ids.insert(e.id);
        elements_by_node.insert(n.id, std::move(ids));
    }
    for (const snapshot_node& n : nodes) {
        if (n.id == k_root_id) {
            if (n.holder != k_root_id || !n.holder_key.empty() ||
                n.holder_element != k_root_id)
                return make_error_code(errc::bad_data);
            continue;
        }
        // The holder is a decoded node (the root's id is k_root_id,
        // so a node held by the root legitimately names it), created
        // before the child, and not the child itself.
        if (n.holder == n.id || n.holder.lamport >= n.id.lamport ||
            !node_ids.contains(n.holder))
            return make_error_code(errc::bad_data);
        const auto* holder = node_by_id.find(n.holder);
        if (holder == nullptr) return make_error_code(errc::bad_data);
        const bool by_key = (*holder)->kind == node::kind::map;
        const bool by_element =
            (*holder)->kind == node::kind::list ||
            (*holder)->kind == node::kind::text;
        // The holder's kind decides which link holds the node: a
        // map-held node's key may be empty, so key emptiness cannot
        // tell a missing key from an empty one.
        if (!by_key && !by_element)
            return make_error_code(errc::bad_data);
        if (by_key) {
            if (n.holder_element != k_root_id)
                return make_error_code(errc::bad_data);
        } else {
            if (!n.holder_key.empty() ||
                n.holder_element == k_root_id)
                return make_error_code(errc::bad_data);
            const auto* ids = elements_by_node.find(n.holder);
            if (ids == nullptr || !ids->contains(n.holder_element))
                return make_error_code(errc::bad_data);
        }
        // A husk-flagged node is held only by its holder's husk
        // mark: the entry or element must name this node as its
        // husk, or the flag claims an absence nothing proves.
        if (n.husk) {
            bool proved = false;
            if (by_key) {
                for (const snapshot_entry& e : (*holder)->entries)
                    if (e.key == n.holder_key && e.husk &&
                        e.husk_id == n.id && e.child == k_root_id)
                        proved = true;
            } else {
                for (const snapshot_element& e : (*holder)->elements)
                    if (e.id == n.holder_element && e.husk &&
                        e.id == n.id)
                        proved = true;
            }
            if (!proved) return make_error_code(errc::bad_data);
        }
    }
    return std::error_code{};
}

// Every op id in a snapshot is an op the snapshot's frontier
// already covers: node and element ids, holder links, entry
// last_ops, tombstone winners, and counter slot lamports are all
// ids of applied ops, so each must sit at or below the frontier
// for its actor. An id above it contradicts the snapshot's own
// frontier — and a last_op or removed_by above it would freeze
// that key or element forever, since no later op's id can pass it
// (the clock only advances from the frontier).
std::error_code check_id_bounds(
    const std::vector<snapshot_node>& nodes,
    const std::map<std::uint64_t, chain_head>& frontier) {
    const auto within = [&](const op_id& id) {
        if (id == k_root_id) return true;
        const auto fit = frontier.find(id.actor);
        const std::uint64_t bound =
            fit == frontier.end() ? 0 : fit->second.lamport;
        return id.lamport <= bound;
    };
    for (const snapshot_node& n : nodes) {
        if (!within(n.id) || !within(n.holder) ||
            !within(n.holder_element))
            return make_error_code(errc::bad_data);
        if (n.kind == node::kind::map) {
            for (const snapshot_entry& e : n.entries)
                if (!within(e.last_op) || !within(e.child) ||
                    (e.husk && !within(e.husk_id)))
                    return make_error_code(errc::bad_data);
        } else if (n.kind == node::kind::list ||
                   n.kind == node::kind::text) {
            for (const snapshot_element& e : n.elements)
                if (!within(e.id) || !within(e.after) ||
                    !within(e.removed_by) || !within(e.child) ||
                    !within(e.claim_stamp) || !within(e.claim_anchor))
                    return make_error_code(errc::bad_data);
        } else {  // counter
            for (const auto& [actor, slot] : n.slots) {
                const auto fit = frontier.find(actor);
                const std::uint64_t bound =
                    fit == frontier.end() ? 0 : fit->second.lamport;
                if (slot.first > bound)
                    return make_error_code(errc::bad_data);
            }
        }
    }
    return std::error_code{};
}

}  // namespace

std::vector<std::uint8_t> encode_snapshot(const snapshot_data& snap) {
    std::vector<std::uint8_t> out;
    byte_writer w(out);
    w.bytes(k_snapshot_magic, 4);
    w.u16(k_snapshot_version);
    w.u32(static_cast<std::uint32_t>(snap.frontier.size()));
    for (const auto& [actor, head] : snap.frontier) {
        w.u64(actor);
        w.u64(head.lamport);
        w.u64(head.hash);
    }
    w.u32(static_cast<std::uint32_t>(snap.pruned.size()));
    for (const op_id& id : snap.pruned) w.id(id);
    w.u32(static_cast<std::uint32_t>(snap.nodes.size()));
    for (const snapshot_node& n : snap.nodes) {
        w.id(n.id);
        w.u8(static_cast<std::uint8_t>(n.kind));
        w.id(n.holder);
        w.str(n.holder_key);
        w.id(n.holder_element);
        w.u8(n.husk ? 1 : 0);
        switch (n.kind) {
            case node::kind::map:
                encode_map_entries(w, n);
                break;
            case node::kind::list:
            case node::kind::text:
                encode_list_elements(w, n);
                break;
            case node::kind::counter:
                encode_counter_slots(w, n);
                break;
        }
    }
    // Integrity hash over every preceding byte.
    w.u64(w.hash_from(0));
    return out;
}

std::error_code decode_snapshot(const std::uint8_t* data, std::size_t size,
                                snapshot_data& out) {
    out.frontier.clear();
    out.nodes.clear();
    out.pruned.clear();
    if (data == nullptr && size != 0)
        return make_error_code(errc::invalid_argument);
    reader r{data, size};
    std::uint8_t magic[4] = {};
    for (int i = 0; i < 4; ++i)
        if (!r.u8(magic[i])) return make_error_code(errc::bad_data);
    if (std::memcmp(magic, k_snapshot_magic, 4) != 0)
        return make_error_code(errc::bad_data);
    std::uint16_t version = 0;
    if (!r.u16(version) || version == 0 ||
        version > k_snapshot_version)
        return make_error_code(errc::bad_data);
    if (version >= k_snapshot_version_v6) {
        // The last 8 bytes are the integrity hash over every
        // preceding byte. Verify before parsing anything else,
        // then parse within the hashed range so the bounds and
        // trailing-byte checks below see the body only.
        if (size < 8 + 6) return make_error_code(errc::bad_data);
        std::uint64_t stored = 0;
        reader tail{data + size - 8, 8};
        if (!tail.u64(stored) || stored != fnv1a64(data, size - 8))
            return make_error_code(errc::bad_data);
        r.n = size - 8 - 6;
    }
    if (auto ec = decode_frontier(r, out, version); ec) return ec;
    if (version >= k_snapshot_version_v5) {
        std::uint32_t pruned_count = 0;
        if (!r.u32(pruned_count))
            return make_error_code(errc::bad_data);
        // One pruned id is 16 bytes.
        if (static_cast<std::size_t>(pruned_count) * 16 > r.n)
            return make_error_code(errc::bad_data);
        out.pruned.reserve(pruned_count);
        for (std::uint32_t i = 0; i < pruned_count; ++i) {
            op_id id;
            if (!r.id(id)) return make_error_code(errc::bad_data);
            if (id.lamport == 0 || id.actor == 0)
                return make_error_code(errc::bad_data);
            out.pruned.push_back(id);
        }
    }
    std::uint32_t node_count = 0;
    if (!r.u32(node_count)) return make_error_code(errc::bad_data);
    // One node is at least 57 bytes (id + kind + holder + key len +
    // holder element + count).
    if (static_cast<std::size_t>(node_count) * 57 > r.n)
        return make_error_code(errc::bad_data);
    out.nodes.reserve(node_count);
    detail::flat_set<op_id, op_id_hash> node_ids;
    node_ids.reserve(node_count);
    bool have_root = false;
    for (std::uint32_t i = 0; i < node_count; ++i) {
        snapshot_node n;
        if (auto ec = decode_node_header(r, n, have_root, node_ids, version); ec)
            return ec;
        switch (n.kind) {
            case node::kind::map:
                if (auto ec = decode_map_entries(r, n, version); ec)
                    return ec;
                break;
            case node::kind::list:
            case node::kind::text:
                if (auto ec = decode_list_elements(r, n, version); ec)
                    return ec;
                break;
            case node::kind::counter:
                if (auto ec = decode_counter_slots(r, n); ec) return ec;
                break;
        }
        out.nodes.push_back(std::move(n));
    }
    if (r.n != 0) return make_error_code(errc::bad_data);  // trailing bytes
    if (!have_root) return make_error_code(errc::bad_data);
    // Pruned ids name dropped nodes: each sits at or below the
    // frontier (it was dropped against it), none is carried as
    // a node, and none repeats.
    {
        detail::flat_set<op_id, op_id_hash> seen;
        seen.reserve(out.pruned.size());
        for (const op_id& id : out.pruned) {
            const auto fit = out.frontier.find(id.actor);
            const std::uint64_t bound =
                fit == out.frontier.end() ? 0 : fit->second.lamport;
            if (id.lamport > bound || node_ids.contains(id) ||
                seen.contains(id))
                return make_error_code(errc::bad_data);
            seen.insert(id);
        }
    }
    if (auto ec = check_id_bounds(out.nodes, out.frontier); ec) return ec;
    if (auto ec = check_child_links(out.nodes, node_ids); ec) return ec;
    if (auto ec = check_holder_links(out.nodes, node_ids); ec) return ec;
    return std::error_code{};
}

}  // namespace crdt::detail
