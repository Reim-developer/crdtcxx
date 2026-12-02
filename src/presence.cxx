// Presence: ephemeral per-peer state over byte buffers.
// See presence.hxx for the contract. The wire form is one
// kind byte (16 update, 17 leave — disjoint from the sync
// session's 1-4 so one transport can demux on it), then
// little-endian fields in the codec_util style. Values ride
// the op log's payload encoding, restricted to scalars.
#include "crdtcxx/presence.hxx"

#include "codec_util.hxx"
#include "internal.hxx"

#include <algorithm>
#include <deque>
#include <map>
#include <new>
#include <random>
#include <utility>

namespace crdt {
namespace {

constexpr std::uint8_t k_presence_update = 16;
constexpr std::uint8_t k_presence_leave = 17;

// now + ttl without overflowing the caller's clock.
std::int64_t expiry_at(std::int64_t now_ms, std::int64_t ttl_ms) noexcept {
    if (ttl_ms > 0 && now_ms > INT64_MAX - ttl_ms) return INT64_MAX;
    if (ttl_ms < 0 && now_ms < INT64_MIN - ttl_ms) return INT64_MIN;
    return now_ms + ttl_ms;
}

bool payload_from_scalar(const value& v, detail::payload& out) {
    switch (v.type()) {
        case value::kind::null:
            out.tag = detail::payload_tag::null;
            return true;
        case value::kind::boolean:
            out.tag = detail::payload_tag::boolean;
            out.scalar = std::get<bool>(v.data);
            return true;
        case value::kind::integer:
            out.tag = detail::payload_tag::integer;
            out.scalar = std::get<std::int64_t>(v.data);
            return true;
        case value::kind::real:
            out.tag = detail::payload_tag::real;
            out.scalar = std::get<double>(v.data);
            return true;
        case value::kind::string:
            out.tag = detail::payload_tag::string;
            out.scalar = std::get<std::string>(v.data);
            return true;
        default:
            return false;
    }
}

value value_from_payload(const detail::payload& p) {
    switch (p.tag) {
        case detail::payload_tag::boolean:
            return value{std::get<bool>(p.scalar)};
        case detail::payload_tag::integer:
            return value{std::get<std::int64_t>(p.scalar)};
        case detail::payload_tag::real:
            return value{std::get<double>(p.scalar)};
        case detail::payload_tag::string:
            return value{std::get<std::string>(p.scalar)};
        default:
            return value{};
    }
}

std::uint64_t random_peer_id() {
    std::random_device rd;
    std::uint64_t id = (static_cast<std::uint64_t>(rd()) << 32) |
                       static_cast<std::uint64_t>(rd());
    if (id == 0) id = 1;
    return id;
}

template <typename F>
std::error_code guard(F&& f) {
    try {
        return f();
    } catch (const std::bad_alloc&) {
        return make_error_code(errc::no_memory);
    }
}

}  // namespace

struct presence::impl {
    struct entry_state {
        detail::payload val;
        std::int64_t expiry = 0;
    };
    struct peer_state {
        std::uint64_t last_seq = 0;
        std::map<std::string, entry_state> entries;
    };

    std::uint64_t self_id = 0;
    std::uint64_t own_seq = 0;
    std::int64_t own_ttl = 0;
    std::map<std::string, entry_state> own;
    std::map<std::uint64_t, peer_state> peers;
    std::deque<std::vector<std::uint8_t>> outq;

    // Queue a full-state update of the own table, refreshing
    // every own entry's expiry to match what receivers will
    // compute from this message.
    std::error_code queue_update(std::int64_t now_ms) {
        const std::int64_t expiry = expiry_at(now_ms, own_ttl);
        for (auto& [key, e] : own) e.expiry = expiry;
        std::vector<std::uint8_t> msg;
        detail::byte_writer w(msg);
        w.u8(k_presence_update);
        w.u64(self_id);
        w.u64(++own_seq);
        w.i64(own_ttl);
        w.u32(static_cast<std::uint32_t>(own.size()));
        for (const auto& [key, e] : own) {
            w.str(key);
            detail::write_payload(w, e.val);
        }
        outq.push_back(std::move(msg));
        return std::error_code{};
    }

    std::error_code deliver_update(detail::reader& r,
                                   std::int64_t now_ms) {
        std::uint64_t peer = 0;
        std::uint64_t seq = 0;
        std::int64_t ttl = 0;
        std::uint32_t count = 0;
        if (!r.u64(peer) || !r.u64(seq) || !r.i64(ttl) || !r.u32(count))
            return make_error_code(errc::bad_data);
        if (peer == 0 || seq == 0)
            return make_error_code(errc::bad_data);
        // One entry is at least 5 bytes (key length + tag).
        if (static_cast<std::size_t>(count) * 5 > r.n)
            return make_error_code(errc::bad_data);
        // Parse the whole table before touching state: a
        // malformed message changes nothing, seq included.
        std::map<std::string, entry_state> table;
        const std::int64_t expiry = expiry_at(now_ms, ttl);
        for (std::uint32_t i = 0; i < count; ++i) {
            std::string key;
            detail::payload val;
            if (!r.str(key) || !detail::decode_payload(r, val))
                return make_error_code(errc::bad_data);
            // Presence values are scalars (cursors, flags): a
            // container or counter tag is malformed here.
            if (val.tag > detail::payload_tag::string)
                return make_error_code(errc::bad_data);
            if (!table.emplace(std::move(key), entry_state{val, expiry})
                     .second)
                return make_error_code(errc::bad_data);
        }
        if (r.n != 0) return make_error_code(errc::bad_data);
        if (peer == self_id) return std::error_code{};
        peer_state& state = peers[peer];
        if (seq <= state.last_seq) return std::error_code{};
        state.last_seq = seq;
        state.entries = std::move(table);
        return std::error_code{};
    }

    std::error_code deliver_leave(detail::reader& r) {
        std::uint64_t peer = 0;
        std::uint64_t seq = 0;
        if (!r.u64(peer) || !r.u64(seq) || r.n != 0)
            return make_error_code(errc::bad_data);
        if (peer == 0 || seq == 0)
            return make_error_code(errc::bad_data);
        if (peer == self_id) return std::error_code{};
        peer_state& state = peers[peer];
        // A stale leave (an older seq than the last update
        // seen) must not kill a revived peer.
        if (seq <= state.last_seq) return std::error_code{};
        state.last_seq = seq;
        state.entries.clear();
        return std::error_code{};
    }
};

presence::presence() : presence(random_peer_id()) {}

presence::presence(std::uint64_t self_id) {
    try {
        impl_ = new impl();
        impl_->self_id = self_id == 0 ? 1 : self_id;
    } catch (const std::bad_alloc&) {
        impl_ = nullptr;
    }
}

presence::presence(presence&& other) noexcept : impl_(other.impl_) {
    other.impl_ = nullptr;
}

presence& presence::operator=(presence&& other) noexcept {
    if (this != &other) {
        delete impl_;
        impl_ = other.impl_;
        other.impl_ = nullptr;
    }
    return *this;
}

presence::~presence() { delete impl_; }

std::uint64_t presence::self_id() const noexcept {
    return impl_ == nullptr ? 0 : impl_->self_id;
}

std::error_code presence::set(const std::string& key, const value& v,
                              std::int64_t now_ms, std::int64_t ttl_ms) {
    return guard([&] {
        if (impl_ == nullptr) return make_error_code(errc::internal_error);
        detail::payload p;
        if (!payload_from_scalar(v, p))
            return make_error_code(errc::type_mismatch);
        impl_->own[key] = impl::entry_state{p, 0};
        impl_->own_ttl = ttl_ms;
        return impl_->queue_update(now_ms);
    });
}

std::error_code presence::remove(const std::string& key,
                                 std::int64_t now_ms) {
    return guard([&] {
        if (impl_ == nullptr) return make_error_code(errc::internal_error);
        impl_->own.erase(key);
        return impl_->queue_update(now_ms);
    });
}

std::error_code presence::announce(std::int64_t now_ms) {
    return guard([&] {
        if (impl_ == nullptr) return make_error_code(errc::internal_error);
        return impl_->queue_update(now_ms);
    });
}

std::error_code presence::leave(std::int64_t now_ms) {
    (void)now_ms;
    return guard([&] {
        if (impl_ == nullptr) return make_error_code(errc::internal_error);
        std::vector<std::uint8_t> msg;
        detail::byte_writer w(msg);
        w.u8(k_presence_leave);
        w.u64(impl_->self_id);
        w.u64(++impl_->own_seq);
        impl_->outq.push_back(std::move(msg));
        impl_->own.clear();
        return std::error_code{};
    });
}

bool presence::take_outgoing(std::vector<std::uint8_t>& out) {
    if (impl_ == nullptr || impl_->outq.empty()) return false;
    try {
        const std::vector<std::uint8_t>& msg = impl_->outq.front();
        const std::size_t old = out.size();
        out.resize(old + msg.size());
        std::copy(msg.begin(), msg.end(),
                  out.begin() + static_cast<std::ptrdiff_t>(old));
    } catch (const std::bad_alloc&) {
        return false;
    }
    impl_->outq.pop_front();
    return true;
}

std::error_code presence::deliver(const std::uint8_t* data,
                                  std::size_t size, std::int64_t now_ms) {
    return guard([&] {
        if (impl_ == nullptr) return make_error_code(errc::internal_error);
        if (data == nullptr && size != 0)
            return make_error_code(errc::invalid_argument);
        detail::reader r{data, size};
        std::uint8_t kind = 0;
        if (!r.u8(kind)) return make_error_code(errc::bad_data);
        if (kind == k_presence_update)
            return impl_->deliver_update(r, now_ms);
        if (kind == k_presence_leave) return impl_->deliver_leave(r);
        return make_error_code(errc::bad_data);
    });
}

std::error_code presence::deliver(const std::vector<std::uint8_t>& msg,
                                  std::int64_t now_ms) {
    return deliver(msg.data(), msg.size(), now_ms);
}

std::error_code presence::entries(std::int64_t now_ms,
                                  std::vector<presence_entry>& out) const {
    return guard([&] {
        if (impl_ == nullptr) return make_error_code(errc::internal_error);
        std::vector<presence_entry> tmp;
        for (const auto& [key, e] : impl_->own)
            if (now_ms < e.expiry)
                tmp.push_back(presence_entry{impl_->self_id, key,
                                             value_from_payload(e.val)});
        for (const auto& [peer, state] : impl_->peers)
            for (const auto& [key, e] : state.entries)
                if (now_ms < e.expiry)
                    tmp.push_back(
                        presence_entry{peer, key, value_from_payload(e.val)});
        std::sort(tmp.begin(), tmp.end(),
                  [](const presence_entry& a, const presence_entry& b) {
                      return a.peer != b.peer ? a.peer < b.peer
                                              : a.key < b.key;
                  });
        out = std::move(tmp);
        return std::error_code{};
    });
}

std::error_code presence::peers(std::int64_t now_ms,
                                std::vector<std::uint64_t>& out) const {
    return guard([&] {
        if (impl_ == nullptr) return make_error_code(errc::internal_error);
        std::vector<std::uint64_t> tmp;
        const auto any_live = [now_ms](
                                  const std::map<std::string,
                                                 impl::entry_state>& m) {
            for (const auto& [key, e] : m) {
                (void)key;
                if (now_ms < e.expiry) return true;
            }
            return false;
        };
        if (any_live(impl_->own)) tmp.push_back(impl_->self_id);
        for (const auto& [peer, state] : impl_->peers)
            if (any_live(state.entries)) tmp.push_back(peer);
        std::sort(tmp.begin(), tmp.end());
        out = std::move(tmp);
        return std::error_code{};
    });
}

}  // namespace crdt
