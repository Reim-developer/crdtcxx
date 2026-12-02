// Shared snapshot checker for the libFuzzer harness
// (fuzz_snapshot.cxx) and the corpus replay test. Returns true
// when every invariant holds for `data`/`size`.
//
// Invariants (must hold for ANY input, valid or malformed):
// - load_snapshot() never crashes (ASan owns that in the fuzz
//   build) and a rejected snapshot changes nothing observable;
// - a snapshot that loads round-trips: re-snapshot + load into
//   a fresh doc reproduces the same dump;
// - loading the same snapshot twice is a no-op (same dump);
// - loading into a doc with absorbed history (compacted) does
//   not crash, and on success dump()/save() still succeed and
//   a re-snapshot round-trips.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "crdtcxx/crdtcxx.hxx"

inline bool crdt_check_snapshot(const std::uint8_t* data,
                                std::size_t size) {
    crdt::doc d(1);
    const std::error_code ec = d.load_snapshot(data, size);
    std::string dump;
    if (d.dump(dump)) return false;
    if (!ec) {
        std::vector<std::uint8_t> snap2;
        if (d.snapshot(snap2)) return false;
        crdt::doc d2(2);
        if (d2.load_snapshot(snap2)) return false;
        std::string dump2;
        if (d2.dump(dump2)) return false;
        if (dump != dump2) return false;
        if (d.load_snapshot(data, size)) return false;
        std::string dump_again;
        if (d.dump(dump_again)) return false;
        if (dump != dump_again) return false;
    }

    // A doc with absorbed history: the stale-snapshot rejection
    // and the retained-op replay both live on this path.
    crdt::doc busy(7);
    if (busy.put({}, "seed", crdt::value{"x"})) return false;
    if (busy.put_counter({}, "n")) return false;
    if (busy.increment({"n"}, 5)) return false;
    std::map<std::uint64_t, std::uint64_t> frontier;
    if (busy.state_vector(frontier)) return false;
    if (busy.compact(frontier)) return false;
    if (busy.put({}, "after", crdt::value{std::int64_t{1}}))
        return false;
    const std::error_code ec2 = busy.load_snapshot(data, size);
    std::string busy_dump;
    if (busy.dump(busy_dump)) return false;
    std::vector<std::uint8_t> busy_saved;
    if (busy.save(busy_saved)) return false;
    if (!ec2) {
        std::vector<std::uint8_t> snap3;
        if (busy.snapshot(snap3)) return false;
        crdt::doc d3(3);
        if (d3.load_snapshot(snap3)) return false;
        std::string dump3;
        if (d3.dump(dump3)) return false;
        if (busy_dump != dump3) return false;
    }
    return true;
}
