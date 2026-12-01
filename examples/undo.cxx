// Undo and redo: Ctrl+Z for a replicated document.
//
// undo() appends inverse ops to the op log — it never deletes
// history — so peers see ordinary ops and sync, save/load and
// patches work unchanged. One undo step is one local op, or one
// committed transaction group (a group undoes as a whole, never
// half). Only this doc's own ops are undoable.
//
// Each member inverts only when the visible state still reflects
// its effect: if a peer has since changed the same spot, the member
// is skipped and the peer's edit is never clobbered. The stacks are
// per-doc and local (never synced); a new local mutation clears the
// redo stack, a remote load does not; load_snapshot() and compact()
// clear both.
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <string>
#include <vector>

namespace {

using crdt::path_segment;

crdt::path k(const char* a) { return {path_segment::key_of(a)}; }
crdt::path at(const char* a, std::size_t i) {
    return {path_segment::key_of(a), path_segment::index_of(i)};
}

bool check(const std::error_code& ec, const char* what) {
    if (ec) {
        std::fprintf(stderr, "undo: %s failed: %s\n", what,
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

bool save_to(crdt::doc& d, std::vector<std::uint8_t>& out) {
    return check(d.save(out), "save");
}

}  // namespace

int main() {
    // One doc: a put undoes, redoes, and undoes again.
    crdt::doc d(1);
    if (!check(d.put({}, "x", crdt::value{std::int64_t{1}}), "put")) return 1;
    if (!show("after put", d)) return 1;
    if (!check(d.undo(), "undo")) return 1;
    if (!show("after undo", d)) return 1;
    if (!check(d.redo(), "redo")) return 1;
    if (!show("after redo", d)) return 1;
    if (!check(d.undo(), "undo")) return 1;
    if (!show("after second undo", d)) return 1;

    // A transaction group undoes as one step.
    crdt::transaction tx = d.begin_transaction();
    if (!check(tx.put({}, "a", crdt::value{std::int64_t{1}}), "tx put a")) return 1;
    if (!check(tx.put({}, "b", crdt::value{std::int64_t{2}}), "tx put b")) return 1;
    if (!check(tx.make_list({}, "l"), "tx make_list")) return 1;
    if (!check(tx.commit(), "commit")) return 1;
    if (!show("after group commit", d)) return 1;
    if (!check(d.undo(), "undo group")) return 1;
    if (!show("after group undo", d)) return 1;

    // Two docs: a peer's concurrent put wins, so my undo of my own
    // put is skipped and the peer's value survives. Both docs
    // converge after sync.
    crdt::doc alice(1);
    crdt::doc bob(2);
    if (!check(alice.put({}, "x", crdt::value{std::int64_t{1}}), "alice put")) return 1;
    if (!check(bob.put({}, "x", crdt::value{std::int64_t{2}}), "bob put")) return 1;
    std::vector<std::uint8_t> bytes;
    if (!save_to(alice, bytes)) return 1;
    if (!check(bob.load(bytes), "bob load")) return 1;
    if (!save_to(bob, bytes)) return 1;
    if (!check(alice.load(bytes), "alice load")) return 1;
    if (!show("alice after sync", alice)) return 1;
    const std::error_code ec = alice.undo();
    if (ec != crdt::make_error_code(crdt::errc::nothing_to_undo)) {
        std::fprintf(stderr, "undo: expected nothing_to_undo, got %s\n",
                     ec.message().c_str());
        return 1;
    }
    std::printf("alice undo: nothing_to_undo (bob's value survives)\n");
    if (!show("alice after undo", alice)) return 1;

    // Two docs: undoing a list remove restores the element with its
    // original identity, so a peer's concurrent edit inside the
    // removed subtree reappears.
    crdt::doc carol(1);
    crdt::doc dave(2);
    if (!check(carol.make_list({}, "items"), "carol make_list")) return 1;
    if (!check(carol.make_map_at(k("items"), 0), "carol make_map_at")) return 1;
    if (!save_to(carol, bytes)) return 1;
    if (!check(dave.load(bytes), "dave load")) return 1;
    if (!check(carol.remove(at("items", 0)), "carol remove")) return 1;
    if (!check(dave.put(at("items", 0), "name", crdt::value{"x"}), "dave put")) return 1;
    if (!check(carol.undo(), "carol undo remove")) return 1;
    if (!save_to(carol, bytes)) return 1;
    if (!check(dave.load(bytes), "dave load")) return 1;
    if (!save_to(dave, bytes)) return 1;
    if (!check(carol.load(bytes), "carol load")) return 1;
    if (!show("carol after sync", carol)) return 1;
    if (!show("dave after sync", dave)) return 1;
    return 0;
}
