// Sync sessions: let the library drive the convergence loop.
//
// Two docs edit offline, then sync through sessions over an
// in-memory pipe. The app only moves byte buffers between the
// sessions; the sessions exchange state vectors, send what the
// peer lacks, and stop when both sides agree. The pipe here
// duplicates every third message to show that delivery does
// not need to be exactly-once.
#include <crdtcxx/crdtcxx.hxx>

#include <cstdio>
#include <string>
#include <vector>

namespace {

bool check(const std::error_code& ec, const char* what) {
    if (ec) {
        std::fprintf(stderr, "sync_session: %s failed: %s\n", what,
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
    if (!check(alice.put({}, "note", crdt::value{"hello"}), "put"))
        return 1;
    if (!check(alice.put_counter({}, "views"), "put_counter"))
        return 1;
    if (!check(bob.put({}, "tag", crdt::value{"weekly"}), "put"))
        return 1;

    crdt::sync_session sa(alice), sb(bob);
    if (!check(sa.start(), "start") || !check(sb.start(), "start"))
        return 1;

    // The pipe: drain both sessions, deliver to the peer,
    // duplicating every third message. Repeat until both
    // sessions report convergence.
    std::vector<std::uint8_t> msg;
    int sent = 0;
    for (int round = 0; round < 100; ++round) {
        while (sa.take_outgoing(msg)) {
            if (!check(sb.deliver(msg), "deliver")) return 1;
            if (++sent % 3 == 0 && !check(sb.deliver(msg), "deliver"))
                return 1;
        }
        while (sb.take_outgoing(msg)) {
            if (!check(sa.deliver(msg), "deliver")) return 1;
            if (++sent % 3 == 0 && !check(sa.deliver(msg), "deliver"))
                return 1;
        }
        if (sa.converged() && sb.converged()) break;
    }
    if (!sa.converged() || !sb.converged()) return 1;
    std::printf("converged after %d messages\n", sent);
    if (!show("alice", alice) || !show("bob", bob)) return 1;

    // A converged session stays usable: edit, pump again.
    if (!check(alice.increment({"views"}, 5), "increment")) return 1;
    for (int round = 0; round < 100 && !(sa.converged() && sb.converged()); ++round) {
        while (sa.take_outgoing(msg))
            if (!check(sb.deliver(msg), "deliver")) return 1;
        while (sb.take_outgoing(msg))
            if (!check(sa.deliver(msg), "deliver")) return 1;
    }
    if (!sa.converged() || !sb.converged()) return 1;
    if (!show("alice", alice) || !show("bob", bob)) return 1;
    return 0;
}
