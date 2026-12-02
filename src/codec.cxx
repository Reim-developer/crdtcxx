// Binary op-log codec: magic + version + op count, then one record per
// op. All integers little-endian, all reads bounds-checked; any
// truncation, unknown tag, trailing byte, or repeated op id is a clean
// bad_data error. Op ids are unique by construction (one op per
// (lamport, actor)), so a repeated id means a corrupt log.
//
// The hot paths are templated, not switched: the per-kind encoder,
// per-kind decoder, and per-tag payload encoder/decoder are each a
// template specialization, selected through a constexpr table of
// function pointers. That makes the op kind / payload tag a
// compile-time constant inside each handler (no runtime switch, no
// variant visitation — std::get on the payload reads a known index),
// while the dispatch itself stays one indirect call. The writer and
// reader use memcpy fast paths on little-endian hosts
// (if constexpr on std::endian) and byte loops elsewhere.
//
// Layout:
//   magic "CRDT" (4 bytes), version u16 = 3, op_count u32
//   per op: lamport u64, actor u64, prev_lamport u64 (the
//   actor's previous op; 0 for its first; all-ones for a
//   re-saved legacy op with no chain link), prev_hash u64
//   (that op's hash; 0 when there is none), kind u8, then kind
//   fields, then the op's own hash u64 (FNV-1a over the record
//   bytes before it):
//     map_put:     parent id (u64,u64), key (u32 len + bytes), value
//     map_remove:  parent id, key
//     list_insert: parent id, after id, value
//     list_remove: parent id, target id
//     counter_inc: target id, delta i64, total i64
//     text_insert: parent id, after id, value (string run)
//     text_delete: parent id, count u32, count x target id
//     list_restore: parent id, target id, value
//     map_restore: parent id, key, target id, value (tag only)
//   value: tag u8 (0 null, 1 bool, 2 int, 3 double, 4 string, 5 map,
//   6 list, 7 counter, 8 text) + payload (bool u8, int i64, double
//   u64 bits, string u32 len + bytes; containers/counter/text carry
//   no payload).
//
// Wire compatibility: version 2 adds prev_lamport to every op,
// so a version 1 reader rejects a version 2 save with bad_data
// (its version check) instead of misreading it. Version 3 adds
// prev_hash and the op's own hash: the hash chain makes a
// corrupted or forked stream detectable at load time instead
// of silently divergent. This reader accepts version 1 saves
// (ops decode unchained, prev_lamport 0) and version 2 saves
// (prev_hash unknown, decoded as 0; each op's hash is computed
// from its fields so chain checks and duplicate detection work
// the same). Within a version, new op kinds are the extension point —
// a reader rejects any op whose kind byte it does not know
// with a clean bad_data, so a save containing newer kinds
// fails loudly on old readers instead of silently corrupting
// or dropping.

#include "codec_util.hxx"
#include "internal.hxx"

#include "crdtcxx/error.hxx"

#include <bit>
#include <cstring>
#include <limits>
#include <utility>

namespace crdt::detail {
namespace {

constexpr std::uint8_t k_magic[4] = {'C', 'R', 'D', 'T'};
// Version 2 adds each op's prev_lamport (its actor's previous
// op) after the op id. Version 3 adds prev_hash after it and
// the op's own hash at the end of the record. Version 1 logs
// decode with prev_lamport 0 and no chain; version 2 logs
// decode with prev_hash 0 (unknown) and a hash computed from
// the op's fields.
constexpr std::uint16_t k_format_version = 3;

constexpr std::uint8_t k_op_map_put = 0;
constexpr std::uint8_t k_op_map_remove = 1;
constexpr std::uint8_t k_op_list_insert = 2;
constexpr std::uint8_t k_op_list_remove = 3;
constexpr std::uint8_t k_op_counter_inc = 4;
constexpr std::uint8_t k_op_text_insert = 5;
constexpr std::uint8_t k_op_text_delete = 6;
// A grouped op (transaction member): this byte stands where the kind
// byte would be, followed by the group lamport (u64) and the group
// size (u32), then the real kind byte + kind fields. The group actor
// is the op's own actor, so it is not re-encoded. A reader from
// v0.5.0 or earlier rejects kind 7 with bad_data — the whole wire
// break, with no version bump (the format version stays 1) because
// no old reader can mistake a grouped op for a plain one.
constexpr std::uint8_t k_op_grouped = 7;
// Restore kinds (see internal.hxx): their wire bytes start at 8
// because byte 7 is the grouped-op marker. The enum values differ
// (list_restore = 7, map_restore = 8), so the codec translates
// between the wire byte and the enum at the boundary below.
constexpr std::uint8_t k_op_list_restore = 8;
constexpr std::uint8_t k_op_map_restore = 9;

inline op_kind kind_from_wire(std::uint8_t b) {
    if (b == k_op_list_restore) return op_kind::list_restore;
    if (b == k_op_map_restore) return op_kind::map_restore;
    return static_cast<op_kind>(b);
}

// One payload encoder per tag. The tag is a compile-time constant
// inside each handler, so std::get reads a known variant index.
template <payload_tag T>
void encode_payload_typed(byte_writer& w, const payload& p);
template <>
void encode_payload_typed<payload_tag::null>(byte_writer& w, const payload&) {
    w.u8(k_tag_null);
}
template <>
void encode_payload_typed<payload_tag::boolean>(byte_writer& w, const payload& p) {
    w.u8(k_tag_bool);
    w.u8(std::get<bool>(p.scalar) ? 1 : 0);
}
template <>
void encode_payload_typed<payload_tag::integer>(byte_writer& w, const payload& p) {
    w.u8(k_tag_int);
    w.i64(std::get<std::int64_t>(p.scalar));
}
template <>
void encode_payload_typed<payload_tag::real>(byte_writer& w, const payload& p) {
    w.u8(k_tag_double);
    w.f64(std::get<double>(p.scalar));
}
template <>
void encode_payload_typed<payload_tag::string>(byte_writer& w, const payload& p) {
    w.u8(k_tag_string);
    w.str(std::get<std::string>(p.scalar));
}
template <>
void encode_payload_typed<payload_tag::map>(byte_writer& w, const payload&) {
    w.u8(k_tag_map);
}
template <>
void encode_payload_typed<payload_tag::list>(byte_writer& w, const payload&) {
    w.u8(k_tag_list);
}
template <>
void encode_payload_typed<payload_tag::counter>(byte_writer& w, const payload&) {
    w.u8(k_tag_counter);
}
template <>
void encode_payload_typed<payload_tag::text>(byte_writer& w, const payload&) {
    w.u8(k_tag_text);
}

// Table order matches payload_tag (null..text = 0..8).
inline constexpr void (*k_payload_encoders[])(byte_writer&, const payload&) = {
    encode_payload_typed<payload_tag::null>,
    encode_payload_typed<payload_tag::boolean>,
    encode_payload_typed<payload_tag::integer>,
    encode_payload_typed<payload_tag::real>,
    encode_payload_typed<payload_tag::string>,
    encode_payload_typed<payload_tag::map>,
    encode_payload_typed<payload_tag::list>,
    encode_payload_typed<payload_tag::counter>,
    encode_payload_typed<payload_tag::text>,
};

inline void encode_payload(byte_writer& w, const payload& p) {
    k_payload_encoders[static_cast<std::size_t>(p.tag)](w, p);
}

// One op encoder per kind, selected through a constexpr table.
template <op_kind K>
void encode_op_typed(byte_writer& w, const op& o);
template <>
void encode_op_typed<op_kind::map_put>(byte_writer& w, const op& o) {
    w.u8(k_op_map_put);
    w.id(o.parent);
    w.str(o.key);
    encode_payload(w, o.data);
}
template <>
void encode_op_typed<op_kind::map_remove>(byte_writer& w, const op& o) {
    w.u8(k_op_map_remove);
    w.id(o.parent);
    w.str(o.key);
}
template <>
void encode_op_typed<op_kind::list_insert>(byte_writer& w, const op& o) {
    w.u8(k_op_list_insert);
    w.id(o.parent);
    w.id(o.after);
    encode_payload(w, o.data);
}
template <>
void encode_op_typed<op_kind::list_remove>(byte_writer& w, const op& o) {
    w.u8(k_op_list_remove);
    w.id(o.parent);
    w.id(o.target);
}
template <>
void encode_op_typed<op_kind::counter_inc>(byte_writer& w, const op& o) {
    w.u8(k_op_counter_inc);
    w.id(o.target);
    w.i64(o.delta);
    w.i64(o.total);
}
template <>
void encode_op_typed<op_kind::text_insert>(byte_writer& w, const op& o) {
    w.u8(k_op_text_insert);
    w.id(o.parent);
    w.id(o.after);
    encode_payload(w, o.data);
}
template <>
void encode_op_typed<op_kind::text_delete>(byte_writer& w, const op& o) {
    w.u8(k_op_text_delete);
    w.id(o.parent);
    const std::uint32_t count =
        o.targets == nullptr
            ? 0
            : static_cast<std::uint32_t>(o.targets->size());
    w.u32(count);
    if (o.targets != nullptr)
        for (const op_id& id : *o.targets) w.id(id);
}
template <>
void encode_op_typed<op_kind::list_restore>(byte_writer& w, const op& o) {
    w.u8(k_op_list_restore);
    w.id(o.parent);
    w.id(o.target);
    encode_payload(w, o.data);
}
template <>
void encode_op_typed<op_kind::map_restore>(byte_writer& w, const op& o) {
    w.u8(k_op_map_restore);
    w.id(o.parent);
    w.str(o.key);
    w.id(o.target);
    encode_payload(w, o.data);
}

// Table order matches op_kind (map_put..map_restore = 0..8).
inline constexpr void (*k_op_encoders[])(byte_writer&, const op&) = {
    encode_op_typed<op_kind::map_put>,
    encode_op_typed<op_kind::map_remove>,
    encode_op_typed<op_kind::list_insert>,
    encode_op_typed<op_kind::list_remove>,
    encode_op_typed<op_kind::counter_inc>,
    encode_op_typed<op_kind::text_insert>,
    encode_op_typed<op_kind::text_delete>,
    encode_op_typed<op_kind::list_restore>,
    encode_op_typed<op_kind::map_restore>,
};

// Predecessor-Lamport sentinel for an unchained legacy op (one
// decoded from a version 1 log, which carries no chain link).
// Re-saving such an op as a chained first op (predecessor 0)
// would subject it to the chain-head rule on reload, and a
// legacy op that applied out of Lamport order (its dependency
// arrived later) would then be dropped as a fork — the save
// would not round-trip. The sentinel keeps it unchained: it
// applies in dependency order, exactly as it did from the
// version 1 bytes.
inline constexpr std::uint64_t k_prev_unchained =
    (std::numeric_limits<std::uint64_t>::max)();

// One op record without its trailing hash: id, chain link,
// group marker when grouped, then the kind fields.
inline void write_op_record(byte_writer& w, const op& o) {
    w.u64(o.id.lamport);
    w.u64(o.id.actor);
    w.u64(o.chained ? o.prev_lamport : k_prev_unchained);
    w.u64(o.prev_hash);
    if (o.group_lamport != 0) {
        // Grouped op: the marker, the group lamport, and the group
        // size go before the real kind byte. 13 bytes per member.
        w.u8(k_op_grouped);
        w.u64(o.group_lamport);
        w.u32(o.group_size);
    }
    k_op_encoders[static_cast<std::size_t>(o.kind)](w, o);
}

inline void encode_op(byte_writer& w, const op& o) {
    const std::size_t start = w.mark();
    write_op_record(w, o);
    w.u64(w.hash_from(start));
}

template <std::uint8_t T>
bool decode_payload_typed(reader& r, payload& out);
template <>
bool decode_payload_typed<k_tag_null>(reader&, payload& out) {
    out.tag = payload_tag::null;
    return true;
}
template <>
bool decode_payload_typed<k_tag_bool>(reader& r, payload& out) {
    std::uint8_t b = 0;
    if (!r.u8(b) || b > 1) return false;
    out.tag = payload_tag::boolean;
    out.scalar = b != 0;
    return true;
}
template <>
bool decode_payload_typed<k_tag_int>(reader& r, payload& out) {
    std::int64_t v = 0;
    if (!r.i64(v)) return false;
    out.tag = payload_tag::integer;
    out.scalar = v;
    return true;
}
template <>
bool decode_payload_typed<k_tag_double>(reader& r, payload& out) {
    double v = 0;
    if (!r.f64(v)) return false;
    out.tag = payload_tag::real;
    out.scalar = v;
    return true;
}
template <>
bool decode_payload_typed<k_tag_string>(reader& r, payload& out) {
    std::string s;
    if (!r.str(s)) return false;
    out.tag = payload_tag::string;
    out.scalar = std::move(s);
    return true;
}
template <>
bool decode_payload_typed<k_tag_map>(reader&, payload& out) {
    out.tag = payload_tag::map;
    return true;
}
template <>
bool decode_payload_typed<k_tag_list>(reader&, payload& out) {
    out.tag = payload_tag::list;
    return true;
}
template <>
bool decode_payload_typed<k_tag_counter>(reader&, payload& out) {
    out.tag = payload_tag::counter;
    return true;
}
template <>
bool decode_payload_typed<k_tag_text>(reader&, payload& out) {
    out.tag = payload_tag::text;
    return true;
}

// Table order matches the wire tag (null..text = 0..8).
inline constexpr bool (*k_payload_decoders[])(reader&, payload&) = {
    decode_payload_typed<k_tag_null>,   decode_payload_typed<k_tag_bool>,
    decode_payload_typed<k_tag_int>,    decode_payload_typed<k_tag_double>,
    decode_payload_typed<k_tag_string>, decode_payload_typed<k_tag_map>,
    decode_payload_typed<k_tag_list>,   decode_payload_typed<k_tag_counter>,
    decode_payload_typed<k_tag_text>,
};

bool read_payload(reader& r, payload& out) {
    std::uint8_t tag = 0;
    if (!r.u8(tag) || tag > k_tag_text) return false;
    return k_payload_decoders[tag](r, out);
}

// One op decoder per kind, selected through a constexpr table.
template <op_kind K>
bool decode_op_typed(reader& r, op& o);
template <>
bool decode_op_typed<op_kind::map_put>(reader& r, op& o) {
    return r.id(o.parent) && r.str(o.key) && read_payload(r, o.data);
}
template <>
bool decode_op_typed<op_kind::map_remove>(reader& r, op& o) {
    return r.id(o.parent) && r.str(o.key);
}
template <>
bool decode_op_typed<op_kind::list_insert>(reader& r, op& o) {
    return r.id(o.parent) && r.id(o.after) && read_payload(r, o.data);
}
template <>
bool decode_op_typed<op_kind::list_remove>(reader& r, op& o) {
    return r.id(o.parent) && r.id(o.target);
}
template <>
bool decode_op_typed<op_kind::counter_inc>(reader& r, op& o) {
    return r.id(o.target) && r.i64(o.delta) && r.i64(o.total);
}
template <>
bool decode_op_typed<op_kind::text_insert>(reader& r, op& o) {
    return r.id(o.parent) && r.id(o.after) && read_payload(r, o.data);
}
template <>
bool decode_op_typed<op_kind::text_delete>(reader& r, op& o) {
    if (!r.id(o.parent)) return false;
    std::uint32_t count = 0;
    if (!r.u32(count)) return false;
    // A delete with no targets is meaningless (the API never emits
    // one), and the count is bounded by the remaining input: each
    // target is 16 bytes, so a larger count cannot be real. This
    // also bounds the allocation below by the input size.
    if (count == 0 || static_cast<std::size_t>(count) * 16 > r.n)
        return false;
    auto targets = std::make_unique<std::vector<op_id>>();
    targets->reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        op_id id;
        if (!r.id(id)) return false;
        targets->push_back(id);
    }
    o.targets = std::move(targets);
    return true;
}
template <>
bool decode_op_typed<op_kind::list_restore>(reader& r, op& o) {
    return r.id(o.parent) && r.id(o.target) && read_payload(r, o.data);
}
template <>
bool decode_op_typed<op_kind::map_restore>(reader& r, op& o) {
    return r.id(o.parent) && r.str(o.key) && r.id(o.target) &&
           read_payload(r, o.data);
}

// Table order matches op_kind (map_put..map_restore = 0..8).
inline constexpr bool (*k_op_decoders[])(reader&, op&) = {
    decode_op_typed<op_kind::map_put>,
    decode_op_typed<op_kind::map_remove>,
    decode_op_typed<op_kind::list_insert>,
    decode_op_typed<op_kind::list_remove>,
    decode_op_typed<op_kind::counter_inc>,
    decode_op_typed<op_kind::text_insert>,
    decode_op_typed<op_kind::text_delete>,
    decode_op_typed<op_kind::list_restore>,
    decode_op_typed<op_kind::map_restore>,
};

}  // namespace

std::uint64_t compute_op_hash(const op& o) {
    std::vector<std::uint8_t> buf;
    buf.reserve(64);
    byte_writer w(buf);
    write_op_record(w, o);
    return w.hash_from(0);
}

std::vector<std::uint8_t> encode_ops(const std::vector<op>& ops) {
    std::vector<std::uint8_t> out;
    out.reserve(10 + ops.size() * 40);  // ~40 bytes per op, observed
    byte_writer w(out);
    w.bytes(k_magic, 4);
    w.u16(k_format_version);
    w.u32(static_cast<std::uint32_t>(ops.size()));
    for (const op& o : ops) encode_op(w, o);
    return out;
}

void stream_encoder::begin(std::uint32_t expected_ops) {
    out.clear();
    count = 0;
    out.reserve(10 + static_cast<std::size_t>(expected_ops) * 40);
    byte_writer w(out);
    w.bytes(k_magic, 4);
    w.u16(k_format_version);
    w.u32(0);  // placeholder: patched by finish()
}

void stream_encoder::push(const op& o) {
    byte_writer w(out);
    encode_op(w, o);
    ++count;
}

std::vector<std::uint8_t> stream_encoder::finish() {
    // The op count sits at offset 6 (4 magic + 2 version), little-endian.
    const std::uint32_t c = count;
    if constexpr (std::endian::native == std::endian::little) {
        std::memcpy(out.data() + 6, &c, sizeof(c));
    } else {
        out[6] = static_cast<std::uint8_t>(c & 0xFF);
        out[7] = static_cast<std::uint8_t>((c >> 8) & 0xFF);
        out[8] = static_cast<std::uint8_t>((c >> 16) & 0xFF);
        out[9] = static_cast<std::uint8_t>((c >> 24) & 0xFF);
    }
    return std::move(out);
}

std::error_code decode_ops(const std::uint8_t* data, std::size_t size,
                           std::vector<op>& out) {
    out.clear();
    if (data == nullptr && size != 0)
        return make_error_code(errc::invalid_argument);
    reader r{data, size};
    std::uint8_t magic[4] = {};
    for (int i = 0; i < 4; ++i)
        if (!r.u8(magic[i])) return make_error_code(errc::bad_data);
    if (std::memcmp(magic, k_magic, 4) != 0)
        return make_error_code(errc::bad_data);
    std::uint16_t version = 0;
    if (!r.u16(version) || version == 0 || version > k_format_version)
        return make_error_code(errc::bad_data);
    std::uint32_t count = 0;
    if (!r.u32(count)) return make_error_code(errc::bad_data);
    // Every op is at least 17 bytes in version 1 (id + kind), 25
    // in version 2 (prev_lamport), 41 in version 3 (prev_hash and
    // the record hash); a larger count cannot be real. This also
    // bounds the reserve below by the input size.
    const std::size_t min_record = version >= 3 ? 41 : (version == 2 ? 25 : 17);
    if (static_cast<std::size_t>(count) * min_record > r.n)
        return make_error_code(errc::bad_data);
    out.reserve(count);
    // Op ids are unique in a valid log. A repeated id is corrupt input:
    // without this check, two different ops sharing an id would confuse
    // load()'s duplicate/pending bookkeeping and break idempotency (the
    // same bytes would apply a different number of ops on a second load).
    // A flat set: decode inserts one id per op, and the unordered
    // set's per-op node malloc showed up on the load path. The set
    // is local to this call and discarded with the frame.
    detail::flat_set<op_id, op_id_hash> seen;
    seen.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        op o;
        const std::uint8_t* record_start = r.p;
        if (!r.u64(o.id.lamport) || !r.u64(o.id.actor))
            return make_error_code(errc::bad_data);
        if (o.id.lamport == 0 || o.id.actor == 0)
            return make_error_code(errc::bad_data);
        if (!seen.insert(o.id))
            return make_error_code(errc::bad_data);
        if (version >= 2) {
            if (!r.u64(o.prev_lamport))
                return make_error_code(errc::bad_data);
            if (version >= 3 && o.prev_lamport == k_prev_unchained) {
                // A re-saved legacy op: no chain link (see
                // write_op_record).
                o.chained = false;
                o.prev_lamport = 0;
            } else if (o.prev_lamport >= o.id.lamport) {
                // The predecessor is an earlier op of the same
                // actor: its lamport is strictly below this op's.
                return make_error_code(errc::bad_data);
            }
        } else {
            o.chained = false;
        }
        if (version >= 3) {
            if (!r.u64(o.prev_hash))
                return make_error_code(errc::bad_data);
            // No predecessor, no predecessor hash.
            if (o.prev_lamport == 0 && o.prev_hash != 0)
                return make_error_code(errc::bad_data);
        }
        std::uint8_t kind = 0;
        if (!r.u8(kind) || kind > k_op_map_restore)
            return make_error_code(errc::bad_data);
        if (kind == k_op_grouped) {
            // Grouped op: group lamport + group size, then the real
            // kind byte. The group actor is the op's own actor.
            std::uint64_t group_lamport = 0;
            std::uint32_t group_size = 0;
            if (!r.u64(group_lamport) || !r.u32(group_size))
                return make_error_code(errc::bad_data);
            // A group has at least two members, and the group id is
            // the first member's op id, so the group lamport is <=
            // this op's lamport. The member index is NOT bounded by
            // the size: a text_insert member reserves one lamport
            // per character, so a later member's lamport can sit far
            // above the group lamport (a 5-char insert makes the
            // next member's lamport jump by 5). The index is not
            // needed anywhere — member order is lamport order, and
            // completeness is held == size — so it is neither stored
            // nor validated. Anything else is corrupt. The real
            // kind byte is never the marker again (no nesting).
            if (group_lamport == 0 || group_size < 2 ||
                group_lamport > o.id.lamport)
                return make_error_code(errc::bad_data);
            o.group_lamport = group_lamport;
            o.group_size = group_size;
            if (!r.u8(kind) || kind > k_op_map_restore ||
                kind == k_op_grouped)
                return make_error_code(errc::bad_data);
        }
        o.kind = kind_from_wire(kind);
        if (!k_op_decoders[static_cast<std::size_t>(o.kind)](r, o))
            return make_error_code(errc::bad_data);
        if (version >= 3) {
            // The record hash covers every record byte before it:
            // any flipped byte in the id, chain link, or payload
            // fails here instead of applying as a different op.
            const std::uint8_t* hash_at = r.p;
            if (!r.u64(o.hash)) return make_error_code(errc::bad_data);
            if (fnv1a64(record_start,
                        static_cast<std::size_t>(hash_at - record_start)) !=
                o.hash)
                return make_error_code(errc::bad_data);
        } else {
            o.hash = compute_op_hash(o);
        }
        out.push_back(std::move(o));
    }
    if (r.n != 0) return make_error_code(errc::bad_data);  // trailing bytes
    return std::error_code{};
}

}  // namespace crdt::detail
