// Shared presence checker for the libFuzzer harness
// (fuzz_presence.cxx) and the corpus replay test. Returns
// true when every invariant holds for `data`/`size`.
//
// The input is a stream of presence messages: repeated
// (u16 little-endian length, message bytes), delivered
// alternately to two presences at increasing fake times.
// Invariants:
// - deliver() never crashes (ASan owns that in the fuzz
//   build), whatever the bytes;
// - entries() and peers() succeed throughout, entries are
//   sorted by (peer, key), and peers() names exactly the
//   peers entries() reports;
// - delivering the same message twice changes nothing the
//   second time (the sequence rule makes delivery
//   idempotent);
// - a message one presence queues, delivered to the other,
//   makes the receiver report the sender's entries.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "crdtcxx/crdtcxx.hxx"

inline bool crdt_check_presence(const std::uint8_t* data,
                                std::size_t size) {
    crdt::presence a(1001), b(1002);
    if (a.set("cursor", crdt::value{1}, 0, 100000)) return false;
    if (b.set("cursor", crdt::value{2}, 0, 100000)) return false;

    const auto consistent = [](crdt::presence& p, std::int64_t now) {
        std::vector<crdt::presence_entry> entries;
        if (p.entries(now, entries)) return false;
        std::vector<std::uint64_t> peers;
        if (p.peers(now, peers)) return false;
        std::vector<std::uint64_t> from_entries;
        for (const crdt::presence_entry& e : entries) {
            if (e.val.type() == crdt::value::kind::map ||
                e.val.type() == crdt::value::kind::list ||
                e.val.type() == crdt::value::kind::counter)
                return false;
            if (from_entries.empty() || from_entries.back() != e.peer)
                from_entries.push_back(e.peer);
        }
        if (!std::is_sorted(entries.begin(), entries.end(),
                            [](const crdt::presence_entry& x,
                               const crdt::presence_entry& y) {
                                return x.peer != y.peer ? x.peer < y.peer
                                                        : x.key < y.key;
                            }))
            return false;
        return from_entries == peers;
    };

    std::size_t pos = 0;
    std::int64_t now = 0;
    bool to_a = false;
    while (pos + 2 <= size) {
        const std::size_t len =
            static_cast<std::size_t>(data[pos]) |
            (static_cast<std::size_t>(data[pos + 1]) << 8);
        pos += 2;
        if (len > size - pos) break;
        crdt::presence& dst = to_a ? a : b;
        to_a = !to_a;
        now += 10;
        std::vector<crdt::presence_entry> before;
        if (dst.entries(now, before)) return false;
        (void)dst.deliver(data + pos, len, now);
        std::vector<crdt::presence_entry> after_once;
        if (dst.entries(now, after_once)) return false;
        (void)dst.deliver(data + pos, len, now);
        std::vector<crdt::presence_entry> after_twice;
        if (dst.entries(now, after_twice)) return false;
        if (after_once != after_twice) return false;
        if (!consistent(dst, now)) return false;
        pos += len;
    }
    // Loopback: whatever A announces, a peer with no history
    // for A's id must report. (B itself may legitimately
    // hold a higher-sequence table for A's id from the fuzz
    // stream — a forged update naming A's id shadows the
    // real one under the sequence rule, which is the
    // documented trusted-peer boundary, not a codec bug.)
    if (a.announce(now)) return false;
    crdt::presence c(1003);
    std::vector<std::uint8_t> msg;
    while (true) {
        msg.clear();
        if (!a.take_outgoing(msg)) break;
        if (c.deliver(msg, now)) return false;
    }
    std::vector<crdt::presence_entry> c_entries;
    if (c.entries(now, c_entries)) return false;
    bool saw_a = false;
    for (const crdt::presence_entry& e : c_entries)
        if (e.peer == a.self_id() && e.key == "cursor" &&
            e.val == crdt::value{1})
            saw_a = true;
    if (!saw_a) return false;
    return consistent(a, now) && consistent(b, now) &&
           consistent(c, now);
}
