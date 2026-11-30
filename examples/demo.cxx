// crdtcxx demo: two peers editing one shared note, then syncing.
//
// Alice writes the note and shares it with Bob. They edit concurrently
// (Alice appends a line and bumps the view counter; Bob inserts a line
// at the top and tags the note), then exchange incremental updates.
// Both replicas converge to the same document, byte for byte.
#include "crdtcxx/crdtcxx.hxx"

#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace {

using crdt::path_segment;

crdt::path k(const char* a) { return {path_segment::key_of(a)}; }

bool check(const std::error_code& ec, const char* what) {
    if (ec) {
        std::fprintf(stderr, "demo: %s failed: %s\n", what, ec.message().c_str());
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
    crdt::doc alice, bob;

    // Alice writes the note.
    if (!check(alice.put({}, "title", crdt::value{"Shopping"}), "put title")) return 1;
    if (!check(alice.make_list({}, "lines"), "make_list")) return 1;
    if (!check(alice.insert(k("lines"), 0, crdt::value{"milk"}), "insert")) return 1;
    if (!check(alice.insert(k("lines"), 1, crdt::value{"bread"}), "insert")) return 1;
    if (!check(alice.put_counter({}, "views"), "put_counter")) return 1;

    // Bob receives the whole log and now holds the same note.
    std::vector<std::uint8_t> bytes;
    if (!check(alice.save(bytes), "save")) return 1;
    if (!check(bob.load(bytes), "load")) return 1;
    std::printf("after first sync:\n");
    if (!show("alice", alice) || !show("bob", bob)) return 1;

    // Concurrent edits: Alice appends a line and counts a view; Bob
    // inserts a line at the top and tags the note.
    if (!check(alice.insert(k("lines"), 2, crdt::value{"eggs"}), "insert")) return 1;
    if (!check(alice.increment(k("views"), 1), "increment")) return 1;
    if (!check(bob.insert(k("lines"), 0, crdt::value{"coffee"}), "insert")) return 1;
    if (!check(bob.put({}, "tag", crdt::value{"weekly"}), "put tag")) return 1;

    // Incremental sync both ways: each side sends only what the other
    // has not seen yet (the state vector says what the peer already has).
    std::map<std::uint64_t, std::uint64_t> alice_vec, bob_vec;
    if (!check(alice.state_vector(alice_vec), "state_vector")) return 1;
    if (!check(bob.state_vector(bob_vec), "state_vector")) return 1;
    std::vector<std::uint8_t> to_bob, to_alice;
    if (!check(alice.save_incremental(bob_vec, to_bob), "save_incremental")) return 1;
    if (!check(bob.save_incremental(alice_vec, to_alice), "save_incremental")) return 1;
    std::printf("incremental: alice->bob %zu bytes, bob->alice %zu bytes "
                "(full log is %zu bytes)\n",
                to_bob.size(), to_alice.size(), bytes.size());
    if (!check(bob.load(to_bob), "load")) return 1;
    if (!check(alice.load(to_alice), "load")) return 1;

    // Converged: same visible state, same bytes.
    std::printf("after incremental sync:\n");
    if (!show("alice", alice) || !show("bob", bob)) return 1;
    std::vector<std::uint8_t> a_bytes, b_bytes;
    if (!check(alice.save(a_bytes), "save") || !check(bob.save(b_bytes), "save")) return 1;
    std::printf("logs byte-identical: %s\n", a_bytes == b_bytes ? "yes" : "no");
    if (a_bytes != b_bytes) return 1;

    // Persistence: the whole log round-trips through bytes.
    crdt::doc restored;
    if (!check(restored.load(a_bytes), "load")) return 1;
    std::printf("restored from disk: ");
    if (!show("disk", restored)) return 1;
    return 0;
}
