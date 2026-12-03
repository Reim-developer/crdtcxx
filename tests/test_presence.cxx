// Presence: ephemeral per-peer state — set/remove/announce,
// expiry, leave/revival, sequence rules, malformed input.
#include <crdtcxx/crdtcxx.hxx>

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

// Move every queued message from `from` to `to` at time `now`.
void pump(crdt::presence& from, crdt::presence& to, std::int64_t now) {
    std::vector<std::uint8_t> msg;
    while (true) {
        msg.clear();
        if (!from.take_outgoing(msg)) break;
        ASSERT_FALSE(to.deliver(msg, now));
    }
}

std::vector<crdt::presence_entry> entries_of(crdt::presence& p,
                                             std::int64_t now) {
    std::vector<crdt::presence_entry> out;
    EXPECT_FALSE(p.entries(now, out));
    return out;
}

}  // namespace

TEST(Presence, SetAndDeliver) {
    crdt::presence a(1), b(2);
    ASSERT_FALSE(a.set("cursor", crdt::value{42}, 1000, 5000));
    ASSERT_FALSE(a.set("name", crdt::value{"ann"}, 1000, 5000));
    pump(a, b, 1100);
    const auto got = entries_of(b, 1200);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].peer, 1u);
    EXPECT_EQ(got[0].key, "cursor");
    EXPECT_EQ(got[0].val, crdt::value{42});
    EXPECT_EQ(got[1].key, "name");
    EXPECT_EQ(got[1].val, crdt::value{"ann"});
    // Own entries are visible locally too.
    EXPECT_EQ(entries_of(a, 1200).size(), 2u);
    std::vector<std::uint64_t> peers;
    ASSERT_FALSE(b.peers(1200, peers));
    EXPECT_EQ(peers, (std::vector<std::uint64_t>{1}));
}

TEST(Presence, ExpiryIsReceiverLocal) {
    crdt::presence a(1), b(2);
    ASSERT_FALSE(a.set("k", crdt::value{1}, 0, 100));
    pump(a, b, 50);  // delivered at 50: expires at 150 on B
    EXPECT_EQ(entries_of(b, 149).size(), 1u);
    EXPECT_EQ(entries_of(b, 150).size(), 0u);
    // A's own view expires at its set time + ttl.
    EXPECT_EQ(entries_of(a, 99).size(), 1u);
    EXPECT_EQ(entries_of(a, 100).size(), 0u);
    // Announce refreshes both sides.
    ASSERT_FALSE(a.announce(90));
    pump(a, b, 95);
    EXPECT_EQ(entries_of(a, 189).size(), 1u);
    EXPECT_EQ(entries_of(b, 194).size(), 1u);
    EXPECT_EQ(entries_of(b, 195).size(), 0u);
}

TEST(Presence, RemoveAndLeave) {
    crdt::presence a(1), b(2);
    ASSERT_FALSE(a.set("x", crdt::value{1}, 0, 10000));
    ASSERT_FALSE(a.set("y", crdt::value{2}, 0, 10000));
    pump(a, b, 0);
    ASSERT_EQ(entries_of(b, 0).size(), 2u);
    ASSERT_FALSE(a.remove("x", 10));
    pump(a, b, 10);
    const auto got = entries_of(b, 10);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].key, "y");
    // Leave drops the peer at once, long before expiry.
    ASSERT_FALSE(a.leave(20));
    pump(a, b, 20);
    EXPECT_EQ(entries_of(b, 20).size(), 0u);
    std::vector<std::uint64_t> peers;
    ASSERT_FALSE(b.peers(20, peers));
    EXPECT_TRUE(peers.empty());
    // A later set revives the peer (sequence keeps rising).
    ASSERT_FALSE(a.set("z", crdt::value{3}, 30, 10000));
    pump(a, b, 30);
    const auto revived = entries_of(b, 30);
    ASSERT_EQ(revived.size(), 1u);
    EXPECT_EQ(revived[0].key, "z");
}

TEST(Presence, StaleSequenceIgnored) {
    crdt::presence a(1), b(2);
    ASSERT_FALSE(a.set("k", crdt::value{1}, 0, 10000));
    std::vector<std::uint8_t> first;
    ASSERT_TRUE(a.take_outgoing(first));
    ASSERT_FALSE(a.set("k", crdt::value{2}, 0, 10000));
    std::vector<std::uint8_t> second;
    ASSERT_TRUE(a.take_outgoing(second));
    // Newer first, then the stale one: the stale is ignored.
    ASSERT_FALSE(b.deliver(second, 0));
    ASSERT_FALSE(b.deliver(first, 0));
    const auto got = entries_of(b, 0);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].val, crdt::value{2});
    // A duplicate of the newer is likewise a no-op.
    ASSERT_FALSE(b.deliver(second, 0));
    EXPECT_EQ(entries_of(b, 0)[0].val, crdt::value{2});
}

TEST(Presence, StaleLeaveDoesNotKillRevivedPeer) {
    crdt::presence a(1), b(2);
    ASSERT_FALSE(a.set("k", crdt::value{1}, 0, 10000));
    pump(a, b, 0);
    ASSERT_FALSE(a.leave(0));
    std::vector<std::uint8_t> leave_msg;
    ASSERT_TRUE(a.take_outgoing(leave_msg));
    ASSERT_FALSE(a.set("k", crdt::value{2}, 0, 10000));
    pump(a, b, 0);  // revival update (higher seq) arrives first
    ASSERT_EQ(entries_of(b, 0).size(), 1u);
    // The delayed leave is stale now and must be ignored.
    ASSERT_FALSE(b.deliver(leave_msg, 0));
    const auto got = entries_of(b, 0);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].val, crdt::value{2});
}

TEST(Presence, SequenceGuardSurvivesExpiry) {
    // The sequence guard outlives entry expiry: a delayed
    // stale update arriving after the peer's entries expired
    // must not revive the old table. (A restarted peer
    // therefore needs a fresh id or a sequence past its
    // predecessor's — see the constructor contract.)
    crdt::presence a(1), b(2);
    ASSERT_FALSE(a.set("k", crdt::value{1}, 0, 100));
    std::vector<std::uint8_t> first;
    ASSERT_TRUE(a.take_outgoing(first));
    ASSERT_FALSE(a.set("k", crdt::value{2}, 0, 100));
    pump(a, b, 0);
    EXPECT_EQ(entries_of(b, 0).size(), 1u);
    // Entries expire at 100; the stale first update (seq 1)
    // delivered at 200 is still ignored.
    ASSERT_FALSE(b.deliver(first, 200));
    EXPECT_EQ(entries_of(b, 200).size(), 0u);
}

TEST(Presence, NonScalarRejected) {
    crdt::presence a(1);
    EXPECT_EQ(a.set("k", crdt::value{crdt::value::map{}}, 0, 100),
              crdt::make_error_code(crdt::errc::type_mismatch));
    EXPECT_EQ(a.set("k", crdt::value::counter(3), 0, 100),
              crdt::make_error_code(crdt::errc::type_mismatch));
    EXPECT_EQ(a.set("k", crdt::value{crdt::value::list{}}, 0, 100),
              crdt::make_error_code(crdt::errc::type_mismatch));
    std::vector<std::uint8_t> msg;
    EXPECT_FALSE(a.take_outgoing(msg));  // nothing queued
}

TEST(Presence, MalformedMessagesChangeNothing) {
    crdt::presence a(1), b(2);
    ASSERT_FALSE(a.set("k", crdt::value{1}, 0, 10000));
    std::vector<std::uint8_t> good;
    ASSERT_TRUE(a.take_outgoing(good));
    ASSERT_FALSE(b.deliver(good, 0));
    const auto before = entries_of(b, 0);
    ASSERT_EQ(before.size(), 1u);

    const auto bad = crdt::make_error_code(crdt::errc::bad_data);
    EXPECT_EQ(b.deliver(nullptr, 0, 0), bad);
    const std::uint8_t junk[] = {99, 1, 2, 3};
    EXPECT_EQ(b.deliver(junk, sizeof(junk), 0), bad);
    // Every truncation of a valid message is bad_data.
    for (std::size_t n = 0; n < good.size(); ++n)
        EXPECT_EQ(b.deliver(good.data(), n, 0), bad) << "n=" << n;
    // Trailing garbage is bad_data.
    std::vector<std::uint8_t> trailing = good;
    trailing.push_back(0);
    EXPECT_EQ(b.deliver(trailing, 0), bad);
    // A session-kind byte is not a presence message.
    std::vector<std::uint8_t> session_kind = good;
    session_kind[0] = 1;
    EXPECT_EQ(b.deliver(session_kind, 0), bad);
    EXPECT_EQ(entries_of(b, 0), before);
}

TEST(Presence, OwnEchoIgnored) {
    crdt::presence a(1);
    ASSERT_FALSE(a.set("k", crdt::value{1}, 0, 10000));
    std::vector<std::uint8_t> msg;
    ASSERT_TRUE(a.take_outgoing(msg));
    // The transport echoes our own broadcast back: no shadow
    // peer entry appears, and the local table is untouched.
    ASSERT_FALSE(a.deliver(msg, 0));
    const auto got = entries_of(a, 0);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].peer, 1u);
    std::vector<std::uint64_t> peers;
    ASSERT_FALSE(a.peers(0, peers));
    EXPECT_EQ(peers, (std::vector<std::uint64_t>{1}));
}

TEST(Presence, TakeOutgoingAppends) {
    crdt::presence a(1);
    ASSERT_FALSE(a.set("k", crdt::value{1}, 0, 100));
    std::vector<std::uint8_t> out = {0xAA};
    ASSERT_TRUE(a.take_outgoing(out));
    EXPECT_EQ(out[0], 0xAA);
    EXPECT_EQ(out[1], 16);  // update kind follows the prefix
    EXPECT_FALSE(a.take_outgoing(out));
}

TEST(Presence, TwoPeersBothDirections) {
    crdt::presence a(1), b(2);
    ASSERT_FALSE(a.set("cursor", crdt::value{10}, 0, 5000));
    ASSERT_FALSE(b.set("cursor", crdt::value{20}, 0, 5000));
    pump(a, b, 0);
    pump(b, a, 0);
    const auto ea = entries_of(a, 0);
    const auto eb = entries_of(b, 0);
    ASSERT_EQ(ea.size(), 2u);
    EXPECT_EQ(ea, eb);
    EXPECT_EQ(ea[0].peer, 1u);
    EXPECT_EQ(ea[1].peer, 2u);
    std::vector<std::uint64_t> peers;
    ASSERT_FALSE(a.peers(0, peers));
    EXPECT_EQ(peers, (std::vector<std::uint64_t>{1, 2}));
}
