#pragma once

#include "crdtcxx/error.hxx"
#include "crdtcxx/value.hxx"

#include <cstddef>
#include <cstdint>
#include <string>
#include <system_error>
#include <vector>

namespace crdt {

// Ephemeral per-peer state: cursors, selections, "online"
// flags — the data that should vanish when a peer goes away
// instead of living in the document forever.
//
// presence is deliberately separate from doc: nothing here
// is persisted, merged into the op log, or snapshot. Each
// peer owns a small key/value table (scalar values only)
// and broadcasts its WHOLE table on every change; receivers
// keep, per peer, the highest-sequence update they have
// seen and expire its entries a TTL after delivery. The
// clock is the caller's: every method takes now_ms, so the
// library never reads a wall clock and tests can drive time
// by hand. Expiry is receiver-local (deliver time + TTL),
// so peers need no synchronized clocks.
//
// Like sync_session, presence is a pump over byte buffers:
// set()/remove()/announce()/leave() queue one outgoing
// message, take_outgoing() hands queued messages to the
// app, and deliver() applies one received message. A
// message's first byte is its kind — 16 for a presence
// update, 17 for a leave — disjoint from sync_session's
// kinds (1–4), so one transport can carry both and demux
// on the first byte.
//
// Like doc, no presence method throws: fallible methods
// return std::error_code (take_outgoing() reports failure
// as false). A presence is single-threaded; the caller
// synchronizes access. Delivery may duplicate or reorder
// messages; the sequence rule absorbs both. A lost message
// is healed by the next announce().

struct presence_entry {
    std::uint64_t peer = 0;
    std::string key;
    value val;
    bool operator==(const presence_entry&) const = default;
};

class presence {
public:
    // Random peer id (never 0). Peer ids must be unique per
    // live presence instance, like doc actor ids.
    presence();
    // Deterministic peer id, for tests. The caller owns
    // uniqueness, including across restarts: receivers keep
    // the highest sequence seen per peer, so a new instance
    // reusing an id with a reset sequence is shadowed by
    // its predecessor's updates until its sequence climbs
    // past them. The random-id constructor avoids this by
    // construction.
    explicit presence(std::uint64_t self_id);

    presence(const presence&) = delete;
    presence& operator=(const presence&) = delete;
    presence(presence&&) noexcept;
    presence& operator=(presence&&) noexcept;
    ~presence();

    std::uint64_t self_id() const noexcept;

    // Set one of this peer's entries and queue a full-state
    // update carrying it. `value` must be a scalar
    // (null/bool/int/double/string); containers and counters
    // are type_mismatch. The entry (and every other own
    // entry, whose expiry the update refreshes) expires at
    // now_ms + ttl_ms on every receiver.
    [[nodiscard]] std::error_code set(const std::string& key,
                                      const value& v,
                                      std::int64_t now_ms,
                                      std::int64_t ttl_ms);
    // Drop one of this peer's entries and queue a full-state
    // update without it. Removing a key that is not set is
    // not an error; the update still queues.
    [[nodiscard]] std::error_code remove(const std::string& key,
                                         std::int64_t now_ms);
    // Queue a full-state update without changing anything:
    // the heartbeat that keeps this peer's entries alive on
    // receivers (and heals a lost update). The caller owns
    // the timer.
    [[nodiscard]] std::error_code announce(std::int64_t now_ms);
    // Queue a leave message and clear this peer's entries:
    // receivers drop the peer immediately instead of waiting
    // for expiry. A later set() starts a fresh table (the
    // sequence keeps rising, so receivers revive the peer).
    [[nodiscard]] std::error_code leave(std::int64_t now_ms);

    // Append the next queued outgoing message to `out`.
    // Returns false when nothing is queued. (Unlike
    // sync_session::take_outgoing, which replaces `out`,
    // this appends: presence messages are small and often
    // batched onto a shared transport buffer. Clear `out`
    // between calls to take one message at a time.)
    bool take_outgoing(std::vector<std::uint8_t>& out);

    // Apply one message received from a peer. A malformed
    // message is bad_data and changes nothing. An update
    // whose sequence is not newer than the peer's last seen
    // sequence is ignored (duplicate or reordered delivery).
    // Messages naming this peer's own id are ignored: a
    // transport that echoes our own broadcast back must not
    // shadow the local table.
    [[nodiscard]] std::error_code deliver(const std::uint8_t* data,
                                          std::size_t size,
                                          std::int64_t now_ms);
    [[nodiscard]] std::error_code deliver(
        const std::vector<std::uint8_t>& msg, std::int64_t now_ms);

    // Every unexpired entry at now_ms, this peer's included,
    // sorted by (peer, key).
    [[nodiscard]] std::error_code entries(
        std::int64_t now_ms, std::vector<presence_entry>& out) const;
    // The peers holding at least one unexpired entry at
    // now_ms (this peer included when it has one), sorted.
    [[nodiscard]] std::error_code peers(
        std::int64_t now_ms, std::vector<std::uint64_t>& out) const;

private:
    struct impl;
    impl* impl_ = nullptr;
};

}  // namespace crdt
