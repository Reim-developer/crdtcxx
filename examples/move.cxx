// Example: list move. Two docs reorder a shared list
// concurrently — including moves that form a position
// cycle — exchange ops, and converge to the same order.
// Build and run:
//   cmake --build build --target crdtcxx_example_move
//   ./build/crdtcxx_example_move
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <string>
#include <vector>

namespace {

std::string dump_of(crdt::doc& d) {
    std::string s;
    if (d.dump(s)) return "<error>";
    return s;
}

bool sync(crdt::doc& from, crdt::doc& to) {
    crdt::state_vector v;
    if (to.state_vector(v)) return false;
    std::vector<std::uint8_t> bytes;
    if (from.save_incremental(v, bytes)) return false;
    return !to.load(bytes);
}

}  // namespace

int main() {
    crdt::doc a(1), b(2);
    if (a.make_list({}, "queue")) return 1;
    const char* names[] = {"ann", "bob", "cid", "dan"};
    for (int i = 0; i < 4; ++i)
        if (a.insert({"queue"}, static_cast<std::size_t>(i),
                     crdt::value{names[i]}))
            return 1;
    if (!sync(a, b)) return 1;
    std::printf("start:  %s\n", dump_of(a).c_str());

    // Concurrent moves: a sends ann to the back, b sends dan
    // to the front. The list is an insert chain (each element
    // after the previous), so moving ann behind dan forms a
    // position cycle; the deterministic cycle break resolves
    // it the same way on both docs.
    if (a.move({"queue"}, 0, 3)) return 1;
    if (b.move({"queue"}, 3, 0)) return 1;
    if (!sync(a, b) || !sync(b, a)) return 1;
    std::printf("merged: %s\n", dump_of(a).c_str());
    if (dump_of(a) != dump_of(b)) return 1;

    // A plain move: the visible element at index 0 ends at
    // index 2.
    if (a.move({"queue"}, 0, 2)) return 1;
    if (!sync(a, b)) return 1;
    std::printf("moved:  %s\n", dump_of(a).c_str());
    if (dump_of(a) != dump_of(b)) return 1;

    // Undo restores the previous anchor; redo re-applies.
    if (a.undo()) return 1;
    std::printf("undo:   %s\n", dump_of(a).c_str());
    if (a.redo()) return 1;
    std::printf("redo:   %s\n", dump_of(a).c_str());
    return dump_of(a) == dump_of(b) ? 0 : 1;
}
