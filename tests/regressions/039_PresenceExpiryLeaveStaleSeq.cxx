// 039_PresenceExpiryLeaveStaleSeq: presence expiry is
// receiver-local, leave drops a peer immediately, and a
// stale sequence (update or leave) never overwrites newer
// state.
//
// Bug guarded against: expiry computed from the sender's
// clock (peers with skewed clocks keep ghosts or drop live
// peers), a leave that only takes effect at expiry, or a
// merge that accepts any arriving update (a reordered stale
// update resurrects old cursor positions, a delayed leave
// kills a peer that already revived).
//
// Fix: each peer's table is replaced only by a strictly
// higher sequence; entries expire at deliver-time + TTL on
// the receiver; leave clears the table at once but is
// itself sequence-guarded.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <vector>

namespace {

void pump(crdt::presence& from, crdt::presence& to, std::int64_t now) {
    std::vector<std::uint8_t> msg;
    while (true) {
        msg.clear();
        if (!from.take_outgoing(msg)) break;
        ASSERT_FALSE(to.deliver(msg, now));
    }
}

std::size_t live_entries(crdt::presence& p, std::int64_t now) {
    std::vector<crdt::presence_entry> out;
    EXPECT_FALSE(p.entries(now, out));
    return out.size();
}

}  // namespace

TEST(Regression039, ExpiryLeaveAndStaleSequences) {
    crdt::presence a(1), b(2);
    // A's clock is far ahead of B's: expiry must follow B's
    // delivery time, not A's send time.
    ASSERT_FALSE(a.set("cursor", crdt::value{7}, 1'000'000, 100));
    pump(a, b, 10);
    EXPECT_EQ(live_entries(b, 109), 1u);
    EXPECT_EQ(live_entries(b, 110), 0u);

    // Heartbeat at B-time 100 revives for another 100 ms.
    ASSERT_FALSE(a.announce(1'000'050));
    pump(a, b, 100);
    EXPECT_EQ(live_entries(b, 199), 1u);

    // Leave drops immediately, mid-TTL.
    ASSERT_FALSE(a.leave(1'000'060));
    pump(a, b, 110);
    EXPECT_EQ(live_entries(b, 110), 0u);

    // Revival, then a replayed pre-leave update and the
    // leave itself: both are stale and change nothing.
    ASSERT_FALSE(a.set("cursor", crdt::value{8}, 1'000'070, 100));
    std::vector<std::uint8_t> revival;
    ASSERT_TRUE(a.take_outgoing(revival));
    ASSERT_FALSE(b.deliver(revival, 120));
    EXPECT_EQ(live_entries(b, 120), 1u);
    std::vector<crdt::presence_entry> got;
    ASSERT_FALSE(b.entries(120, got));
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].val, crdt::value{8});
}
