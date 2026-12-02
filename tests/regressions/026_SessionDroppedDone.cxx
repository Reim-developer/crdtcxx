// 026_SessionDroppedDone: a lost done message deadlocked the
// session exchange.
//
// Bug: sync_session deduplicated its done message with
// done_sent_for_ and never cleared it. If the done was lost
// in transit, the sender saw equal vectors and sent nothing
// more, while the peer waited for a done that had already
// left. Re-announcing with start() did not help: it cleared
// the update and snapshot markers but not the done marker,
// so the deadlock survived restarts. Found by the
// differential probe's chaotic session pipe (seeds 13 and 35
// failed to converge).
//
// Fix: a received hello and a start() re-announce both clear
// done_sent_for_ (start() also forgets the peer's done), so
// the next recompute re-sends done when the vectors agree.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

namespace {

std::string dump_of(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

// Pump until the pipe runs dry. Returns the message count.
int pump_dry(crdt::sync_session& a, crdt::sync_session& b) {
    std::vector<std::uint8_t> msg;
    int sent = 0;
    for (int round = 0; round < 50; ++round) {
        bool moved = false;
        while (a.take_outgoing(msg)) {
            EXPECT_FALSE(b.deliver(msg));
            moved = true;
            ++sent;
        }
        while (b.take_outgoing(msg)) {
            EXPECT_FALSE(a.deliver(msg));
            moved = true;
            ++sent;
        }
        if (!moved) break;
    }
    return sent;
}

}  // namespace

TEST(Regression026, DroppedDoneRecoversOnReannounce) {
    crdt::doc alice(1), bob(2);
    ASSERT_FALSE(alice.put({}, "note", crdt::value{"hello"}));
    crdt::sync_session sa(alice), sb(bob);
    ASSERT_FALSE(sa.start());
    ASSERT_FALSE(sb.start());

    // Deliver everything except Alice's done, which is lost.
    std::vector<std::uint8_t> msg;
    bool dropped_done = false;
    for (int round = 0; round < 50; ++round) {
        bool moved = false;
        while (sa.take_outgoing(msg)) {
            moved = true;
            if (msg[0] == 4 && !dropped_done) {
                dropped_done = true;  // lost in transit
                continue;
            }
            ASSERT_FALSE(sb.deliver(msg));
        }
        while (sb.take_outgoing(msg)) {
            moved = true;
            ASSERT_FALSE(sa.deliver(msg));
        }
        if (!moved) break;
    }
    ASSERT_TRUE(dropped_done);
    // Alice saw Bob's done and converged; Bob never saw
    // Alice's and cannot.
    EXPECT_TRUE(sa.converged());
    EXPECT_FALSE(sb.converged());

    // Re-announcing must restart the exchange and recover.
    ASSERT_FALSE(sb.start());
    pump_dry(sa, sb);
    EXPECT_TRUE(sa.converged());
    EXPECT_TRUE(sb.converged());
    EXPECT_EQ(dump_of(alice), dump_of(bob));
}
