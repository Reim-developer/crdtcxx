// Snapshots and compaction: shrink a long-lived log. snapshot()
// writes the doc's current applied state in one buffer; a peer
// that loads it holds exactly that state with an EMPTY op log —
// the snapshot is the new base. compact() prunes the log below a
// frontier every peer has passed; a peer behind the pruned
// frontier cannot use the log anymore and gets needs_snapshot
// instead of bytes, so the app sends it a snapshot.
//
// Note the trade-off the library documents: compact() frees the
// pruned ops, but the arena never shrinks — the real memory win
// is loading a snapshot into a fresh doc.
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace {

using crdt::path_segment;

crdt::path k(const char* a) { return {path_segment::key_of(a)}; }

bool check(const std::error_code& ec, const char* what) {
    if (ec) {
        std::fprintf(stderr, "snapshot: %s failed: %s\n", what,
                     ec.message().c_str());
        return false;
    }
    return true;
}

bool show(const char* who, crdt::doc& d) {
    std::string out;
    if (!check(d.dump(out), "dump")) return false;
    std::printf("%s: %s (%zu ops)\n", who, out.c_str(), d.op_count());
    return true;
}

}  // namespace

int main() {
    crdt::doc alice(1);

    if (!check(alice.put({}, "title", crdt::value{"Shopping"}), "put")) return 1;
    if (!check(alice.make_list({}, "items"), "make_list")) return 1;
    if (!check(alice.insert(k("items"), 0, crdt::value{"milk"}), "insert")) return 1;
    if (!check(alice.put_counter({}, "views"), "put_counter")) return 1;
    if (!check(alice.increment(k("views"), 5), "increment")) return 1;
    std::vector<std::uint8_t> log;
    if (!check(alice.save(log), "save")) return 1;
    if (!show("alice", alice)) return 1;

    // A snapshot of the same state is usually much smaller than the
    // log, and a peer that loads it starts from an empty log.
    std::vector<std::uint8_t> snap;
    if (!check(alice.snapshot(snap), "snapshot")) return 1;
    std::printf("log %zu bytes, snapshot %zu bytes\n", log.size(), snap.size());
    crdt::doc bob(2);
    if (!check(bob.load_snapshot(snap), "load_snapshot")) return 1;
    if (!show("bob from snapshot", bob)) return 1;

    // Compact Alice's log below her own state vector: every op is
    // pruned, so her next save is just the (empty) header.
    std::map<std::uint64_t, std::uint64_t> frontier;
    if (!check(alice.state_vector(frontier), "state_vector")) return 1;
    if (!check(alice.compact(frontier), "compact")) return 1;
    std::vector<std::uint8_t> pruned;
    if (!check(alice.save(pruned), "save")) return 1;
    std::printf("save after compact: %zu bytes\n", pruned.size());
    if (!show("alice after compact", alice)) return 1;

    // A late peer that never saw the log is behind the pruned
    // frontier: incremental sync refuses, and the app recovers by
    // sending the snapshot instead.
    crdt::doc late(3);
    std::map<std::uint64_t, std::uint64_t> empty_vec;
    std::vector<std::uint8_t> inc;
    const std::error_code ec = alice.save_incremental(empty_vec, inc);
    if (ec != crdt::make_error_code(crdt::errc::needs_snapshot)) {
        std::fprintf(stderr, "snapshot: expected needs_snapshot, got %s\n",
                     ec.message().c_str());
        return 1;
    }
    std::printf("late peer: needs_snapshot, sending snapshot instead\n");
    if (!check(late.load_snapshot(snap), "load_snapshot")) return 1;
    if (!show("late from snapshot", late)) return 1;
    return 0;
}
