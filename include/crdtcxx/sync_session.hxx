#pragma once

#include <crdtcxx/doc.hxx>
#include <crdtcxx/sync_doc.hxx>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

namespace crdt {

// A convergence loop between two docs, driven over a transport
// the app supplies.
//
// Syncing two docs by hand means exchanging state vectors,
// sending incremental updates, falling back to a snapshot when
// the peer is behind a compaction, and repeating until both
// vectors agree and nothing is pending. sync_session owns that
// loop; the app owns the wire. The library still does no I/O:
// a session consumes and produces whole messages as byte
// buffers, and the app moves them however it likes (a socket, a
// queue, a file, a test pipe).
//
// The session is a pump. start() queues the first message;
// take_outgoing() drains queued messages for the app to send;
// deliver() feeds one message received from the peer and may
// queue replies. converged() reports the fixpoint: both state
// vectors agree and no op is pending. A session stays usable
// after convergence — local edits make converged() false again,
// and the next take_outgoing() queues what the peer needs.
//
// Delivery may duplicate or reorder messages; the session
// tolerates both. If a message is lost, call start() again to
// re-announce and restart the exchange. Malformed messages
// return bad_data and leave the session usable.
//
// Like doc, no session method throws: allocation failure is
// reported as errc::no_memory (take_outgoing() and converged()
// report it as false).
//
// A session is single-threaded, like the doc it wraps, and the
// doc must outlive it. A session built on a sync_doc locks it
// for every call, so the pump may run on a different thread
// than the app's edits.
class sync_session {
public:
    // The session is allocator-agnostic: it works on the
    // doc core behind any basic_doc<Alloc>, locking the
    // sync_doc's mutex when built on one.
    template <class Alloc>
    explicit sync_session(basic_doc<Alloc>& d) noexcept
        : core_(&d.core_) {}
    template <class Alloc>
    explicit sync_session(basic_sync_doc<Alloc>& d) noexcept
        : core_(&d.doc_.core_), mutex_(&d.mutex_) {}

    sync_session(const sync_session&) = delete;
    sync_session& operator=(const sync_session&) = delete;
    sync_session(sync_session&&) = delete;
    sync_session& operator=(sync_session&&) = delete;

    // Queue a hello announcing this doc's state vector. Call
    // once to begin; call again to re-announce after a lost
    // message or a reconnect.
    [[nodiscard]] std::error_code start();

    // Feed one message received from the peer. Replies, if any,
    // are queued for take_outgoing().
    [[nodiscard]] std::error_code deliver(const std::uint8_t* data,
                                          std::size_t size);
    [[nodiscard]] std::error_code deliver(
        const std::vector<std::uint8_t>& msg);

    // Take the next queued outgoing message. Returns false when
    // nothing is queued. Refreshes the queue first, so local
    // edits since the last call are picked up here.
    bool take_outgoing(std::vector<std::uint8_t>& out);

    // True when both sides' state vectors agree and no op is
    // pending: the two docs hold the same applied state.
    bool converged() const;

private:
    using vec = state_vector;

    std::error_code start_impl(detail::doc_core& d);
    std::error_code deliver_impl(detail::doc_core& d,
                                 const std::uint8_t* data,
                                 std::size_t size);
    bool take_outgoing_impl(detail::doc_core& d,
                            std::vector<std::uint8_t>& out);
    bool converged_impl(detail::doc_core& d) const;

    // Queue whatever the peer currently needs from us.
    std::error_code recompute(detail::doc_core& d) const;
    void queue_hello(const vec& v) const;
    void queue_done(const vec& v) const;

    detail::doc_core* core_ = nullptr;
    std::mutex* mutex_ = nullptr;  // the sync_doc's, when built on one

    // Session state, mutated under the doc's lock (or the
    // single thread's discipline) and from const converged(),
    // hence mutable.
    mutable std::deque<std::vector<std::uint8_t>> outq_;
    mutable vec my_vec_;
    mutable vec peer_vec_;
    mutable bool peer_known_ = false;
    mutable std::optional<vec> peer_done_;
    mutable std::optional<vec> vec_sent_;
    mutable std::optional<vec> done_sent_for_;
    mutable std::optional<vec> update_sent_for_;
    mutable std::optional<vec> snapshot_sent_for_;
    // (my vector, peer vector) at the last re-announce sent
    // because ops were pending despite equal vectors; keeps
    // that nudge from repeating until something changes.
    mutable std::optional<std::pair<vec, vec>> pending_nudge_for_;
};

// A blocking transport for run_sync: send one whole message,
// receive one whole message. Either may block; both report
// failure as an error_code, which run_sync returns unchanged.
struct sync_transport {
    std::function<std::error_code(const std::uint8_t* data,
                                  std::size_t size)>
        send;
    std::function<std::error_code(std::vector<std::uint8_t>& out)>
        receive;
};

// Drive one side of a sync to convergence over a blocking
// transport. Both peers run this (or pump their sessions
// themselves). Returns when the session converges, or the
// first error from the transport or the peer's bytes.
[[nodiscard]] std::error_code run_sync(sync_session& session,
                                       sync_transport& transport);

}  // namespace crdt
