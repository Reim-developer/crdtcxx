// Shared session checker for the libFuzzer harness
// (fuzz_session.cxx) and the corpus replay test. Returns true
// when every invariant holds for `data`/`size`.
//
// The input is a stream of session messages: repeated
// (u16 little-endian length, message bytes). Messages are
// delivered alternately to two sessions whose docs start with
// divergent edits; between deliveries the sessions pump each
// other (bounded). Invariants:
// - deliver() never crashes (ASan owns that in the fuzz
//   build), whatever the bytes;
// - dump() and save() succeed on both docs throughout;
// - if both sessions report converged, the dumps are equal
//   and neither doc has pending ops.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "crdtcxx/crdtcxx.hxx"

inline bool crdt_check_session(const std::uint8_t* data,
                               std::size_t size) {
    // Actor ids far from the recorded seeds' (1 and 2): the
    // stream's ops must arrive as foreign ops, never collide
    // with the checker docs' own op ids.
    crdt::doc a(1001), b(1002);
    if (a.put({}, "a", crdt::value{"alice"})) return false;
    if (a.put_counter({}, "n")) return false;
    if (a.increment({"n"}, 3)) return false;
    if (b.put({}, "b", crdt::value{"bob"})) return false;
    if (b.make_list({}, "items")) return false;

    crdt::sync_session sa(a), sb(b);
    if (sa.start() || sb.start()) return false;

    std::vector<std::uint8_t> msg;
    auto pump = [&]() -> bool {
        for (int round = 0; round < 50; ++round) {
            bool moved = false;
            while (sa.take_outgoing(msg)) {
                (void)sb.deliver(msg);
                moved = true;
            }
            while (sb.take_outgoing(msg)) {
                (void)sa.deliver(msg);
                moved = true;
            }
            if (sa.converged() && sb.converged()) return true;
            if (!moved) return true;
        }
        return true;
    };

    std::size_t pos = 0;
    bool to_a = true;
    while (pos + 2 <= size) {
        const std::size_t len =
            static_cast<std::size_t>(data[pos]) |
            (static_cast<std::size_t>(data[pos + 1]) << 8);
        pos += 2;
        if (len > size - pos) break;
        (void)(to_a ? sa.deliver(data + pos, len)
                    : sb.deliver(data + pos, len));
        to_a = !to_a;
        pos += len;
        if (!pump()) return false;
        std::string dump;
        if (a.dump(dump) || b.dump(dump)) return false;
    }
    if (!pump()) return false;

    if (sa.converged() && sb.converged()) {
        std::string da, db;
        if (a.dump(da) || b.dump(db)) return false;
        if (da != db) return false;
        if (a.pending_count() != 0 || b.pending_count() != 0)
            return false;
    }
    std::vector<std::uint8_t> saved;
    if (a.save(saved) || b.save(saved)) return false;
    return true;
}
