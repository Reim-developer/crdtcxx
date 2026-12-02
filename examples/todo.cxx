// Todo list: two devices edit the same list offline, then sync.
//
// Shows the local-first shape of the API: each device holds its
// own doc and edits without coordination, sync sends only the
// ops the other side is missing (state_vector +
// save_incremental), and after syncing both ways the two docs
// hold the identical list — no item lost, no conflict to
// resolve by hand.
#include <crdtcxx/crdtcxx.hxx>

#include <cstdint>
#include <iostream>
#include <map>
#include <string>
#include <vector>

namespace {

// Send everything `to` is missing from `from`.
bool sync(crdt::doc& from, crdt::doc& to) {
    std::map<std::uint64_t, std::uint64_t> seen;
    if (to.state_vector(seen)) return false;
    std::vector<std::uint8_t> delta;
    if (from.save_incremental(seen, delta)) return false;
    return !to.load(delta);
}

std::string dump_of(const crdt::doc& d) {
    std::string text;
    if (d.dump(text)) return "<dump failed>";
    return text;
}

}  // namespace

int main() {
    crdt::doc phone(1);
    crdt::doc laptop(2);

    // Phone starts the list and shares it.
    if (phone.make_list({}, "todos")) return 1;
    if (phone.insert({"todos"}, 0, "buy milk")) return 1;
    if (phone.insert({"todos"}, 1, "book a flight")) return 1;
    if (!sync(phone, laptop)) return 1;

    // Both devices add an item while offline.
    if (phone.insert({"todos"}, 2, "call mom")) return 1;
    if (laptop.insert({"todos"}, 0, "submit the report")) return 1;

    // Back online: sync both ways. Nothing is lost.
    if (!sync(phone, laptop)) return 1;
    if (!sync(laptop, phone)) return 1;

    const std::string phone_list = dump_of(phone);
    const std::string laptop_list = dump_of(laptop);
    std::cout << "phone:  " << phone_list << '\n';
    std::cout << "laptop: " << laptop_list << '\n';
    if (phone_list != laptop_list) {
        std::cerr << "the two devices diverged\n";
        return 1;
    }
    return 0;
}
