// Binary op-log codec: magic + version + op count, then one record per
// op. All integers little-endian, all reads bounds-checked; any
// truncation, unknown tag, trailing byte, or repeated op id is a clean
// bad_data error. Op ids are unique by construction (one op per
// (lamport, actor)), so a repeated id means a corrupt log.
//
// Layout:
//   magic "CRDT" (4 bytes), version u16 = 1, op_count u32
//   per op: lamport u64, actor u64, kind u8, then kind fields:
//     map_put:     parent id (u64,u64), key (u32 len + bytes), value
//     map_remove:  parent id, key
//     list_insert: parent id, after id, value
//     list_remove: parent id, target id
//     counter_inc: target id, delta i64, total i64
//   value: tag u8 (0 null, 1 bool, 2 int, 3 double, 4 string, 5 map,
//   6 list, 7 counter) + payload (bool u8, int i64, double u64 bits,
//   string u32 len + bytes; containers/counter carry no payload).

#include "internal.h"

#include "crdtcxx/error.h"

#include <cstring>
#include <unordered_set>
#include <utility>

namespace crdt::detail {
namespace {

constexpr std::uint8_t k_magic[4] = {'C', 'R', 'D', 'T'};
constexpr std::uint16_t k_format_version = 1;

constexpr std::uint8_t k_tag_null = 0;
constexpr std::uint8_t k_tag_bool = 1;
constexpr std::uint8_t k_tag_int = 2;
constexpr std::uint8_t k_tag_double = 3;
constexpr std::uint8_t k_tag_string = 4;
constexpr std::uint8_t k_tag_map = 5;
constexpr std::uint8_t k_tag_list = 6;
constexpr std::uint8_t k_tag_counter = 7;

constexpr std::uint8_t k_op_map_put = 0;
constexpr std::uint8_t k_op_map_remove = 1;
constexpr std::uint8_t k_op_list_insert = 2;
constexpr std::uint8_t k_op_list_remove = 3;
constexpr std::uint8_t k_op_counter_inc = 4;

void put_u8(std::vector<std::uint8_t>& out, std::uint8_t v) { out.push_back(v); }

void put_u16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
}

void put_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
}

void put_u64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i)
        out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
}

void put_i64(std::vector<std::uint8_t>& out, std::int64_t v) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    put_u64(out, bits);
}

void put_f64(std::vector<std::uint8_t>& out, double v) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    put_u64(out, bits);
}

void put_id(std::vector<std::uint8_t>& out, const op_id& id) {
    put_u64(out, id.lamport);
    put_u64(out, id.actor);
}

void put_string(std::vector<std::uint8_t>& out, const std::string& s) {
    put_u32(out, static_cast<std::uint32_t>(s.size()));
    out.insert(out.end(), s.begin(), s.end());
}

void put_payload(std::vector<std::uint8_t>& out, const payload& p) {
    switch (p.tag) {
        case payload_tag::null: put_u8(out, k_tag_null); break;
        case payload_tag::boolean:
            put_u8(out, k_tag_bool);
            put_u8(out, std::get<bool>(p.scalar) ? 1 : 0);
            break;
        case payload_tag::integer:
            put_u8(out, k_tag_int);
            put_i64(out, std::get<std::int64_t>(p.scalar));
            break;
        case payload_tag::real:
            put_u8(out, k_tag_double);
            put_f64(out, std::get<double>(p.scalar));
            break;
        case payload_tag::string:
            put_u8(out, k_tag_string);
            put_string(out, std::get<std::string>(p.scalar));
            break;
        case payload_tag::map: put_u8(out, k_tag_map); break;
        case payload_tag::list: put_u8(out, k_tag_list); break;
        case payload_tag::counter: put_u8(out, k_tag_counter); break;
    }
}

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
        v = static_cast<std::uint16_t>(p[0] | (p[1] << 8));
        p += 2;
        n -= 2;
        return true;
    }
    bool u32(std::uint32_t& v) {
        if (n < 4) return false;
        v = 0;
        for (int i = 0; i < 4; ++i)
            v |= static_cast<std::uint32_t>(p[i]) << (8 * i);
        p += 4;
        n -= 4;
        return true;
    }
    bool u64(std::uint64_t& v) {
        if (n < 8) return false;
        v = 0;
        for (int i = 0; i < 8; ++i)
            v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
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
    bool payload(payload& out) {
        std::uint8_t tag = 0;
        if (!u8(tag)) return false;
        switch (tag) {
            case k_tag_null: out.tag = payload_tag::null; return true;
            case k_tag_bool: {
                std::uint8_t b = 0;
                if (!u8(b) || b > 1) return false;
                out.tag = payload_tag::boolean;
                out.scalar = b != 0;
                return true;
            }
            case k_tag_int: {
                std::int64_t v = 0;
                if (!i64(v)) return false;
                out.tag = payload_tag::integer;
                out.scalar = v;
                return true;
            }
            case k_tag_double: {
                double v = 0;
                if (!f64(v)) return false;
                out.tag = payload_tag::real;
                out.scalar = v;
                return true;
            }
            case k_tag_string: {
                std::string s;
                if (!str(s)) return false;
                out.tag = payload_tag::string;
                out.scalar = std::move(s);
                return true;
            }
            case k_tag_map: out.tag = payload_tag::map; return true;
            case k_tag_list: out.tag = payload_tag::list; return true;
            case k_tag_counter: out.tag = payload_tag::counter; return true;
            default: return false;
        }
    }
};

}  // namespace

std::vector<std::uint8_t> encode_ops(const std::vector<op>& ops) {
    std::vector<std::uint8_t> out;
    out.insert(out.end(), k_magic, k_magic + 4);
    put_u16(out, k_format_version);
    put_u32(out, static_cast<std::uint32_t>(ops.size()));
    for (const op& o : ops) {
        put_u64(out, o.id.lamport);
        put_u64(out, o.id.actor);
        switch (o.kind) {
            case op_kind::map_put:
                put_u8(out, k_op_map_put);
                put_id(out, o.parent);
                put_string(out, o.key);
                put_payload(out, o.data);
                break;
            case op_kind::map_remove:
                put_u8(out, k_op_map_remove);
                put_id(out, o.parent);
                put_string(out, o.key);
                break;
            case op_kind::list_insert:
                put_u8(out, k_op_list_insert);
                put_id(out, o.parent);
                put_id(out, o.after);
                put_payload(out, o.data);
                break;
            case op_kind::list_remove:
                put_u8(out, k_op_list_remove);
                put_id(out, o.parent);
                put_id(out, o.target);
                break;
            case op_kind::counter_inc:
                put_u8(out, k_op_counter_inc);
                put_id(out, o.target);
                put_i64(out, o.delta);
                put_i64(out, o.total);
                break;
        }
    }
    return out;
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
    std::unordered_set<op_id, op_id_hash> seen;
    seen.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        op o;
        if (!r.u64(o.id.lamport) || !r.u64(o.id.actor))
            return make_error_code(errc::bad_data);
        if (o.id.lamport == 0 || o.id.actor == 0)
            return make_error_code(errc::bad_data);
        if (!seen.insert(o.id).second)
            return make_error_code(errc::bad_data);
        std::uint8_t kind = 0;
        if (!r.u8(kind)) return make_error_code(errc::bad_data);
        switch (kind) {
            case k_op_map_put:
                o.kind = op_kind::map_put;
                if (!r.id(o.parent) || !r.str(o.key) || !r.payload(o.data))
                    return make_error_code(errc::bad_data);
                break;
            case k_op_map_remove:
                o.kind = op_kind::map_remove;
                if (!r.id(o.parent) || !r.str(o.key))
                    return make_error_code(errc::bad_data);
                break;
            case k_op_list_insert:
                o.kind = op_kind::list_insert;
                if (!r.id(o.parent) || !r.id(o.after) || !r.payload(o.data))
                    return make_error_code(errc::bad_data);
                break;
            case k_op_list_remove:
                o.kind = op_kind::list_remove;
                if (!r.id(o.parent) || !r.id(o.target))
                    return make_error_code(errc::bad_data);
                break;
            case k_op_counter_inc:
                o.kind = op_kind::counter_inc;
                if (!r.id(o.target) || !r.i64(o.delta) || !r.i64(o.total))
                    return make_error_code(errc::bad_data);
                break;
            default:
                return make_error_code(errc::bad_data);
        }
        out.push_back(std::move(o));
    }
    if (r.n != 0) return make_error_code(errc::bad_data);  // trailing bytes
    return std::error_code{};
}

}  // namespace crdt::detail
