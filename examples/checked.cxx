// Checked API: the fail-fast layer over the error_code core.
//
// Shows checked_doc, whose methods return values directly and
// throw std::system_error on failure — for code where a failed
// mutation means the program is wrong, not that the input was.
// The one call that handles untrusted bytes (load of a peer's
// buffer) still goes through raw() and checks the code locally.
#include <crdtcxx/crdtcxx.hxx>

#include <cstdint>
#include <iostream>
#include <vector>

int main() {
    crdt::checked_doc notes(1);
    notes.make_list({}, "notes");
    notes.insert({"notes"}, 0, "first");
    notes.insert({"notes"}, 1, "second");
    std::cout << "notes: " << notes.dump() << '\n';

    // A bad path is a bug in this program: it throws.
    try {
        notes.put({"nope"}, "x", crdt::value{std::int64_t{1}});
        std::cerr << "expected a throw\n";
        return 1;
    } catch (const std::system_error& e) {
        std::cout << "bad path threw: " << e.what() << '\n';
    }

    // Bytes from a peer are untrusted input: check the code.
    crdt::checked_doc peer(2);
    const std::vector<std::uint8_t> delta =
        notes.save_incremental(peer.state_vector());
    if (std::error_code ec = peer.raw().load(delta)) {
        std::cerr << "sync failed: " << ec.message() << '\n';
        return 1;
    }
    std::cout << "peer:  " << peer.dump() << '\n';
    return peer.dump() == notes.dump() ? 0 : 1;
}
