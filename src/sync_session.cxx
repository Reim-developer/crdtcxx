// sync_session: the convergence loop between two docs.
//
// Wire format (one message per buffer):
//   u8 kind, then a kind-specific payload.
//   1 hello:    u32 count, then count x (u64 actor, u64 lamport,
//               u64 head hash)
//   2 update:   op-log bytes (doc::save_incremental output)
//   3 snapshot: snapshot bytes (doc::snapshot output)
//   4 done:     a state vector, encoded like hello
//
// The loop: each side announces its state vector. A side that
// holds ops the peer lacks sends them (or a snapshot when the
// peer is behind its pruned frontier). When a side sees the
// peer's vector equal its own and nothing is pending, it sends
// done; a side is converged when the peer's done vector equals
// its own. Every message is idempotent, so duplicates and
// reordering are harmless; a lost message is recovered by
// re-announcing with start().

#include <crdtcxx/sync_session.hxx>

#include "codec_util.hxx"

#include <cstdint>
#include <system_error>
#include <utility>
#include <vector>

namespace crdt {
namespace {

constexpr std::uint8_t k_hello = 1;
constexpr std::uint8_t k_update = 2;
constexpr std::uint8_t k_snapshot = 3;
constexpr std::uint8_t k_done = 4;

using vec = crdt::state_vector;

void write_vec(detail::byte_writer& w, const vec& v) {
    w.u32(static_cast<std::uint32_t>(v.size()));
    for (const auto& [actor, head] : v) {
        w.u64(actor);
        w.u64(head.lamport);
        w.u64(head.hash);
    }
}

// Strict: the payload must be exactly one vector, nothing else.
bool read_vec(detail::reader& r, vec& out) {
    std::uint32_t count = 0;
    if (!r.u32(count)) return false;
    if (count > r.n / 24) return false;
    vec v;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint64_t actor = 0;
        chain_head head;
        if (!r.u64(actor) || !r.u64(head.lamport) || !r.u64(head.hash))
            return false;
        if (actor == 0) return false;
        if (!v.emplace(actor, head).second) return false;
    }
    if (r.n != 0) return false;
    out = std::move(v);
    return true;
}

// True when `mine` holds applied ops `peer` lacks — including
// the forked case: same lamport, different head hash.
bool peer_lacks(const vec& mine, const vec& peer) {
    for (const auto& [actor, head] : mine) {
        const auto it = peer.find(actor);
        if (it == peer.end()) return true;
        if (it->second.lamport < head.lamport) return true;
        if (it->second.lamport == head.lamport &&
            it->second.hash != 0 && head.hash != 0 &&
            it->second.hash != head.hash)
            return true;
    }
    return false;
}

std::error_code bad_data() { return make_error_code(errc::bad_data); }

}  // namespace

void sync_session::queue_hello(const vec& v) const {
    std::vector<std::uint8_t> msg;
    detail::byte_writer w(msg);
    w.u8(k_hello);
    write_vec(w, v);
    outq_.push_back(std::move(msg));
    vec_sent_ = v;
}

void sync_session::queue_done(const vec& v) const {
    std::vector<std::uint8_t> msg;
    detail::byte_writer w(msg);
    w.u8(k_done);
    write_vec(w, v);
    outq_.push_back(std::move(msg));
    vec_sent_ = v;
    done_sent_for_ = v;
}

std::error_code sync_session::recompute(doc& d) const {
    vec my;
    if (const std::error_code ec = d.state_vector(my)) return ec;
    my_vec_ = my;

    if (!peer_known_) {
        if (vec_sent_ != my) queue_hello(my);
        return {};
    }

    const bool equal = peer_vec_ == my;
    if (equal && d.pending_count() == 0) {
        if (done_sent_for_ != my) queue_done(my);
        return {};
    }

    if (peer_lacks(my, peer_vec_)) {
        std::vector<std::uint8_t> bytes;
        const std::error_code ec = d.save_incremental(peer_vec_, bytes);
        if (ec == errc::needs_snapshot) {
            if (snapshot_sent_for_ != peer_vec_) {
                std::vector<std::uint8_t> snap;
                if (const std::error_code sec = d.snapshot(snap))
                    return sec;
                std::vector<std::uint8_t> msg;
                msg.resize(snap.size() + 1);
                msg[0] = k_snapshot;
                std::memcpy(msg.data() + 1, snap.data(), snap.size());
                outq_.push_back(std::move(msg));
                snapshot_sent_for_ = peer_vec_;
            }
        } else if (ec) {
            return ec;
        } else if (!bytes.empty() && update_sent_for_ != peer_vec_) {
            std::vector<std::uint8_t> msg;
            msg.resize(bytes.size() + 1);
            msg[0] = k_update;
            std::memcpy(msg.data() + 1, bytes.data(), bytes.size());
            outq_.push_back(std::move(msg));
            update_sent_for_ = peer_vec_;
        }
    }

    // Keep the peer's picture of us current. The stuck cases
    // also land here: equal-but-pending (re-announcing makes
    // the peer resend its update batch, which carries
    // whatever the pending ops are waiting on) and
    // unequal-but-nothing-to-send (our picture of the peer
    // may be stale or wrong — a hello the peer never sent
    // honestly — and only a fresh announcement lets the peer
    // recompute against our real vector). The nudge fires
    // once per (my vector, peer vector) pair — if it does
    // not unstick the exchange, nothing more can be done
    // until a vector changes, and re-announcing in a loop
    // would spin take_outgoing() forever.
    if (vec_sent_ != my) {
        queue_hello(my);
    } else if (!equal || d.pending_count() != 0) {
        const auto key = std::make_pair(my, peer_vec_);
        if (pending_nudge_for_ != key) {
            queue_hello(my);
            pending_nudge_for_ = key;
        }
    }
    return {};
}

std::error_code sync_session::start_impl(doc& d) {
    vec my;
    if (const std::error_code ec = d.state_vector(my)) return ec;
    my_vec_ = my;
    // A re-announce restarts the exchange: forget what we
    // already sent so recompute resends it if still needed,
    // including a done the peer may never have received.
    update_sent_for_.reset();
    snapshot_sent_for_.reset();
    done_sent_for_.reset();
    peer_done_.reset();
    queue_hello(my);
    return {};
}

std::error_code sync_session::deliver_impl(doc& d,
                                           const std::uint8_t* data,
                                           std::size_t size) {
    detail::reader r{data, size};
    std::uint8_t kind = 0;
    if (!r.u8(kind)) return bad_data();

    switch (kind) {
        case k_hello: {
            vec v;
            if (!read_vec(r, v)) return bad_data();
            peer_vec_ = std::move(v);
            peer_known_ = true;
            // A fresh announcement may mean our last update,
            // snapshot, or done never arrived; allow resending
            // all three. Without the done reset, a dropped
            // done deadlocks the exchange: both sides see
            // equal vectors, neither re-sends done, and the
            // peer waits forever for a done that already left.
            update_sent_for_.reset();
            snapshot_sent_for_.reset();
            done_sent_for_.reset();
            break;
        }
        case k_done: {
            vec v;
            if (!read_vec(r, v)) return bad_data();
            peer_vec_ = v;
            peer_done_ = std::move(v);
            peer_known_ = true;
            break;
        }
        case k_update: {
            if (const std::error_code ec = d.load(r.p, r.n)) {
                if (ec == errc::bad_data) {
                    // The update did not decode or named a
                    // forked chain: our picture of the peer
                    // (and the peer's of us) cannot be trusted
                    // to drive recovery. Re-announce our real
                    // vector so the peer recomputes against
                    // it — a forked chain makes its
                    // save_incremental answer needs_snapshot,
                    // and the snapshot exchange repairs both
                    // sides. Without this, each side keeps
                    // resending the update the other rejects.
                    vec my;
                    if (const std::error_code vec_ec =
                            d.state_vector(my))
                        return vec_ec;
                    my_vec_ = my;
                    queue_hello(my);
                }
                return ec;
            }
            break;
        }
        case k_snapshot: {
            const std::error_code ec = d.load_snapshot(r.p, r.n);
            if (ec == errc::invalid_argument ||
                ec == errc::bad_data) {
                // Stale snapshot (invalid_argument: our
                // absorbed frontier moved past it — we
                // compacted since the peer computed it) or a
                // corrupt one (bad_data). Re-announce so the
                // peer recomputes against our current vector
                // and resends what we actually need.
                vec my;
                if (const std::error_code vec_ec = d.state_vector(my))
                    return vec_ec;
                my_vec_ = my;
                queue_hello(my);
                return ec == errc::invalid_argument
                           ? std::error_code{}
                           : ec;
            }
            if (ec) return ec;
            break;
        }
        default:
            return bad_data();
    }
    return recompute(d);
}

bool sync_session::take_outgoing_impl(doc& d,
                                      std::vector<std::uint8_t>& out) {
    // Refresh first so local edits are picked up. An allocation
    // failure here queues nothing new; start() retries with
    // error reporting.
    (void)recompute(d);
    if (outq_.empty()) return false;
    out = std::move(outq_.front());
    outq_.pop_front();
    return true;
}

bool sync_session::converged_impl(doc& d) const {
    vec my;
    if (d.state_vector(my)) return false;
    my_vec_ = my;
    return peer_known_ && peer_done_.has_value() &&
           *peer_done_ == my && peer_vec_ == my &&
           d.pending_count() == 0;
}

// The public entry points catch bad_alloc from the session's
// own buffers and report no_memory, matching doc's contract
// that no method throws.
std::error_code sync_session::start() {
    try {
        if (sync_doc_ != nullptr)
            return sync_doc_->with_lock(
                [this](doc& d) { return start_impl(d); });
        return start_impl(*doc_);
    } catch (const std::bad_alloc&) {
        return make_error_code(errc::no_memory);
    }
}

std::error_code sync_session::deliver(const std::uint8_t* data,
                                      std::size_t size) {
    try {
        if (sync_doc_ != nullptr)
            return sync_doc_->with_lock([this, data, size](doc& d) {
                return deliver_impl(d, data, size);
            });
        return deliver_impl(*doc_, data, size);
    } catch (const std::bad_alloc&) {
        return make_error_code(errc::no_memory);
    }
}

std::error_code sync_session::deliver(
    const std::vector<std::uint8_t>& msg) {
    return deliver(msg.data(), msg.size());
}

bool sync_session::take_outgoing(std::vector<std::uint8_t>& out) {
    try {
        if (sync_doc_ != nullptr)
            return sync_doc_->with_lock([this, &out](doc& d) {
                return take_outgoing_impl(d, out);
            });
        return take_outgoing_impl(*doc_, out);
    } catch (const std::bad_alloc&) {
        return false;
    }
}

bool sync_session::converged() const {
    try {
        if (sync_doc_ != nullptr)
            return sync_doc_->with_lock(
                [this](doc& d) { return converged_impl(d); });
        return converged_impl(*doc_);
    } catch (const std::bad_alloc&) {
        return false;
    }
}

std::error_code run_sync(sync_session& session,
                         sync_transport& transport) {
    if (const std::error_code ec = session.start()) return ec;
    std::vector<std::uint8_t> msg;
    try {
    while (!session.converged()) {
        while (session.take_outgoing(msg)) {
            if (const std::error_code ec =
                    transport.send(msg.data(), msg.size()))
                return ec;
        }
        if (session.converged()) break;
        if (const std::error_code ec = transport.receive(msg))
            return ec;
        if (const std::error_code ec = session.deliver(msg))
            return ec;
    }
    } catch (const std::bad_alloc&) {
        return make_error_code(errc::no_memory);
    }
    return {};
}

}  // namespace crdt
