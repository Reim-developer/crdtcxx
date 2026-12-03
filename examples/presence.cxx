// Example: presence. Two peers exchange ephemeral cursor
// state over a loopback; entries expire on a fake clock and
// a leave drops a peer at once. Presence is not stored in
// any doc and never persists.
// Build and run:
//   cmake --build build --target crdtcxx_example_presence
//   ./build/crdtcxx_example_presence
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <vector>

namespace {

// Move every queued message from `from` to `to`.
bool pump(crdt::presence& from, crdt::presence& to, std::int64_t now) {
    std::vector<std::uint8_t> msg;
    while (true) {
        msg.clear();
        if (!from.take_outgoing(msg)) return true;
        if (to.deliver(msg, now)) return false;
    }
}

bool show(crdt::presence& p, std::int64_t now, const char* label) {
    std::vector<crdt::presence_entry> entries;
    if (p.entries(now, entries)) return false;
    std::printf("%s (t=%lld):", label, static_cast<long long>(now));
    for (const crdt::presence_entry& e : entries) {
        std::printf(" [peer %llu %s=",
                    static_cast<unsigned long long>(e.peer),
                    e.key.c_str());
        if (e.val.type() == crdt::value::kind::integer)
            std::printf("%lld", static_cast<long long>(
                                     std::get<std::int64_t>(e.val.data)));
        else if (e.val.type() == crdt::value::kind::string)
            std::printf("%s", std::get<std::string>(e.val.data).c_str());
        std::printf("]");
    }
    std::printf("\n");
    return true;
}

}  // namespace

int main() {
    crdt::presence ann(1), bob(2);

    // Both peers publish a cursor; entries live 5 seconds
    // past delivery on the receiver.
    if (ann.set("cursor", crdt::value{120}, 0, 5000)) return 1;
    if (ann.set("name", crdt::value{"ann"}, 0, 5000)) return 1;
    if (bob.set("cursor", crdt::value{40}, 0, 5000)) return 1;
    if (!pump(ann, bob, 100) || !pump(bob, ann, 100)) return 1;
    if (!show(bob, 200, "bob sees")) return 1;

    // Ann heartbeats at t=4000, refreshing her entries on
    // bob; bob stays silent, so his cursor expires at 5100
    // (delivered at 100 + 5000).
    if (ann.announce(4000)) return 1;
    if (!pump(ann, bob, 4000)) return 1;
    if (!show(bob, 5200, "bob sees")) return 1;

    // Bob leaves: ann drops him immediately, mid-TTL.
    if (bob.leave(5300)) return 1;
    if (!pump(bob, ann, 5300)) return 1;
    std::vector<std::uint64_t> peers;
    if (ann.peers(5300, peers)) return 1;
    std::printf("ann peers after bob leaves: %zu (herself only)\n",
                peers.size());
    return peers.size() == 1 && peers[0] == ann.self_id() ? 0 : 1;
}
