// Shared input checker for the libFuzzer harness (fuzz_decode.cxx) and
// the corpus replay test (corpus_replay.cxx). Returns true when every
// invariant holds for `data`/`size`.
//
// Invariants (must hold for ANY input, valid or malformed):
// - load() never crashes (ASan owns that in the fuzz build);
// - after load, dump() and save() succeed;
// - save_incremental() with an empty state vector equals save() byte for
//   byte (an empty vector means "the peer has nothing");
// - re-loading the saved bytes into a fresh doc reproduces the same dump;
// - loading the same input twice is a no-op (op_count unchanged).
// - load_snapshot() never crashes; a snapshot that loads must
//   round-trip (dump identical after re-snapshot + load), and
//   loading the same snapshot twice is a no-op.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "crdtcxx/crdtcxx.hxx"

inline bool crdt_check_input(const std::uint8_t* data, std::size_t size) {
    crdt::doc d(1);
    (void)d.load(data, size);
    std::string dump;
    if (d.dump(dump)) return false;
    std::vector<std::uint8_t> saved;
    if (d.save(saved)) return false;
    std::map<std::uint64_t, std::uint64_t> empty_vec;
    std::vector<std::uint8_t> inc;
    if (d.save_incremental(empty_vec, inc)) return false;
    if (inc != saved) return false;
    crdt::doc d2(2);
    if (d2.load(saved)) return false;
    std::string dump2;
    if (d2.dump(dump2)) return false;
    if (dump != dump2) return false;
    const std::size_t before = d.op_count();
    (void)d.load(data, size);
    if (d.op_count() != before) return false;
    // Snapshot bytes: load_snapshot must not crash, and a snapshot
    // that loads must round-trip (re-snapshot + load gives the same
    // dump), and loading the same snapshot twice is a no-op.
    crdt::doc d3(3);
    const std::error_code snap_ec = d3.load_snapshot(data, size);
    if (!snap_ec) {
        std::string dump3;
        if (d3.dump(dump3)) return false;
        std::vector<std::uint8_t> snap2;
        if (d3.snapshot(snap2)) return false;
        crdt::doc d4(4);
        if (d4.load_snapshot(snap2)) return false;
        std::string dump4;
        if (d4.dump(dump4)) return false;
        if (dump3 != dump4) return false;
        if (d3.load_snapshot(data, size)) return false;
        std::string dump3b;
        if (d3.dump(dump3b)) return false;
        if (dump3 != dump3b) return false;
    }
    return true;
}
