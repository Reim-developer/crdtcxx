// 025_SessionPendingNudgeLoop: a session with pending ops and
// equal state vectors re-announced forever.
//
// Bug: sync_session::recompute re-queued a hello on every call
// when the vectors were equal but ops were still pending (the
// nudge that makes the peer resend its update batch). The
// nudge had no deduplication, so take_outgoing() — which
// refreshes the queue before draining — always found another
// hello to return and a pump loop never quiesced. An honest
// peer cannot create this state (pending ops imply the peer's
// vector is ahead), but adversarial bytes can: an update
// carrying an op whose predecessor nobody sent pends while
// both vectors stay equal. The session fuzz harness hung on
// exactly this.
//
// Fix: the pending nudge fires once per (my vector, peer
// vector) pair. If the resent batch still cannot resolve the
// pending ops, the session goes quiet until a vector changes.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace {

std::string dump_of(crdt::doc& d) {
    std::string out;
    EXPECT_FALSE(d.dump(out));
    return out;
}

}  // namespace

TEST(Regression025, PendingOpsDoNotSpinThePump) {
    crdt::doc alice(1), bob(2);
    ASSERT_FALSE(alice.put({}, "note", crdt::value{"hello"}));
    crdt::sync_session sa(alice), sb(bob);
    ASSERT_FALSE(sa.start());
    ASSERT_FALSE(sb.start());
    std::vector<std::uint8_t> msg;
    for (int round = 0; round < 50; ++round) {
        while (sa.take_outgoing(msg)) ASSERT_FALSE(sb.deliver(msg));
        while (sb.take_outgoing(msg)) ASSERT_FALSE(sa.deliver(msg));
        if (sa.converged() && sb.converged()) break;
    }
    ASSERT_TRUE(sa.converged() && sb.converged());

    // Adversarial update: an op whose chain predecessor was
    // never sent. It pends in Alice's doc while both state
    // vectors stay equal.
    crdt::doc carol(9);
    ASSERT_FALSE(carol.make_list({}, "items"));
    ASSERT_FALSE(carol.insert({crdt::path_segment::key_of("items")}, 0,
                              crdt::value{"x"}));
    std::map<std::uint64_t, std::uint64_t> past_first{{9, 1}};
    std::vector<std::uint8_t> orphan;
    ASSERT_FALSE(carol.save_incremental(past_first, orphan));
    std::vector<std::uint8_t> update;
    update.push_back(2);  // session update kind
    update.insert(update.end(), orphan.begin(), orphan.end());
    ASSERT_FALSE(sa.deliver(update));
    ASSERT_EQ(alice.pending_count(), 1u);
    EXPECT_FALSE(sa.converged());

    // The pump must quiesce: bounded messages, then nothing
    // left to send, even though the session cannot converge.
    int sent = 0;
    for (int round = 0; round < 50; ++round) {
        bool moved = false;
        while (sa.take_outgoing(msg)) {
            ASSERT_FALSE(sb.deliver(msg));
            moved = true;
            ASSERT_LT(++sent, 100) << "pump is spinning";
        }
        while (sb.take_outgoing(msg)) {
            ASSERT_FALSE(sa.deliver(msg));
            moved = true;
            ASSERT_LT(++sent, 100) << "pump is spinning";
        }
        if (!moved) break;
    }
    EXPECT_FALSE(sa.take_outgoing(msg));
    EXPECT_FALSE(sb.take_outgoing(msg));
    EXPECT_FALSE(sa.converged());

    // Once the missing predecessor arrives, the pending op
    // resolves and the session converges again.
    std::vector<std::uint8_t> full;
    ASSERT_FALSE(carol.save(full));
    std::vector<std::uint8_t> full_update;
    full_update.push_back(2);
    full_update.insert(full_update.end(), full.begin(), full.end());
    ASSERT_FALSE(sa.deliver(full_update));
    EXPECT_EQ(alice.pending_count(), 0u);
    for (int round = 0; round < 50; ++round) {
        while (sa.take_outgoing(msg)) ASSERT_FALSE(sb.deliver(msg));
        while (sb.take_outgoing(msg)) ASSERT_FALSE(sa.deliver(msg));
        if (sa.converged() && sb.converged()) break;
    }
    EXPECT_TRUE(sa.converged() && sb.converged());
    EXPECT_EQ(dump_of(alice), dump_of(bob));
}
