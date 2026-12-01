// Sync: two docs exchanging bytes. A full save carries the whole
// op log; save_incremental sends only what the peer has not seen
// yet, as told by its state vector (actor -> highest lamport
// applied). Merge IS load: there is no separate merge call, and
// applying the same ops in any order converges.
//
// This example also shows the transport contract: the library does
// no I/O and no networking — sync is byte buffers in, byte buffers
// out, and the app brings the transport.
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
        std::fprintf(stderr, "sync: %s failed: %s\n", what,
                     ec.message().c_str());
        return false;
    }
    return true;
}

bool show(const char* who, crdt::doc& d) {
    std::string out;
    if (!check(d.dump(out), "dump")) return false;
    std::printf("%s: %s\n", who, out.c_str());
    return true;
}

}  // namespace

int main() {
    crdt::doc alice(1), bob(2);

    // Alice builds the note; Bob gets the full log.
    if (!check(alice.put({}, "title", crdt::value{"Shopping"}), "put")) return 1;
    if (!check(alice.make_list({}, "items"), "make_list")) return 1;
    if (!check(alice.insert(k("items"), 0, crdt::value{"milk"}), "insert")) return 1;
    std::vector<std::uint8_t> full;
    if (!check(alice.save(full), "save")) return 1;
    if (!check(bob.load(full), "load")) return 1;
    if (!show("bob after full sync", bob)) return 1;

    // Concurrent edits on both sides.
    if (!check(alice.insert(k("items"), 1, crdt::value{"eggs"}), "insert")) return 1;
    if (!check(bob.put({}, "tag", crdt::value{"weekly"}), "put")) return 1;

    // Incremental sync: each side asks the other for its state
    // vector first, then sends only the missing ops.
    std::map<std::uint64_t, std::uint64_t> alice_vec, bob_vec;
    if (!check(alice.state_vector(alice_vec), "state_vector")) return 1;
    if (!check(bob.state_vector(bob_vec), "state_vector")) return 1;
    std::vector<std::uint8_t> to_bob, to_alice;
    if (!check(alice.save_incremental(bob_vec, to_bob), "save_incremental")) return 1;
    if (!check(bob.save_incremental(alice_vec, to_alice), "save_incremental")) return 1;
    std::printf("incremental: alice->bob %zu bytes, bob->alice %zu bytes "
                "(full log is %zu bytes)\n",
                to_bob.size(), to_alice.size(), full.size());
    if (!check(bob.load(to_bob), "load")) return 1;
    if (!check(alice.load(to_alice), "load")) return 1;

    // Converged, and the logs are byte-identical: same ops, same order.
    if (!show("alice", alice) || !show("bob", bob)) return 1;
    std::vector<std::uint8_t> a_bytes, b_bytes;
    if (!check(alice.save(a_bytes), "save") || !check(bob.save(b_bytes), "save")) return 1;
    std::printf("logs byte-identical: %s\n", a_bytes == b_bytes ? "yes" : "no");
    if (a_bytes != b_bytes) return 1;

    // Ops can arrive out of order or twice: load() buffers what it
    // cannot apply yet and ignores duplicates. Carol gets Alice's
    // "eggs" insert first — its parent list has not arrived yet —
    // then the full log, then Bob's op, then the full log again.
    crdt::doc carol(3);
    if (!check(carol.load(to_bob), "load")) return 1;
    std::printf("carol pending after partial delivery: %zu op(s)\n",
                carol.pending_count());
    if (!check(carol.load(full), "load")) return 1;
    if (!check(carol.load(to_alice), "load")) return 1;
    if (!check(carol.load(full), "load")) return 1;  // duplicate: ignored
    if (!show("carol", carol)) return 1;
    return 0;
}
