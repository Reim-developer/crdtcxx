// Text: a node whose characters merge individually. Two peers
// inserting at the same position concurrently both survive —
// neither insert overwrites the other — and a delete tombstones
// only the characters that existed when it was created.
//
// A text node reads back as a plain string via get()/dump(); it is
// not a value kind. Indices and lengths are Unicode scalar values
// (code points), never byte indices.
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <string>
#include <vector>

namespace {

using crdt::path_segment;

crdt::path k(const char* a) { return {path_segment::key_of(a)}; }

bool check(const std::error_code& ec, const char* what) {
    if (ec) {
        std::fprintf(stderr, "text: %s failed: %s\n", what,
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
    // Fixed actor ids, so the merge order below is deterministic.
    crdt::doc alice(1), bob(2);

    if (!check(alice.make_text({}, "body"), "make_text")) return 1;
    if (!check(alice.insert_text(k("body"), 0, "Hello"), "insert_text")) return 1;

    std::vector<std::uint8_t> bytes;
    if (!check(alice.save(bytes), "save")) return 1;
    if (!check(bob.load(bytes), "load")) return 1;

    // Concurrent inserts at the same position: Alice appends
    // " world", Bob inserts ", brave new" at the same spot. Both
    // survive the merge.
    if (!check(alice.insert_text(k("body"), 5, " world"), "insert_text")) return 1;
    if (!check(bob.insert_text(k("body"), 5, ", brave new"), "insert_text")) return 1;
    std::vector<std::uint8_t> to_bob, to_alice;
    if (!check(alice.save(to_bob), "save")) return 1;
    if (!check(bob.save(to_alice), "save")) return 1;
    if (!check(bob.load(to_bob), "load")) return 1;
    if (!check(alice.load(to_alice), "load")) return 1;
    if (!show("alice", alice) || !show("bob", bob)) return 1;

    // Both runs are in the merged text, whichever order they land in.
    std::string merged;
    if (!check(alice.dump(merged), "dump")) return 1;
    if (merged.find("Hello") == std::string::npos ||
        merged.find(" world") == std::string::npos ||
        merged.find(", brave new") == std::string::npos) {
        std::fprintf(stderr, "text: merged text lost an insert: %s\n",
                     merged.c_str());
        return 1;
    }

    // Delete the first five characters ("Hello"); the rest stays.
    if (!check(alice.delete_text(k("body"), 0, 5), "delete_text")) return 1;
    if (!show("alice", alice)) return 1;
    return 0;
}
