// Byte writer/reader shared by the op-log codec and the snapshot
// codec. Integers go out little-endian; all reads are bounds-checked.
#pragma once

#include "internal.hxx"

#include <bit>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace crdt::detail {

// FNV-1a 64-bit: the integrity hash for op records and snapshot
// bodies. It detects corruption (a flipped byte anywhere in the
// hashed range changes the result); it is not a signature — a
// peer that recomputes hashes can still forge a consistent
// chain, so authenticity remains the transport's job.
inline std::uint64_t fnv1a64(const std::uint8_t* p, std::size_t n) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (std::size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

// Payload tags (value: tag u8 + payload). Shared so the snapshot
// codec writes the same scalar encoding as the op log.
constexpr std::uint8_t k_tag_null = 0;
constexpr std::uint8_t k_tag_bool = 1;
constexpr std::uint8_t k_tag_int = 2;
constexpr std::uint8_t k_tag_double = 3;
constexpr std::uint8_t k_tag_string = 4;
constexpr std::uint8_t k_tag_map = 5;
constexpr std::uint8_t k_tag_list = 6;
constexpr std::uint8_t k_tag_counter = 7;
constexpr std::uint8_t k_tag_text = 8;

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
        // resize + memcpy rather than vector::insert: same
        // growth, sizes explicit for the optimizer (GCC 15
        // misreads the inlined insert growth path as a buffer
        // overflow and rejects it under -Werror).
        const std::size_t old = out->size();
        out->resize(old + n);
        std::memcpy(out->data() + old, p, n);
    }
    void str(const std::string& s) {
        u32(static_cast<std::uint32_t>(s.size()));
        bytes(s.data(), s.size());
    }
    // The current end position, for hashing a record just
    // written: hash_from(mark) hashes the bytes since `mark`.
    std::size_t mark() const { return out->size(); }
    std::uint64_t hash_from(std::size_t start) const {
        return fnv1a64(out->data() + start, out->size() - start);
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

// A writer with byte_writer's interface that folds the bytes
// into an FNV-1a hash instead of storing them: hashing an op
// record needs no buffer and no second pass. Integers fold in
// little-endian byte order, matching byte_writer's output on
// any host.
struct hash_writer {
    std::uint64_t h = 14695981039346656037ULL;

    void u8(std::uint8_t v) { fold(&v, 1); }
    void u16(std::uint16_t v) { fold_le(v); }
    void u32(std::uint32_t v) { fold_le(v); }
    void u64(std::uint64_t v) { fold_le(v); }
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
        fold(static_cast<const std::uint8_t*>(p), n);
    }
    void str(const std::string& s) {
        u32(static_cast<std::uint32_t>(s.size()));
        bytes(s.data(), s.size());
    }
    std::uint64_t hash() const { return h; }

private:
    void fold(const std::uint8_t* p, std::size_t n) {
        for (std::size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
    }
    template <class T>
    void fold_le(T v) {
        for (std::size_t i = 0; i < sizeof(T); ++i)
            u8(static_cast<std::uint8_t>(v >> (8 * i)));
    }
};


// Payload encode/decode shared with the presence codec: the
// same tag+scalar wire form the op log uses. Defined in
// codec.cxx next to the op codec's own payload code.
struct reader;
void write_payload(byte_writer& w, const payload& p);
bool decode_payload(reader& r, payload& p);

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
};

}  // namespace crdt::detail
