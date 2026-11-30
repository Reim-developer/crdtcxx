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
//   magic "CRDT" (4 bytes), version u16 = 1, op_count u32
//   per op: lamport u64, actor u64, kind u8, then kind fields:
//     map_put:     parent id (u64,u64), key (u32 len + bytes), value
//     map_remove:  parent id, key
//     list_insert: parent id, after id, value
//     list_remove: parent id, target id
//     counter_inc: target id, delta i64, total i64
//     text_insert: parent id, after id, value (string run)
//     text_delete: parent id, count u32, count x target id
//   value: tag u8 (0 null, 1 bool, 2 int, 3 double, 4 string, 5 map,
//   6 list, 7 counter, 8 text) + payload (bool u8, int i64, double
//   u64 bits, string u32 len + bytes; containers/counter/text carry
//   no payload).
//
// Wire compatibility: the version stays 1. The new kinds are the
// extension point — a v0.4.0 reader rejects any op whose kind byte
// it does not know (kind > 4) with a clean bad_data, so a save that
// contains text ops fails loudly on old readers instead of silently
// corrupting or dropping. A save with no text ops is byte-identical
// to what v0.4.0 would have written and loads on old readers.

#include "internal.hxx"

#include "crdtcxx/error.hxx"

#include <bit>
#include <cstring>
#include <utility>

namespace crdt::detail {
namespace {

constexpr std::uint8_t k_magic[4] = {'C', 'R', 'D', 'T'};
constexpr std::uint16_t k_format_version = 1;

// Snapshot format (see internal.hxx snapshot_data): its own magic so
// an op-log reader and a snapshot reader can never mistake each
// other's bytes.
constexpr std::uint8_t k_snapshot_magic[4] = {'C', 'R', 'D', 'S'};
constexpr std::uint16_t k_snapshot_version = 1;

constexpr std::uint8_t k_tag_null = 0;
constexpr std::uint8_t k_tag_bool = 1;
constexpr std::uint8_t k_tag_int = 2;
constexpr std::uint8_t k_tag_double = 3;
constexpr std::uint8_t k_tag_string = 4;
constexpr std::uint8_t k_tag_map = 5;
constexpr std::uint8_t k_tag_list = 6;
constexpr std::uint8_t k_tag_counter = 7;
constexpr std::uint8_t k_tag_text = 8;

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

// Appends to a byte vector. Integers go out little-endian: on a
// little-endian host that is one memcpy of the native value; on a
// big-endian host the bytes are emitted in reverse order.
struct byte_writer {
    explicit byte_writer(std::vector<std::uint8_t>& v) : out(&v) {}

    void u8(std::uint8_t v) { out->push_back(v); }
    void u16(std::uint16_t v) { append_le(&v, 2); }
    void u32(std::uint32_t v) { append_le(&v, 4); }
    void u64(std::uint64_t v) { append_le(&v, 8); }
    void i64(std::int64_t v) {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        u64(bits);
    }
    void f64(double v) {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        u64(bits);
    }
    void id(const op_id& v) {
        u64(v.lamport);
        u64(v.actor);
    }
    void bytes(const void* p, std::size_t n) {
        const auto* c = static_cast<const std::uint8_t*>(p);
        out->insert(out->end(), c, c + n);
    }
    void str(const std::string& s) {
        u32(static_cast<std::uint32_t>(s.size()));
        bytes(s.data(), s.size());
    }

private:
    void append_le(const void* p, std::size_t n) {
        if constexpr (std::endian::native == std::endian::little) {
            bytes(p, n);
        } else {
            const auto* c = static_cast<const std::uint8_t*>(p);
            for (std::size_t i = n; i-- > 0;) out->push_back(c[i]);
        }
    }

    std::vector<std::uint8_t>* out;
};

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

// Table order matches op_kind (map_put..text_delete = 0..6).
inline constexpr void (*k_op_encoders[])(byte_writer&, const op&) = {
    encode_op_typed<op_kind::map_put>,
    encode_op_typed<op_kind::map_remove>,
    encode_op_typed<op_kind::list_insert>,
    encode_op_typed<op_kind::list_remove>,
    encode_op_typed<op_kind::counter_inc>,
    encode_op_typed<op_kind::text_insert>,
    encode_op_typed<op_kind::text_delete>,
};

inline void encode_op(byte_writer& w, const op& o) {
    w.u64(o.id.lamport);
    w.u64(o.id.actor);
    if (o.group_lamport != 0) {
        // Grouped op: the marker, the group lamport, and the group
        // size go before the real kind byte. 13 bytes per member.
        w.u8(k_op_grouped);
        w.u64(o.group_lamport);
        w.u32(o.group_size);
    }
    k_op_encoders[static_cast<std::size_t>(o.kind)](w, o);
}

struct reader;  // defined below; read_payload needs the name first
bool read_payload(reader& r, payload& out);  // defined below, after reader

struct reader {
    const std::uint8_t* p = nullptr;
    std::size_t n = 0;

    bool u8(std::uint8_t& v) {
        if (n < 1) return false;
        v = *p++;
        --n;
        return true;
    }
    bool u16(std::uint16_t& v) {
        if (n < 2) return false;
        if constexpr (std::endian::native == std::endian::little) {
            std::memcpy(&v, p, 2);
        } else {
            v = static_cast<std::uint16_t>(p[0] | (p[1] << 8));
        }
        p += 2;
        n -= 2;
        return true;
    }
    bool u32(std::uint32_t& v) {
        if (n < 4) return false;
        if constexpr (std::endian::native == std::endian::little) {
            std::memcpy(&v, p, 4);
        } else {
            v = 0;
            for (int i = 0; i < 4; ++i)
                v |= static_cast<std::uint32_t>(p[i]) << (8 * i);
        }
        p += 4;
        n -= 4;
        return true;
    }
    bool u64(std::uint64_t& v) {
        if (n < 8) return false;
        if constexpr (std::endian::native == std::endian::little) {
            std::memcpy(&v, p, 8);
        } else {
            v = 0;
            for (int i = 0; i < 8; ++i)
                v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
        }
        p += 8;
        n -= 8;
        return true;
    }
    bool i64(std::int64_t& v) {
        std::uint64_t b = 0;
        if (!u64(b)) return false;
        std::memcpy(&v, &b, sizeof(v));
        return true;
    }
    bool f64(double& v) {
        std::uint64_t b = 0;
        if (!u64(b)) return false;
        std::memcpy(&v, &b, sizeof(v));
        return true;
    }
    bool id(op_id& v) { return u64(v.lamport) && u64(v.actor); }
    bool str(std::string& s) {
        std::uint32_t len = 0;
        if (!u32(len)) return false;
        if (n < len) return false;
        s.assign(reinterpret_cast<const char*>(p), len);
        p += len;
        n -= len;
        return true;
    }
    bool payload(payload& out) { return read_payload(*this, out); }
};

// One payload decoder per tag.
template <std::uint8_t Tag>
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
    return r.id(o.parent) && r.str(o.key) && r.payload(o.data);
}
template <>
bool decode_op_typed<op_kind::map_remove>(reader& r, op& o) {
    return r.id(o.parent) && r.str(o.key);
}
template <>
bool decode_op_typed<op_kind::list_insert>(reader& r, op& o) {
    return r.id(o.parent) && r.id(o.after) && r.payload(o.data);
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
    return r.id(o.parent) && r.id(o.after) && r.payload(o.data);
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

// Table order matches op_kind (map_put..text_delete = 0..6).
inline constexpr bool (*k_op_decoders[])(reader&, op&) = {
    decode_op_typed<op_kind::map_put>,
    decode_op_typed<op_kind::map_remove>,
    decode_op_typed<op_kind::list_insert>,
    decode_op_typed<op_kind::list_remove>,
    decode_op_typed<op_kind::counter_inc>,
    decode_op_typed<op_kind::text_insert>,
    decode_op_typed<op_kind::text_delete>,
};

}  // namespace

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
    if (!r.u16(version) || version != k_format_version)
        return make_error_code(errc::bad_data);
    std::uint32_t count = 0;
    if (!r.u32(count)) return make_error_code(errc::bad_data);
    // Every op is at least 17 bytes (id + kind); a larger count cannot
    // be real. This also bounds the reserve below by the input size.
    if (static_cast<std::size_t>(count) * 17 > r.n)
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
        if (!r.u64(o.id.lamport) || !r.u64(o.id.actor))
            return make_error_code(errc::bad_data);
        if (o.id.lamport == 0 || o.id.actor == 0)
            return make_error_code(errc::bad_data);
        if (!seen.insert(o.id))
            return make_error_code(errc::bad_data);
        std::uint8_t kind = 0;
        if (!r.u8(kind) || kind > k_op_grouped)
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
            // nor validated. Anything else is corrupt.
            if (group_lamport == 0 || group_size < 2 ||
                group_lamport > o.id.lamport)
                return make_error_code(errc::bad_data);
            o.group_lamport = group_lamport;
            o.group_size = group_size;
            if (!r.u8(kind) || kind > k_op_text_delete)
                return make_error_code(errc::bad_data);
        }
        o.kind = static_cast<op_kind>(kind);
        if (!k_op_decoders[kind](r, o)) return make_error_code(errc::bad_data);
        out.push_back(std::move(o));
    }
    if (r.n != 0) return make_error_code(errc::bad_data);  // trailing bytes
    return std::error_code{};
}

std::vector<std::uint8_t> encode_snapshot(const snapshot_data& snap) {
    std::vector<std::uint8_t> out;
    byte_writer w(out);
    w.bytes(k_snapshot_magic, 4);
    w.u16(k_snapshot_version);
    w.u32(static_cast<std::uint32_t>(snap.frontier.size()));
    for (const auto& [actor, lamport] : snap.frontier) {
        w.u64(actor);
        w.u64(lamport);
    }
    w.u32(static_cast<std::uint32_t>(snap.nodes.size()));
    for (const snapshot_node& n : snap.nodes) {
        w.id(n.id);
        w.u8(static_cast<std::uint8_t>(n.kind));
        w.id(n.holder);
        w.str(n.holder_key);
        w.id(n.holder_element);
        switch (n.kind) {
            case node::kind::map: {
                w.u32(static_cast<std::uint32_t>(n.entries.size()));
                for (const snapshot_entry& e : n.entries) {
                    w.str(e.key);
                    w.id(e.last_op);
                    w.u8(e.removed ? 1 : 0);
                    if (e.child != k_root_id) {
                        w.u8(1);
                        w.id(e.child);
                    } else {
                        w.u8(0);
                        encode_payload(w, e.scalar);
                    }
                }
                break;
            }
            case node::kind::list:
            case node::kind::text: {
                w.u32(static_cast<std::uint32_t>(n.elements.size()));
                for (const snapshot_element& e : n.elements) {
                    w.id(e.id);
                    w.id(e.after);
                    w.u8(e.tombstoned ? 1 : 0);
                    if (e.child != k_root_id) {
                        w.u8(1);
                        w.id(e.child);
                    } else {
                        w.u8(0);
                        encode_payload(w, e.scalar);
                    }
                }
                break;
            }
            case node::kind::counter: {
                w.u32(static_cast<std::uint32_t>(n.slots.size()));
                for (const auto& [actor, slot] : n.slots) {
                    w.u64(actor);
                    w.u64(slot.first);
                    w.i64(slot.second);
                }
                break;
            }
        }
    }
    return out;
}

std::error_code decode_snapshot(const std::uint8_t* data, std::size_t size,
                                snapshot_data& out) {
    out.frontier.clear();
    out.nodes.clear();
    if (data == nullptr && size != 0)
        return make_error_code(errc::invalid_argument);
    reader r{data, size};
    std::uint8_t magic[4] = {};
    for (int i = 0; i < 4; ++i)
        if (!r.u8(magic[i])) return make_error_code(errc::bad_data);
    if (std::memcmp(magic, k_snapshot_magic, 4) != 0)
        return make_error_code(errc::bad_data);
    std::uint16_t version = 0;
    if (!r.u16(version) || version != k_snapshot_version)
        return make_error_code(errc::bad_data);
    std::uint32_t frontier_count = 0;
    if (!r.u32(frontier_count)) return make_error_code(errc::bad_data);
    // One frontier entry is 16 bytes; a larger count cannot be real.
    if (static_cast<std::size_t>(frontier_count) * 16 > r.n)
        return make_error_code(errc::bad_data);
    for (std::uint32_t i = 0; i < frontier_count; ++i) {
        std::uint64_t actor = 0;
        std::uint64_t lamport = 0;
        if (!r.u64(actor) || !r.u64(lamport))
            return make_error_code(errc::bad_data);
        if (actor == 0) return make_error_code(errc::bad_data);
        // A zero lamport means "nothing seen": it carries no
        // information, so it is dropped, not stored.
        if (lamport == 0) continue;
        if (!out.frontier.emplace(actor, lamport).second)
            return make_error_code(errc::bad_data);  // repeated actor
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
        if (!r.id(n.id)) return make_error_code(errc::bad_data);
        std::uint8_t kind = 0;
        if (!r.u8(kind) || kind > 3) return make_error_code(errc::bad_data);
        n.kind = static_cast<node::kind>(kind);
        if (!r.id(n.holder) || !r.str(n.holder_key) ||
            !r.id(n.holder_element))
            return make_error_code(errc::bad_data);
        if (n.id == k_root_id) {
            if (n.kind != node::kind::map || have_root)
                return make_error_code(errc::bad_data);
            have_root = true;
        } else if (n.id.lamport == 0 || n.id.actor == 0) {
            return make_error_code(errc::bad_data);
        }
        if (!node_ids.insert(n.id))
            return make_error_code(errc::bad_data);  // repeated node id
        switch (n.kind) {
            case node::kind::map: {
                std::uint32_t count = 0;
                if (!r.u32(count)) return make_error_code(errc::bad_data);
                // One entry is at least 23 bytes.
                if (static_cast<std::size_t>(count) * 23 > r.n)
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
                    std::uint8_t removed = 0;
                    std::uint8_t has_child = 0;
                    if (!r.u8(removed) || removed > 1)
                        return make_error_code(errc::bad_data);
                    if (!r.u8(has_child) || has_child > 1)
                        return make_error_code(errc::bad_data);
                    e.removed = removed != 0;
                    if (has_child != 0) {
                        if (!r.id(e.child))
                            return make_error_code(errc::bad_data);
                        if (e.child == k_root_id)
                            return make_error_code(errc::bad_data);
                    } else {
                        if (!r.payload(e.scalar))
                            return make_error_code(errc::bad_data);
                    }
                    n.entries.push_back(std::move(e));
                }
                break;
            }
            case node::kind::list:
            case node::kind::text: {
                std::uint32_t count = 0;
                if (!r.u32(count)) return make_error_code(errc::bad_data);
                // One element is at least 35 bytes.
                if (static_cast<std::size_t>(count) * 35 > r.n)
                    return make_error_code(errc::bad_data);
                n.elements.reserve(count);
                detail::flat_set<op_id, op_id_hash> element_ids;
                element_ids.reserve(count);
                for (std::uint32_t j = 0; j < count; ++j) {
                    snapshot_element e;
                    if (!r.id(e.id)) return make_error_code(errc::bad_data);
                    if (!r.id(e.after))
                        return make_error_code(errc::bad_data);
                    std::uint8_t tombstoned = 0;
                    std::uint8_t has_child = 0;
                    if (!r.u8(tombstoned) || tombstoned > 1)
                        return make_error_code(errc::bad_data);
                    if (!r.u8(has_child) || has_child > 1)
                        return make_error_code(errc::bad_data);
                    e.tombstoned = tombstoned != 0;
                    if (has_child != 0) {
                        if (!r.id(e.child))
                            return make_error_code(errc::bad_data);
                        if (e.child == k_root_id)
                            return make_error_code(errc::bad_data);
                    } else {
                        if (!r.payload(e.scalar))
                            return make_error_code(errc::bad_data);
                    }
                    if (e.id.lamport == 0 || e.id.actor == 0)
                        return make_error_code(errc::bad_data);
                    if (!element_ids.insert(e.id))
                        return make_error_code(errc::bad_data);
                    n.elements.push_back(std::move(e));
                }
                // An element's `after` is the head or another
                // element of the same list, with a strictly smaller
                // Lamport (the creator had seen it): the chain is
                // acyclic by construction, and a forged cycle is
                // rejected here, not during the rebuild.
                for (const snapshot_element& e : n.elements) {
                    if (e.after == k_root_id) continue;
                    if (e.after == e.id ||
                        e.after.lamport >= e.id.lamport ||
                        !element_ids.contains(e.after))
                        return make_error_code(errc::bad_data);
                }
                break;
            }
            case node::kind::counter: {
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
                    n.slots.emplace_back(
                        actor, std::make_pair(lamport, total));
                }
                break;
            }
        }
        out.nodes.push_back(std::move(n));
    }
    if (r.n != 0) return make_error_code(errc::bad_data);  // trailing bytes
    if (!have_root) return make_error_code(errc::bad_data);
    // Index the nodes by id for the link checks below.
    detail::flat_map<op_id, const snapshot_node*, op_id_hash> node_by_id;
    node_by_id.reserve(out.nodes.size());
    for (const snapshot_node& n : out.nodes) node_by_id.insert(n.id, &n);
    // Every child id names a decoded node, and a child is always
    // created by an op with a strictly higher Lamport than its
    // holder's creating op (the creator had seen the holder): a
    // child link that violates either is corrupt.
    for (const snapshot_node& n : out.nodes) {
        const auto check_child = [&](const op_id& child) {
            return child.lamport > n.id.lamport &&
                   node_ids.contains(child);
        };
        if (n.kind == node::kind::map) {
            for (const snapshot_entry& e : n.entries)
                if (e.child != k_root_id && !check_child(e.child))
                    return make_error_code(errc::bad_data);
        } else if (n.kind == node::kind::list ||
                   n.kind == node::kind::text) {
            for (const snapshot_element& e : n.elements)
                if (e.child != k_root_id && !check_child(e.child))
                    return make_error_code(errc::bad_data);
        }
    }
    // Every holder link names a decoded node that was created
    // before the child, holds it by exactly one of a key (map) or
    // an element (list/text), and — for a list holder — names an
    // element of that list. The root has no holder. A stale link
    // (the holder no longer points back) is legal and is not
    // checked here: the rebuild restores it as stored.
    detail::flat_map<op_id,
                     detail::flat_set<op_id, op_id_hash>,
                     op_id_hash>
        elements_by_node;
    for (const snapshot_node& n : out.nodes) {
        if (n.kind != node::kind::list && n.kind != node::kind::text)
            continue;
        detail::flat_set<op_id, op_id_hash> ids;
        ids.reserve(n.elements.size());
        for (const snapshot_element& e : n.elements) ids.insert(e.id);
        elements_by_node.insert(n.id, std::move(ids));
    }
    for (const snapshot_node& n : out.nodes) {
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
        const bool by_key = !n.holder_key.empty();
        const bool by_element = n.holder_element != k_root_id;
        if (by_key == by_element) return make_error_code(errc::bad_data);
        if (by_key) {
            if ((*holder)->kind != node::kind::map)
                return make_error_code(errc::bad_data);
        } else {
            if ((*holder)->kind != node::kind::list &&
                (*holder)->kind != node::kind::text)
                return make_error_code(errc::bad_data);
            const auto* ids = elements_by_node.find(n.holder);
            if (ids == nullptr || !ids->contains(n.holder_element))
                return make_error_code(errc::bad_data);
        }
    }
    return std::error_code{};
}

}  // namespace crdt::detail
