// Counters: a PN-counter shared by two docs. Each side increments
// its own replica; after sync both hold the sum of all increments,
// even when the increments happened concurrently.
//
// A counter is a distinct value kind (counter(13) in dump output),
// never a plain int: only increment() changes it, and increments
// commute, so concurrent increments never overwrite each other.
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <string>
#include <vector>

namespace {

using crdt::path_segment;

crdt::path k(const char* a) { return {path_segment::key_of(a)}; }

bool check(const std::error_code& ec, const char* what) {
    if (ec) {
        std::fprintf(stderr, "counter: %s failed: %s\n", what,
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

    if (!check(alice.put_counter({}, "likes"), "put_counter")) return 1;
    if (!check(alice.increment(k("likes"), 3), "increment")) return 1;

    // Bob receives the counter, then increments it himself.
    std::vector<std::uint8_t> bytes;
    if (!check(alice.save(bytes), "save")) return 1;
    if (!check(bob.load(bytes), "load")) return 1;
    if (!check(bob.increment(k("likes"), 2), "increment")) return 1;

    // Alice receives Bob's increment: 3 + 2, not 2 overwriting 3.
    std::vector<std::uint8_t> back;
    if (!check(bob.save(back), "save")) return 1;
    if (!check(alice.load(back), "load")) return 1;
    if (!show("alice", alice) || !show("bob", bob)) return 1;  // {"likes":counter(5)}

    // A negative increment subtracts; the value clamps at int64 range.
    if (!check(alice.increment(k("likes"), -1), "increment")) return 1;
    if (!show("alice", alice)) return 1;  // {"likes":counter(4)}
    return 0;
}
