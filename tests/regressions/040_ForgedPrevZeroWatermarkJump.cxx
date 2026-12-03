// 040_ForgedPrevZeroWatermarkJump: a chained op naming no
// predecessor (prev_lamport 0) must apply only as an actor's
// first op, and a predecessor at the head's lamport must
// name the head's hash.
//
// Bug: the chain check let a prev_lamport-0 op apply
// whenever its lamport exceeded the head. A forged op
// (actor 1, lamport 2162689, prev 0) therefore jumped a
// doc's watermark over the actor's real first op: the real
// op then read as below-head and was dropped, while a peer
// that took the real op first also accepted the forgery.
// Both docs ended with equal state vectors over different
// states — sessions reported converged with different
// dumps. Found by the session fuzzer. The same hole existed
// through prev_hash 0 at the head's lamport (the hash
// comparison was skipped when the op named no hash).
//
// Fix: prev_lamport 0 applies only when the actor is unseen
// (head lamport 0); at the head's lamport the op's
// prev_hash must equal the head's hash when the head hash
// is known; a chained op at or below the head lamport is
// malformed. Sessions additionally re-announce their vector
// when an update or snapshot is rejected as bad_data, so
// the peer recomputes and the snapshot exchange repairs
// the fork instead of both sides resending rejected
// updates forever.
#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

namespace {

std::string dump_of(crdt::doc& d) {
    std::string s;
    EXPECT_FALSE(d.dump(s));
    return s;
}

std::vector<std::uint8_t> save_of(crdt::doc& d) {
    std::vector<std::uint8_t> bytes;
    EXPECT_FALSE(d.save(bytes));
    return bytes;
}

// Recompute a single-record stream's trailing op hash after
// editing record bytes: FNV-1a64 over the record prefix.
void reseal(std::vector<std::uint8_t>& stream) {
    std::uint64_t h = 14695981039346656037ULL;
    for (std::size_t i = 10; i + 8 < stream.size(); ++i) {
        h ^= stream[i];
        h *= 1099511628211ULL;
    }
    for (int i = 0; i < 8; ++i)
        stream[stream.size() - 8 + static_cast<std::size_t>(i)] =
            static_cast<std::uint8_t>((h >> (8 * i)) & 0xFF);
}

}  // namespace

TEST(Regression040, PrevZeroOpAboveHeadIsRejected) {
    // The actor's real first op.
    crdt::doc real(1);
    ASSERT_FALSE(real.put({}, "note", crdt::value{"hello"}));
    const std::vector<std::uint8_t> real_stream = save_of(real);

    // A forked actor 1: first receives a foreign op (clock
    // jumps), then issues its own first op — prev 0 at
    // lamport 2, a legitimate first-op shape in isolation.
    crdt::doc foreign(2);
    ASSERT_FALSE(foreign.put({}, "x", crdt::value{1}));
    crdt::doc fork(1);
    ASSERT_FALSE(fork.load(save_of(foreign)));
    ASSERT_FALSE(fork.put({}, "note", crdt::value{"forged"}));
    const std::vector<std::uint8_t> fork_stream = save_of(fork);

    // A doc holding the real op rejects the fork's op: the
    // load reports bad_data and the real value stands.
    crdt::doc b(3);
    ASSERT_FALSE(b.load(real_stream));
    EXPECT_EQ(b.load(fork_stream),
              crdt::make_error_code(crdt::errc::bad_data));
    EXPECT_EQ(dump_of(b), R"({"note":"hello","x":1})");

    // A doc that took the fork first rejects the real op
    // the same way (two conflicting first ops are a fork,
    // whichever arrives second).
    crdt::doc a(4);
    ASSERT_FALSE(a.load(fork_stream));
    EXPECT_EQ(a.load(real_stream),
              crdt::make_error_code(crdt::errc::bad_data));
    EXPECT_EQ(dump_of(a), R"({"note":"forged","x":1})");

    // The session exchange repairs the fork by snapshot:
    // both sides converge to one state.
    crdt::sync_session sa(a), sb(b);
    ASSERT_FALSE(sa.start());
    ASSERT_FALSE(sb.start());
    std::vector<std::uint8_t> msg;
    for (int round = 0; round < 50; ++round) {
        bool moved = false;
        while (sa.take_outgoing(msg)) {
            (void)sb.deliver(msg);
            moved = true;
        }
        while (sb.take_outgoing(msg)) {
            (void)sa.deliver(msg);
            moved = true;
        }
        if (sa.converged() && sb.converged()) break;
        if (!moved) break;
    }
    EXPECT_TRUE(sa.converged());
    EXPECT_TRUE(sb.converged());
    EXPECT_EQ(dump_of(a), dump_of(b));
    EXPECT_EQ(a.pending_count(), 0u);
    EXPECT_EQ(b.pending_count(), 0u);
}

TEST(Regression040, V2StreamRoundTripsThroughResave) {
    // Wire version 2 carries no prev_hash: its ops must
    // still load (lamport-only chain), and a doc that
    // re-saves them as version 3 must produce a stream
    // other docs accept — ingest backfills each op's
    // prev_hash from its predecessor and recomputes its
    // hash, so the re-saved chain is complete.
    const auto u64 = [](std::vector<std::uint8_t>& b, std::uint64_t v) {
        for (int i = 0; i < 8; ++i)
            b.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
    };
    const auto oid = [&](std::vector<std::uint8_t>& b, std::uint64_t l,
                         std::uint64_t a) {
        u64(b, l);
        u64(b, a);
    };
    std::vector<std::uint8_t> v2{'C', 'R', 'D', 'T', 2, 0, 2, 0, 0, 0};
    // (1,7) map_put root "note" = "hello", prev 0.
    oid(v2, 1, 7);
    u64(v2, 0);
    v2.push_back(0);  // map_put
    oid(v2, 0, 0);    // parent: root
    v2.insert(v2.end(), {4, 0, 0, 0, 'n', 'o', 't', 'e'});
    v2.push_back(4);  // string tag
    v2.insert(v2.end(), {5, 0, 0, 0, 'h', 'e', 'l', 'l', 'o'});
    // (2,7) map_put root "note" = "world", prev 1.
    oid(v2, 2, 7);
    u64(v2, 1);
    v2.push_back(0);
    oid(v2, 0, 0);
    v2.insert(v2.end(), {4, 0, 0, 0, 'n', 'o', 't', 'e'});
    v2.push_back(4);
    v2.insert(v2.end(), {5, 0, 0, 0, 'w', 'o', 'r', 'l', 'd'});

    crdt::doc a(1);
    ASSERT_FALSE(a.load(v2));
    EXPECT_EQ(dump_of(a), R"({"note":"world"})");
    // Re-delivery of the v2 stream is a no-op duplicate.
    ASSERT_FALSE(a.load(v2));
    EXPECT_EQ(dump_of(a), R"({"note":"world"})");
    // The re-saved (v3) stream loads cleanly elsewhere and
    // carries the same state vector.
    crdt::doc b(2);
    ASSERT_FALSE(b.load(save_of(a)));
    EXPECT_EQ(dump_of(b), R"({"note":"world"})");
    crdt::state_vector va, vb;
    ASSERT_FALSE(a.state_vector(va));
    ASSERT_FALSE(b.state_vector(vb));
    EXPECT_EQ(va, vb);
    // And the v2 stream still loads into the v3-fed doc as
    // duplicates (identity compares normalized hashes).
    ASSERT_FALSE(b.load(v2));
    EXPECT_EQ(dump_of(b), R"({"note":"world"})");
}

TEST(Regression040, PrevHashZeroAtHeadIsRejected) {
    crdt::doc real(1);
    ASSERT_FALSE(real.put({}, "note", crdt::value{"hello"}));
    ASSERT_FALSE(real.put({}, "note", crdt::value{"world"}));
    // The second op alone: save_incremental past the first.
    crdt::doc first_only(1);
    ASSERT_FALSE(first_only.put({}, "note", crdt::value{"hello"}));
    crdt::state_vector past_first;
    ASSERT_FALSE(first_only.state_vector(past_first));
    std::vector<std::uint8_t> second_stream;
    ASSERT_FALSE(real.save_incremental(past_first, second_stream));

    // Forge: zero the prev_hash (record offset 34) and
    // reseal. The op now claims to build on lamport 1
    // without naming its hash.
    std::vector<std::uint8_t> forged = second_stream;
    ASSERT_GT(forged.size(), 42u);
    for (int i = 0; i < 8; ++i) forged[10 + 24 + i] = 0;
    reseal(forged);

    crdt::doc b(3);
    ASSERT_FALSE(b.load(save_of(first_only)));
    EXPECT_EQ(b.load(forged),
              crdt::make_error_code(crdt::errc::bad_data));
    EXPECT_EQ(dump_of(b), R"({"note":"hello"})");
    // The honest second op still applies.
    ASSERT_FALSE(b.load(second_stream));
    EXPECT_EQ(dump_of(b), R"({"note":"world"})");
}
