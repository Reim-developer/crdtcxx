// Transactions: stage several mutations, then apply them as ONE
// atomic group with commit(). Any failure fails the whole commit
// and the doc is unchanged; destroying a transaction without
// commit discards what was staged.
//
// Reads on the doc see the PRE-transaction state — a transaction
// has no read-your-writes — and on a peer the group is atomic too:
// a peer with only part of a group observes nothing of it until
// every member arrives.
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <string>

namespace {

using crdt::path_segment;

crdt::path k(const char* a) { return {path_segment::key_of(a)}; }

bool check(const std::error_code& ec, const char* what) {
    if (ec) {
        std::fprintf(stderr, "transaction: %s failed: %s\n", what,
                     ec.message().c_str());
        return false;
    }
    return true;
}

bool show(crdt::doc& d) {
    std::string out;
    if (!check(d.dump(out), "dump")) return false;
    std::printf("%s\n", out.c_str());
    return true;
}

}  // namespace

int main() {
    crdt::doc d;

    // Stage three ops, then commit them as one group.
    crdt::transaction tx = d.begin_transaction();
    if (!check(tx.put({}, "title", crdt::value{"Shopping"}), "put")) return 1;
    if (!check(tx.make_list({}, "items"), "make_list")) return 1;
    if (!check(tx.insert(k("items"), 0, crdt::value{"milk"}), "insert")) return 1;
    // Still nothing visible: staging applies nothing.
    if (!show(d)) return 1;  // {}
    if (!check(tx.commit(), "commit")) return 1;
    if (!show(d)) return 1;  // {"items":["milk"],"title":"Shopping"}

    // Destroy without commit: the staged op is discarded.
    {
        crdt::transaction tx2 = d.begin_transaction();
        if (!check(tx2.put({}, "title", crdt::value{"Discarded"}), "put")) return 1;
    }
    if (!show(d)) return 1;  // {"items":["milk"],"title":"Shopping"}
    return 0;
}
